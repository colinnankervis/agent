#include "lisp_plane.h"

#include "lisp_plane_internal.h"
#include "log_line.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

#ifndef AGENT_LISP_CORE_DEFAULT
#define AGENT_LISP_CORE_DEFAULT ""
#endif
#ifndef AGENT_LISP_WORKER_DEFAULT
#define AGENT_LISP_WORKER_DEFAULT ""
#endif
#ifndef AGENT_SBCL_HOME
#define AGENT_SBCL_HOME ""
#endif

#define PLANE_CTL_MAGIC 0x4D504354u
#define PLANE_RING_MAGIC 0x4D505247u
#define PLANE_VERSION 1u

/* Shared with the worker process. Head and tail sit on their own
   cache lines. Slots start on the next line. Both sides are this ABI. */
struct plane_ring {
    uint32_t magic;
    uint32_t capacity;
    uint32_t mask;
    uint32_t _pad0;
    uint64_t producer_id;
    uint32_t producer_live;
    uint32_t consumer_live;
    uint64_t consumer_id;
    uint32_t max_occupancy; /* producer, sticky high-water */
    uint32_t last_threshold; /* host logger, 0/5/10/25/50/75/90/95/100 */
    uint8_t _align_tail[16];
    uint64_t tail;
    uint8_t _align_head[56];
    uint64_t head;
    uint8_t _align_slots[56];
    struct plane_msg slots[];
};

struct plane_control {
    uint32_t magic;
    uint32_t version;
    uint32_t worker_index;
    uint32_t pool_size;
    uint32_t inbound_off;
    uint32_t outbound_off;
    uint32_t capacity;
    uint32_t region_bytes;
    uint32_t state;
    int32_t pin_cpu;
    int32_t pin_result;
    int32_t arenas;
    uint64_t gc_pause_ns_last;
    uint64_t gc_pause_ns_max;
    uint64_t gc_count;
    uint64_t bytes_since_ready;
    uint64_t tasks_completed;
    uint64_t inbound_drops;
    uint64_t published;
    uint64_t mailbox_full;
    uint8_t _pad[144];
};

_Static_assert(sizeof(struct plane_msg) == 160, "plane_msg slot");
_Static_assert(offsetof(struct plane_ring, max_occupancy) == 40, "ring high water");
_Static_assert(offsetof(struct plane_ring, last_threshold) == 44, "ring threshold");
_Static_assert(offsetof(struct plane_ring, tail) == 64, "ring tail line");
_Static_assert(offsetof(struct plane_ring, head) == 128, "ring head line");
_Static_assert(offsetof(struct plane_ring, slots) == 192, "ring slots");
_Static_assert(sizeof(struct plane_ring) == 192, "ring header");
_Static_assert(sizeof(struct plane_control) == 256, "control block");
_Static_assert(sizeof(unsigned long) == sizeof(uint64_t), "lp64");

struct plane_region {
    char name[64];
    int fd;
    void *base;
    size_t bytes;
    struct plane_control *control;
    struct plane_ring *inbound;
    struct plane_ring *outbound;
};

struct plane_worker_slot {
    struct plane_region *region;
    pid_t pid;
};

struct plane {
    int nworkers;
    int pool_size;
    int reaped;
    char core_path[PATH_MAX];
    char worker_path[PATH_MAX];
    char cnf_path[PATH_MAX];
    char game_name[64];
    char database[64];
    char env_path[PATH_MAX];
    char env_sbcl[PATH_MAX];
    char *child_env[3];
    struct plane_worker_slot workers[PLANE_WORKERS_MAX];
};

static char plane_err[512];
static struct plane *g_plane;
static plane_wire_fn wire_fn;
static void *wire_ud;

static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(plane_err, sizeof plane_err, fmt, ap);
    va_end(ap);
}

const char *plane_last_error(void) {
    return plane_err;
}

static uint32_t load_u32(uint32_t *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void store_u32(uint32_t *p, uint32_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static uint64_t load_u64(uint64_t *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void store_u64(uint64_t *p, uint64_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static void add_u64(uint64_t *p, uint64_t v) {
    __atomic_fetch_add(p, v, __ATOMIC_RELAXED);
}

/* pthread_t is reused after a thread is joined. A fresh thread-local
   ticket is not, so a later thread cannot inherit a ring it does not own. */
static uint64_t owner_ticket;
static __thread uint64_t owner_self;

static uint64_t current_owner(void) {
    if (owner_self == 0) {
        owner_self = __atomic_add_fetch(&owner_ticket, 1, __ATOMIC_RELAXED);
    }
    return owner_self;
}

static int claim_owner(uint32_t *live, uint64_t *id) {
    uint64_t self = current_owner();
    uint32_t seen = __atomic_load_n(live, __ATOMIC_RELAXED);
    if (seen == 0) {
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(live, &zero, 1, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            __atomic_store_n(id, self, __ATOMIC_RELEASE);
            return 0;
        }
    }
    if (__atomic_load_n(id, __ATOMIC_ACQUIRE) != self) {
        return -1;
    }
    return 0;
}

static size_t ring_bytes(uint32_t capacity) {
    return sizeof(struct plane_ring) + (size_t)capacity * sizeof(struct plane_msg);
}

static int ring_init(struct plane_ring *ring, uint32_t capacity) {
    if (capacity == 0 || (capacity & (capacity - 1u)) != 0) {
        return -1;
    }
    memset(ring, 0, ring_bytes(capacity));
    ring->magic = PLANE_RING_MAGIC;
    ring->capacity = capacity;
    ring->mask = capacity - 1u;
    return 0;
}

static uint32_t ring_space(struct plane_ring *ring) {
    uint64_t tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    uint64_t head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    uint64_t used = tail - head;
    if (used >= ring->capacity) {
        return 0;
    }
    return (uint32_t)(ring->capacity - used);
}

/* Single producer. Slot writes happen before the release store of tail,
   so the consumer's acquire load of tail sees the slots. */
int plane_ring_write(struct plane_ring *ring, const struct plane_msg *msgs,
                  uint32_t n, uint32_t *wrote) {
    if (wrote) {
        *wrote = 0;
    }
    if (!ring || ring->magic != PLANE_RING_MAGIC || !msgs || !wrote) {
        return -2;
    }
    if (claim_owner(&ring->producer_live, &ring->producer_id) != 0) {
        return -3;
    }
    if (n == 0) {
        return 0;
    }
    uint64_t tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    uint64_t head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    uint64_t used = tail - head;
    uint32_t space = used >= ring->capacity ? 0u : (uint32_t)(ring->capacity - used);
    uint32_t nwrite = n < space ? n : space;
    for (uint32_t i = 0; i < nwrite; i++) {
        ring->slots[(tail + i) & ring->mask] = msgs[i];
    }
    {
        uint32_t occ = used >= ring->capacity ? ring->capacity
                                              : (uint32_t)used + nwrite;
        uint32_t prev = __atomic_load_n(&ring->max_occupancy, __ATOMIC_RELAXED);
        if (occ > prev) {
            __atomic_store_n(&ring->max_occupancy, occ, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&ring->tail, tail + nwrite, __ATOMIC_RELEASE);
    *wrote = nwrite;
    return nwrite == n ? 0 : -1;
}

int plane_ring_peek(struct plane_ring *ring, struct plane_msg *dst, uint32_t maxn,
                 uint32_t *got) {
    if (got) {
        *got = 0;
    }
    if (!ring || ring->magic != PLANE_RING_MAGIC || !dst || !got) {
        return -2;
    }
    if (claim_owner(&ring->consumer_live, &ring->consumer_id) != 0) {
        return -3;
    }
    uint64_t head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    uint64_t tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    uint64_t avail = tail - head;
    if (avail > maxn) {
        avail = maxn;
    }
    for (uint32_t i = 0; i < avail; i++) {
        dst[i] = ring->slots[(head + i) & ring->mask];
    }
    *got = (uint32_t)avail;
    return 0;
}

void plane_ring_commit(struct plane_ring *ring, uint32_t n) {
    uint64_t head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    __atomic_store_n(&ring->head, head + n, __ATOMIC_RELEASE);
}

uint32_t plane_ring_space(struct plane_ring *ring) {
    return ring_space(ring);
}

static void region_unmap(struct plane_region *region) {
    if (!region) {
        return;
    }
    if (region->base && region->base != MAP_FAILED) {
        munmap(region->base, region->bytes);
    }
    if (region->fd >= 0) {
        close(region->fd);
    }
    free(region);
}

static struct plane_region *region_map(const char *label, int fd, size_t bytes) {
    void *base = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        set_err("mmap %s failed: %s", label, strerror(errno));
        close(fd);
        return NULL;
    }
    struct plane_region *region = calloc(1, sizeof *region);
    if (!region) {
        set_err("out of memory mapping %s", label);
        munmap(base, bytes);
        close(fd);
        return NULL;
    }
    snprintf(region->name, sizeof region->name, "%s", label);
    region->fd = fd;
    region->base = base;
    region->bytes = bytes;
    region->control = base;
    return region;
}

static int create_shared_fd(size_t bytes) {
    /* /dev/shm is not writable here. A memfd is still a shared mapping:
       the supervisor and the SBCL process see the same pages. */
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif
    int fd = memfd_create("agent-lisp", MFD_CLOEXEC);
    if (fd < 0) {
        char path[] = "/tmp/agent-lisp-XXXXXX";
        fd = mkstemp(path);
        if (fd < 0) {
            set_err("memfd_create failed: %s", strerror(errno));
            return -1;
        }
        unlink(path);
    }
    if (ftruncate(fd, (off_t)bytes) != 0) {
        set_err("ftruncate of shared ring failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

struct plane_region *plane_region_create(uint32_t worker_index, uint32_t pool_size) {
    uint32_t capacity = PLANE_RING_CAP;
    size_t one = ring_bytes(capacity);
    size_t bytes = sizeof(struct plane_control) + one + one;
    int fd = create_shared_fd(bytes);
    if (fd < 0) {
        return NULL;
    }
    char label[32];
    snprintf(label, sizeof label, "worker-%u", worker_index);
    struct plane_region *region = region_map(label, fd, bytes);
    if (!region) {
        return NULL;
    }
    memset(region->base, 0, bytes);
    struct plane_control *control = region->control;
    control->magic = PLANE_CTL_MAGIC;
    control->version = PLANE_VERSION;
    control->worker_index = worker_index;
    control->pool_size = pool_size;
    control->inbound_off = (uint32_t)sizeof(struct plane_control);
    control->outbound_off = control->inbound_off + (uint32_t)one;
    control->capacity = capacity;
    control->region_bytes = (uint32_t)bytes;
    store_u32(&control->state, PLANE_STATE_INIT);
    region->inbound = (struct plane_ring *)((uint8_t *)region->base + control->inbound_off);
    region->outbound = (struct plane_ring *)((uint8_t *)region->base + control->outbound_off);
    if (ring_init(region->inbound, capacity) != 0 || ring_init(region->outbound, capacity) != 0) {
        set_err("ring init failed");
        region_unmap(region);
        return NULL;
    }
    /* fd stays open until posix_spawn dup2s it into the child. */
    return region;
}

struct plane_region *plane_region_from_fd(int fd) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(struct plane_control)) {
        worker_note("lisp worker: shared-memory fd %d is not a ring\n", fd);
        if (fd >= 0) {
            close(fd);
        }
        return NULL;
    }
    struct plane_region *region = region_map("parent", fd, (size_t)st.st_size);
    if (!region) {
        worker_note("lisp worker: %s\n", plane_err);
        return NULL;
    }
    struct plane_control *control = region->control;
    if (control->magic != PLANE_CTL_MAGIC || control->version != PLANE_VERSION) {
        worker_note("lisp worker: shared mapping has a bad control block\n");
        region_unmap(region);
        return NULL;
    }
    region->inbound = (struct plane_ring *)((uint8_t *)region->base + control->inbound_off);
    region->outbound = (struct plane_ring *)((uint8_t *)region->base + control->outbound_off);
    if (region->inbound->magic != PLANE_RING_MAGIC || region->outbound->magic != PLANE_RING_MAGIC) {
        worker_note("lisp worker: shared rings are not initialized\n");
        region_unmap(region);
        return NULL;
    }
    /* The mapping outlives the descriptor. Drop it before SBCL starts so
       a closefrom in the runtime cannot recycle this number under us. */
    close(region->fd);
    region->fd = -1;
    return region;
}

void plane_region_close(struct plane_region *region) {
    region_unmap(region);
}

struct plane_control *plane_region_control(struct plane_region *region) {
    return region ? region->control : NULL;
}

struct plane_ring *plane_region_inbound(struct plane_region *region) {
    return region ? region->inbound : NULL;
}

struct plane_ring *plane_region_outbound(struct plane_region *region) {
    return region ? region->outbound : NULL;
}

int agent_pin_self(int cpu) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) {
        return -1;
    }
    if (cpu < 0) {
        cpu = 0;
    }
    cpu = (int)(cpu % (int)ncpu);
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0) {
        return -1;
    }
    return cpu;
}

void plane_wire_install(plane_wire_fn fn, void *userdata) {
    /* userdata is published by the release store of the function. */
    wire_ud = userdata;
    __atomic_store_n(&wire_fn, fn, __ATOMIC_RELEASE);
}

int plane_wire_call(int a, int b, int *result) {
    plane_wire_fn fn = __atomic_load_n(&wire_fn, __ATOMIC_ACQUIRE);
    if (!fn || !result) {
        return -1;
    }
    *result = fn(a, b, wire_ud);
    return 0;
}

static int readable(const char *path) {
    return path && path[0] && access(path, R_OK) == 0;
}

static int executable(const char *path) {
    return path && path[0] && access(path, X_OK) == 0;
}

static int beside_exe(const char *suffix, char *out, size_t outlen) {
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) {
        return -1;
    }
    exe[n] = '\0';
    char *slash = strrchr(exe, '/');
    if (!slash) {
        return -1;
    }
    *slash = '\0';
    if (strlen(exe) + strlen(suffix) + 1 >= outlen) {
        return -1;
    }
    snprintf(out, outlen, "%s%s", exe, suffix);
    return 0;
}

static int resolve_core(const char *requested, char *out, size_t outlen) {
    if (requested && requested[0]) {
        if (!readable(requested)) {
            set_err("Lisp core is not readable: %s", requested);
            return -1;
        }
        snprintf(out, outlen, "%s", requested);
        return 0;
    }
    const char *env = getenv("AGENT_LISP_CORE");
    if (readable(env)) {
        snprintf(out, outlen, "%s", env);
        return 0;
    }
    char beside[PATH_MAX];
    if (beside_exe("/agent.core", beside, sizeof beside) == 0 && readable(beside)) {
        snprintf(out, outlen, "%s", beside);
        return 0;
    }
    if (readable(AGENT_LISP_CORE_DEFAULT)) {
        snprintf(out, outlen, "%s", AGENT_LISP_CORE_DEFAULT);
        return 0;
    }
    set_err("Could not find agent.core. Pass a path, or set AGENT_LISP_CORE.");
    return -1;
}

static int resolve_worker(char *out, size_t outlen) {
    const char *env = getenv("AGENT_LISP_WORKER");
    if (executable(env)) {
        snprintf(out, outlen, "%s", env);
        return 0;
    }
    char beside[PATH_MAX];
    if (beside_exe("/agentworker", beside, sizeof beside) == 0 && executable(beside)) {
        snprintf(out, outlen, "%s", beside);
        return 0;
    }
    if (executable(AGENT_LISP_WORKER_DEFAULT)) {
        snprintf(out, outlen, "%s", AGENT_LISP_WORKER_DEFAULT);
        return 0;
    }
    set_err("Could not find agentworker. Build it, or set AGENT_LISP_WORKER.");
    return -1;
}

static int child_gone(pid_t pid) {
    int status = 0;
    pid_t got = waitpid(pid, &status, WNOHANG);
    if (got == pid) {
        return 1;
    }
    /* ECHILD with the pid still alive means this process is not the
       parent. SIGKILL is still the way the image goes away. */
    if (got < 0 && errno == ECHILD && kill(pid, 0) != 0) {
        return 1;
    }
    return 0;
}

static void kill_and_reap(pid_t pid) {
    int i;
    if (pid <= 0) {
        return;
    }
    kill(pid, SIGTERM);
    for (i = 0; i < 20; i++) {
        if (child_gone(pid)) {
            return;
        }
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    kill(pid, SIGKILL);
    for (i = 0; i < 50; i++) {
        if (child_gone(pid)) {
            return;
        }
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    waitpid(pid, NULL, 0);
}

static int worker_alive(const struct plane_worker_slot *worker) {
    if (!worker || worker->pid <= 0) {
        return 0;
    }
    if (kill(worker->pid, 0) != 0) {
        return 0;
    }
    return 1;
}

int plane_stop(struct plane *plane) {
    if (!plane || plane->reaped) {
        return 0;
    }
    for (int i = 0; i < plane->nworkers; i++) {
        struct plane_worker_slot *worker = &plane->workers[i];
        if (!worker->region) {
            continue;
        }
        uint32_t state = load_u32(&worker->region->control->state);
        if (state == PLANE_STATE_READY) {
            store_u32(&worker->region->control->state, PLANE_STATE_STOP);
        }
    }
    for (int i = 0; i < plane->nworkers; i++) {
        struct plane_worker_slot *worker = &plane->workers[i];
        if (worker->pid <= 0) {
            continue;
        }
        int exited = 0;
        for (int spin = 0; spin < 50; spin++) {
            if (child_gone(worker->pid)) {
                exited = 1;
                break;
            }
            if (worker->region) {
                uint32_t state = load_u32(&worker->region->control->state);
                if (state == PLANE_STATE_DEAD) {
                    /* Ingress has left Lisp. Give the process a moment to exit. */
                }
            }
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        if (!exited) {
            kill_and_reap(worker->pid);
        }
        worker->pid = -1;
    }
    for (int i = 0; i < plane->nworkers; i++) {
        if (plane->workers[i].region) {
            region_unmap(plane->workers[i].region);
            plane->workers[i].region = NULL;
        }
    }
    plane->reaped = 1;
    if (g_plane == plane) {
        g_plane = NULL;
    }
    return 0;
}

static void plane_atexit(void) {
    if (g_plane) {
        plane_stop(g_plane);
    }
}

static int wait_ready(struct plane_worker_slot *worker, int index) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        uint32_t state = load_u32(&worker->region->control->state);
        if (state == PLANE_STATE_READY) {
            return 0;
        }
        int status = 0;
        pid_t got = waitpid(worker->pid, &status, WNOHANG);
        if (got == worker->pid) {
            worker->pid = -1;
            set_err("lisp worker %d exited during boot (status %d)", index, status);
            return -1;
        }
        if (state == PLANE_STATE_DEAD) {
            set_err("lisp worker %d marked itself dead during boot", index);
            return -1;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (double)(now.tv_sec - start.tv_sec)
            + (double)(now.tv_nsec - start.tv_nsec) / 1e9;
        if (elapsed > 30.0) {
            set_err("lisp worker %d did not become ready within 30s", index);
            return -1;
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

static void fill_child_env(struct plane *plane) {
    const char *path = getenv("PATH");
    const char *home = getenv("SBCL_HOME");
    if (!path || !path[0]) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    if (!home || !home[0]) {
        home = AGENT_SBCL_HOME;
    }
    snprintf(plane->env_path, sizeof plane->env_path, "PATH=%s", path);
    snprintf(plane->env_sbcl, sizeof plane->env_sbcl, "SBCL_HOME=%s", home ? home : "");
    plane->child_env[0] = plane->env_path;
    plane->child_env[1] = plane->env_sbcl;
    plane->child_env[2] = NULL;
}

static void spawn_attr(posix_spawnattr_t *attr) {
    sigset_t def;
    sigset_t mask;
    posix_spawnattr_init(attr);
    sigemptyset(&def);
    sigaddset(&def, SIGHUP);
    sigaddset(&def, SIGTERM);
    sigaddset(&def, SIGINT);
    sigaddset(&def, SIGCHLD);
    sigemptyset(&mask);
    posix_spawnattr_setsigdefault(attr, &def);
    posix_spawnattr_setsigmask(attr, &mask);
    posix_spawnattr_setflags(attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
}

int plane_create(struct plane **out, const char *core_path, const char *worker_path) {
    if (out) {
        *out = NULL;
    }
    if (!out) {
        set_err("plane_create needs an output pointer");
        return -1;
    }
    struct plane *plane = calloc(1, sizeof *plane);
    if (!plane) {
        set_err("out of memory");
        return -1;
    }
    if (resolve_core(core_path, plane->core_path, sizeof plane->core_path) != 0) {
        free(plane);
        return -1;
    }
    if (worker_path && worker_path[0]) {
        if (!executable(worker_path)) {
            set_err("agentworker is not executable: %s", worker_path);
            free(plane);
            return -1;
        }
        snprintf(plane->worker_path, sizeof plane->worker_path, "%s", worker_path);
    } else if (resolve_worker(plane->worker_path, sizeof plane->worker_path) != 0) {
        free(plane);
        return -1;
    }
    fill_child_env(plane);
    static int atexit_armed;
    if (!atexit_armed) {
        atexit(plane_atexit);
        atexit_armed = 1;
    }
    g_plane = plane;
    *out = plane;
    return 0;
}

void plane_set_worker_args(struct plane *plane, const char *cnf, const char *game,
                           const char *database) {
    if (!plane) {
        return;
    }
    plane->cnf_path[0] = '\0';
    plane->game_name[0] = '\0';
    plane->database[0] = '\0';
    if (cnf && cnf[0]) {
        snprintf(plane->cnf_path, sizeof plane->cnf_path, "%s", cnf);
    }
    if (game && game[0]) {
        snprintf(plane->game_name, sizeof plane->game_name, "%s", game);
    }
    if (database && database[0]) {
        snprintf(plane->database, sizeof plane->database, "%s", database);
    }
}

int plane_spawn(struct plane *plane, int index, int pool_size, int cpu, int pool_cpu,
                int connections, int slots) {
    if (!plane || plane->reaped || index < 0 || index >= PLANE_WORKERS_MAX) {
        set_err("plane_spawn index is out of range");
        return -1;
    }
    if (index > plane->nworkers) {
        set_err("plane_spawn index leaves a gap");
        return -1;
    }
    struct plane_worker_slot *slot = &plane->workers[index];
    if (slot->pid > 0) {
        set_err("lisp worker %d is still running", index);
        return -1;
    }
    if (slot->region) {
        region_unmap(slot->region);
        slot->region = NULL;
    }
    if (pool_size < 1) {
        pool_size = 2;
    }
    if (pool_size > PLANE_POOL_MAX) {
        pool_size = PLANE_POOL_MAX;
    }
    plane->pool_size = pool_size;

    struct plane_region *region = plane_region_create((uint32_t)index, (uint32_t)pool_size);
    if (!region) {
        return -1;
    }
    slot->region = region;

    char index_s[16], pool_s[16], cpu_s[16], pool_cpu_s[16], fd_s[16];
    char conn_s[16], slots_s[16];
    snprintf(index_s, sizeof index_s, "%d", index);
    snprintf(pool_s, sizeof pool_s, "%d", pool_size);
    snprintf(cpu_s, sizeof cpu_s, "%d", cpu);
    snprintf(pool_cpu_s, sizeof pool_cpu_s, "%d", pool_cpu);
    snprintf(fd_s, sizeof fd_s, "%d", PLANE_FD);
    snprintf(conn_s, sizeof conn_s, "%d", connections);
    snprintf(slots_s, sizeof slots_s, "%d", slots);

    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) {
        set_err("getcwd failed: %s", strerror(errno));
        region_unmap(region);
        slot->region = NULL;
        return -1;
    }

    char *argv[32];
    int argc = 0;
    argv[argc++] = plane->worker_path;
    argv[argc++] = "--index";
    argv[argc++] = index_s;
    argv[argc++] = "--fd";
    argv[argc++] = fd_s;
    argv[argc++] = "--core";
    argv[argc++] = plane->core_path;
    argv[argc++] = "--pool";
    argv[argc++] = pool_s;
    argv[argc++] = "--cpu";
    argv[argc++] = cpu_s;
    argv[argc++] = "--pool-cpu";
    argv[argc++] = pool_cpu_s;
    if (connections > 0) {
        argv[argc++] = "--connections";
        argv[argc++] = conn_s;
    }
    if (slots > 0) {
        argv[argc++] = "--slots";
        argv[argc++] = slots_s;
    }
    if (plane->cnf_path[0]) {
        argv[argc++] = "--cnf";
        argv[argc++] = plane->cnf_path;
    }
    if (plane->game_name[0]) {
        argv[argc++] = "--game";
        argv[argc++] = plane->game_name;
    }
    if (plane->database[0]) {
        argv[argc++] = "--database";
        argv[argc++] = plane->database;
    }
    argv[argc] = NULL;

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&actions);
    int chdir_rc = posix_spawn_file_actions_addchdir_np(&actions, cwd);
    posix_spawn_file_actions_adddup2(&actions, region->fd, PLANE_FD);
    if (region->fd != PLANE_FD) {
        posix_spawn_file_actions_addclose(&actions, region->fd);
    }
    spawn_attr(&attr);
    pid_t pid = 0;
    int rc = 0;
    if (chdir_rc != 0) {
        rc = chdir_rc;
    } else {
        rc = posix_spawn(&pid, plane->worker_path, &actions, &attr,
                         (char *const *)argv, (char *const *)plane->child_env);
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(region->fd);
    region->fd = -1;
    if (rc != 0) {
        set_err("posix_spawn %s failed: %s", plane->worker_path, strerror(rc));
        region_unmap(region);
        slot->region = NULL;
        return -1;
    }
    slot->pid = pid;
    if (index == plane->nworkers) {
        plane->nworkers = index + 1;
    }
    if (wait_ready(slot, index) != 0) {
        kill_and_reap(pid);
        slot->pid = -1;
        region_unmap(region);
        slot->region = NULL;
        return -1;
    }
    return 0;
}

pid_t plane_worker_pid(const struct plane *plane, int index) {
    if (!plane || index < 0 || index >= plane->nworkers) {
        return -1;
    }
    return plane->workers[index].pid;
}

void plane_worker_reaped(struct plane *plane, int index) {
    if (!plane || index < 0 || index >= plane->nworkers) {
        return;
    }
    plane->workers[index].pid = -1;
}

int plane_worker_state(const struct plane *plane, int index, uint32_t *state) {
    if (!plane || !state || index < 0 || index >= plane->nworkers) {
        return -1;
    }
    if (!plane->workers[index].region) {
        return -1;
    }
    *state = load_u32(&plane->workers[index].region->control->state);
    return 0;
}

void plane_destroy(struct plane *plane) {
    if (!plane) {
        return;
    }
    plane_stop(plane);
    free(plane);
}

uint32_t plane_control_state(struct plane_control *control) {
    return load_u32(&control->state);
}

void plane_control_store_state(struct plane_control *control, uint32_t state) {
    store_u32(&control->state, state);
}

int plane_control_cas_state(struct plane_control *control, uint32_t expected, uint32_t next) {
    return __atomic_compare_exchange_n(&control->state, &expected, next, 0,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED)
        ? 0
        : -1;
}

void plane_control_set_pin(struct plane_control *control, int cpu, int result) {
    control->pin_cpu = cpu;
    control->pin_result = result;
}

void plane_control_set_sample(struct plane_control *control, uint64_t last_ns, uint64_t max_ns,
                           uint64_t gc_count, uint64_t bytes, uint64_t tasks,
                           uint64_t mailbox_full, int arenas) {
    store_u64(&control->gc_pause_ns_last, last_ns);
    store_u64(&control->gc_pause_ns_max, max_ns);
    store_u64(&control->gc_count, gc_count);
    store_u64(&control->bytes_since_ready, bytes);
    store_u64(&control->tasks_completed, tasks);
    store_u64(&control->mailbox_full, mailbox_full);
    __atomic_store_n(&control->arenas, arenas, __ATOMIC_RELEASE);
}

static struct plane_worker_slot *slot_at(struct plane *plane, int worker) {
    if (!plane || plane->reaped || worker < 0 || worker >= plane->nworkers) {
        return NULL;
    }
    if (!plane->workers[worker].region) {
        return NULL;
    }
    return &plane->workers[worker];
}

int plane_try_send(struct plane *plane, int worker,
                      const struct plane_msg *msgs, uint32_t n,
                      uint32_t *accepted) {
    if (accepted) {
        *accepted = 0;
    }
    struct plane_worker_slot *slot = slot_at(plane, worker);
    if (!slot || !msgs || !accepted) {
        return -2;
    }
    if (!worker_alive(slot) || load_u32(&slot->region->control->state) != PLANE_STATE_READY) {
        return -2;
    }
    uint32_t wrote = 0;
    int rc = plane_ring_write(slot->region->inbound, msgs, n, &wrote);
    if (rc == -3) {
        return -3;
    }
    if (wrote > 0) {
        add_u64(&slot->region->control->published, wrote);
    }
    if (wrote < n) {
        add_u64(&slot->region->control->inbound_drops, (uint64_t)(n - wrote));
        *accepted = wrote;
        return -1;
    }
    *accepted = wrote;
    return 0;
}

int plane_try_recv(struct plane *plane, int worker,
                      struct plane_msg *msgs, uint32_t n,
                      uint32_t *got) {
    if (got) {
        *got = 0;
    }
    struct plane_worker_slot *slot = slot_at(plane, worker);
    if (!slot || !msgs || !got) {
        return -2;
    }
    uint32_t state = load_u32(&slot->region->control->state);
    if (state != PLANE_STATE_READY && state != PLANE_STATE_STOP && state != PLANE_STATE_DEAD) {
        return -2;
    }
    uint32_t nread = 0;
    int rc = plane_ring_peek(slot->region->outbound, msgs, n, &nread);
    if (rc == -3) {
        return -3;
    }
    if (rc != 0) {
        return -2;
    }
    if (nread > 0) {
        plane_ring_commit(slot->region->outbound, nread);
    }
    *got = nread;
    return 0;
}

int plane_stats(struct plane *plane, int worker, struct plane_sample *out) {
    struct plane_worker_slot *slot = slot_at(plane, worker);
    if (!slot || !out) {
        return -1;
    }
    struct plane_control *control = slot->region->control;
    memset(out, 0, sizeof *out);
    out->gc_pause_ns_last = load_u64(&control->gc_pause_ns_last);
    out->gc_pause_ns_max = load_u64(&control->gc_pause_ns_max);
    out->gc_count = load_u64(&control->gc_count);
    out->bytes_since_ready = load_u64(&control->bytes_since_ready);
    out->tasks_completed = load_u64(&control->tasks_completed);
    out->inbound_drops = load_u64(&control->inbound_drops);
    out->published = load_u64(&control->published);
    out->mailbox_full = load_u64(&control->mailbox_full);
    out->state = (int)load_u32(&control->state);
    out->pin_cpu = control->pin_cpu;
    out->pin_result = control->pin_result;
    out->arenas = __atomic_load_n(&control->arenas, __ATOMIC_ACQUIRE);
    out->alive = worker_alive(slot) || out->state == PLANE_STATE_READY;
    return 0;
}

int plane_worker_count(const struct plane *plane) {
    return plane ? plane->nworkers : 0;
}

static struct plane_ring *admin_ring(struct plane *plane, int worker, int inbound) {
    struct plane_worker_slot *slot = slot_at(plane, worker);
    if (!slot || slot->pid <= 0 || !slot->region) {
        return NULL;
    }
    return inbound ? slot->region->inbound : slot->region->outbound;
}

void plane_admin_read(struct plane *plane, int worker, int inbound,
                      uint32_t *current, uint32_t *max_occ, uint32_t *last,
                      uint32_t *capacity) {
    struct plane_ring *ring;
    uint64_t tail;
    uint64_t head;
    uint64_t used;
    uint32_t cap;

    if (current) {
        *current = 0;
    }
    if (max_occ) {
        *max_occ = 0;
    }
    if (last) {
        *last = 0;
    }
    if (capacity) {
        *capacity = 0;
    }
    ring = admin_ring(plane, worker, inbound);
    if (!ring) {
        return;
    }
    cap = ring->capacity;
    if (cap == 0) {
        return;
    }
    tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    used = tail - head;
    if (used > cap) {
        used = cap;
    }
    if (current) {
        *current = (uint32_t)used;
    }
    if (max_occ) {
        *max_occ = __atomic_load_n(&ring->max_occupancy, __ATOMIC_ACQUIRE);
    }
    if (last) {
        *last = __atomic_load_n(&ring->last_threshold, __ATOMIC_ACQUIRE);
    }
    if (capacity) {
        *capacity = cap;
    }
}

void plane_admin_set_threshold(struct plane *plane, int worker, int inbound,
                               uint32_t threshold) {
    struct plane_ring *ring = admin_ring(plane, worker, inbound);
    if (!ring) {
        return;
    }
    __atomic_store_n(&ring->last_threshold, threshold, __ATOMIC_RELEASE);
}

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + (int64_t)ts.tv_nsec;
}

static int self_test_fill(void) {
    const uint32_t cap = 8;
    void *mem = NULL;
    if (posix_memalign(&mem, 64, ring_bytes(cap)) != 0) {
        fprintf(stderr, "ring self-test: posix_memalign failed\n");
        return -1;
    }
    struct plane_ring *ring = mem;
    if (ring_init(ring, cap) != 0) {
        free(mem);
        return -1;
    }
    struct plane_msg msgs[8];
    memset(msgs, 0, sizeof msgs);
    for (uint32_t i = 0; i < cap; i++) {
        msgs[i].id = i + 1;
        msgs[i].a = (int32_t)i;
    }
    uint32_t wrote = 0;
    if (plane_ring_write(ring, msgs, cap, &wrote) != 0 || wrote != cap) {
        fprintf(stderr, "ring self-test: initial fill wrote %u\n", wrote);
        free(mem);
        return -1;
    }
    struct plane_msg extra;
    memset(&extra, 0, sizeof extra);
    extra.id = 99;
    int64_t t0 = mono_ns();
    int rc = plane_ring_write(ring, &extra, 1, &wrote);
    int64_t dt = mono_ns() - t0;
    if (rc != -1 || wrote != 0) {
        fprintf(stderr, "ring self-test: full ring returned %d wrote %u\n", rc, wrote);
        free(mem);
        return -1;
    }
    if (dt > 1000000) {
        fprintf(stderr, "ring self-test: full ring blocked for %lld ns\n", (long long)dt);
        free(mem);
        return -1;
    }
    struct plane_msg out[8];
    uint32_t got = 0;
    if (plane_ring_peek(ring, out, cap, &got) != 0 || got != cap) {
        fprintf(stderr, "ring self-test: peek got %u\n", got);
        free(mem);
        return -1;
    }
    plane_ring_commit(ring, got);
    if (out[0].id != 1 || out[cap - 1].id != cap) {
        fprintf(stderr, "ring self-test: slot order mismatch\n");
        free(mem);
        return -1;
    }
    if (plane_ring_write(ring, &extra, 1, &wrote) != 0 || wrote != 1) {
        fprintf(stderr, "ring self-test: write after drain failed\n");
        free(mem);
        return -1;
    }
    free(mem);
    return 0;
}

struct self_test_shared {
    struct plane_ring *ring;
    uint32_t total;
    int producer_rc;
    int consumer_rc;
};

static void *self_test_producer(void *arg) {
    struct self_test_shared *shared = arg;
    uint32_t sent = 0;
    int64_t deadline = mono_ns() + 2000000000ll;
    while (sent < shared->total) {
        struct plane_msg msg;
        memset(&msg, 0, sizeof msg);
        msg.id = sent + 1;
        msg.a = (int32_t)sent;
        uint32_t wrote = 0;
        int rc = plane_ring_write(shared->ring, &msg, 1, &wrote);
        if (rc == -3) {
            shared->producer_rc = -3;
            return NULL;
        }
        if (wrote == 1) {
            sent++;
            continue;
        }
        if (mono_ns() > deadline) {
            shared->producer_rc = -1;
            return NULL;
        }
#if defined(__x86_64__)
        __asm__ __volatile__("pause");
#endif
    }
    shared->producer_rc = 0;
    return NULL;
}

static void *self_test_consumer(void *arg) {
    struct self_test_shared *shared = arg;
    uint32_t seen = 0;
    int64_t deadline = mono_ns() + 2000000000ll;
    while (seen < shared->total) {
        struct plane_msg buf[16];
        uint32_t got = 0;
        int rc = plane_ring_peek(shared->ring, buf, 16, &got);
        if (rc != 0) {
            shared->consumer_rc = rc;
            return NULL;
        }
        if (got == 0) {
            if (mono_ns() > deadline) {
                shared->consumer_rc = -1;
                return NULL;
            }
#if defined(__x86_64__)
            __asm__ __volatile__("pause");
#endif
            continue;
        }
        for (uint32_t i = 0; i < got; i++) {
            if (buf[i].id != seen + 1) {
                shared->consumer_rc = -4;
                return NULL;
            }
            seen++;
        }
        plane_ring_commit(shared->ring, got);
    }
    shared->consumer_rc = 0;
    return NULL;
}

static int self_test_threads(void) {
    const uint32_t cap = 64;
    const uint32_t total = 20000;
    void *mem = NULL;
    if (posix_memalign(&mem, 64, ring_bytes(cap)) != 0) {
        fprintf(stderr, "ring self-test: posix_memalign failed\n");
        return -1;
    }
    struct plane_ring *ring = mem;
    if (ring_init(ring, cap) != 0) {
        free(mem);
        return -1;
    }
    struct self_test_shared shared = {
        .ring = ring,
        .total = total,
        .producer_rc = 1,
        .consumer_rc = 1
    };
    pthread_t producer, consumer;
    if (pthread_create(&producer, NULL, self_test_producer, &shared) != 0
        || pthread_create(&consumer, NULL, self_test_consumer, &shared) != 0) {
        fprintf(stderr, "ring self-test: pthread_create failed\n");
        free(mem);
        return -1;
    }
    pthread_join(producer, NULL);
    pthread_join(consumer, NULL);
    free(mem);
    if (shared.producer_rc != 0 || shared.consumer_rc != 0) {
        fprintf(stderr, "ring self-test: threaded producer %d consumer %d\n",
                shared.producer_rc, shared.consumer_rc);
        return -1;
    }
    return 0;
}

int plane_ring_self_test(void) {
    if (self_test_fill() != 0) {
        return -1;
    }
    if (self_test_threads() != 0) {
        return -1;
    }
    return 0;
}
