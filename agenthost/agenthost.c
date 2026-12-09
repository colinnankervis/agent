/* Per-game supervisor. No SBCL, no view socket, no .key read.
   The control thread is the only publisher and the only consumer
   of every ring. The logger thread inserts, reads occupancy and
   GC counts, and does not publish. */
#include "lisp_plane.h"
#include "login/login.h"
#include "view/view.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mysql.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

#include "log_line.h"

#define HLOG_CAP 64

struct hlog_slot {
    uint64_t sim_tick;
    uint64_t generation;
    char event_kind[33];
    char action[33];
    char target[65];
    char outcome[33];
    int error;
};

struct slot_spec {
    int slot;
    int caste_id;
    char selector[32];
    char key_name[32];
    char display[64];
    int kind;
    unsigned ordinal;
    uint64_t agent_row;
    uint64_t caste_row;
    int db_placed;
    int caste_fresh;
    uint64_t op_id;
    int op;
    int ready;
    int answered;
    int held;
    int inflight;
};

struct worker_spec {
    char name[32];
    int kind;
    int start_sent;
    uint64_t start_id;
    int expect_exit;
    int backoff_ms;
    int64_t next_spawn_ms;
    int phase1;
    int threads;
    int connections;
    int nslots;
    int think_hz;
    int boot;
    struct slot_spec slots[PLANE_POOL_MAX];
};

static char game_name[64];
static char cnf_path[PATH_MAX];
static char core_path[PATH_MAX];
static char worker_path[PATH_MAX];
static char game_root[PATH_MAX];
static char database[64];
static int opt_core;
static int opt_worker;
static struct worker_spec specs[PLANE_WORKERS_MAX];
static int nspecs;
static int prove_clear = -1;
#define CONTROL_PEERS_MAX 8
static struct in_addr control_bind_addr;
static char control_bind_text[INET_ADDRSTRLEN];
static int control_port;
static struct in_addr control_peer[CONTROL_PEERS_MAX];
static int npeers;
static int cache_flush_min;
static int gm_listen_fd = -1;
static int gm_park_fd = -1;
static int gm_park_index = -1;
static uint64_t gm_park_id;
static uint16_t gm_park_op;
static int gm_park_slot;
static int gm_park_placed;
static int gm_park_drop;
static unsigned long long gm_park_row;
static char gm_park_worker[32];
static char gm_park_key[32];
static char gm_park_script[32];
static char gm_park_display[64];
static int64_t gm_park_deadline;
static MYSQL *grid_db;
static struct plane *plane;
static int signal_fd = -1;
static int shutting_down;
static int kill_fast;
static int reload_req;
static uint64_t next_id = 1;

static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_cv = PTHREAD_COND_INITIALIZER;
static struct hlog_slot log_q[HLOG_CAP];
static uint32_t log_head;
static uint32_t log_count;
static uint64_t log_dropped;
static int log_stop;
static int log_told;
static pthread_t log_thread;
static int log_thread_up;

__attribute__((format(printf, 1, 2)))
static void note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_linev(stderr, "agenthost", fmt, ap);
    va_end(ap);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void copy_str(char *dst, size_t n, const char *src) {
    if (n == 0) {
        return;
    }
    snprintf(dst, n, "%s", src ? src : "");
}

static int name_ok(const char *s) {
    size_t i;
    size_t n;
    if (!s || !s[0]) {
        return 0;
    }
    n = strlen(s);
    if (n > 31) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0])) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        /* A hyphen is an identity character (deer-01). It is not a path separator. */
        if (!isalnum(c) && c != '_' && c != '-') {
            return 0;
        }
    }
    return 1;
}

static int db_name_ok(const char *s) {
    size_t i;
    size_t n;
    if (!s || !s[0]) {
        return 0;
    }
    n = strlen(s);
    if (n > 63) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0])) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_') {
            return 0;
        }
    }
    return 1;
}

/* A fail, a failed reload, or a reap that did not exit 0. */
static int host_fault(const char *action, const char *outcome) {
    if (action != NULL && strcmp(action, "fail") == 0) {
        return 1;
    }
    if (outcome != NULL && strcmp(outcome, "failed") == 0) {
        return 1;
    }
    if (action != NULL && strcmp(action, "reap") == 0 &&
        (outcome == NULL || strcmp(outcome, "ok") != 0)) {
        return 1;
    }
    return 0;
}

static void host_log(const char *kind, const char *action, const char *target, const char *outcome) {
    struct hlog_slot slot;
    memset(&slot, 0, sizeof slot);
    slot.sim_tick = 0;
    slot.generation = 0;
    slot.error = host_fault(action, outcome);
    copy_str(slot.event_kind, sizeof slot.event_kind, kind);
    copy_str(slot.action, sizeof slot.action, action);
    copy_str(slot.target, sizeof slot.target, target);
    copy_str(slot.outcome, sizeof slot.outcome, outcome);
    note("%s %s %s %s\n", slot.event_kind, slot.action, slot.target, slot.outcome);
    pthread_mutex_lock(&log_mu);
    if (log_count >= HLOG_CAP) {
        log_dropped++;
        pthread_mutex_unlock(&log_mu);
        if (log_dropped == 1) {
            note("agent_log dropped\n");
        }
        return;
    }
    log_q[(log_head + log_count) % HLOG_CAP] = slot;
    log_count++;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
}

static void bind_str(MYSQL_BIND *b, const char *s, unsigned long *len) {
    memset(b, 0, sizeof *b);
    *len = (unsigned long)strlen(s);
    b->buffer_type = MYSQL_TYPE_STRING;
    b->buffer = (char *)s;
    b->buffer_length = *len;
    b->length = len;
}

static void bind_u64(MYSQL_BIND *b, uint64_t *value) {
    memset(b, 0, sizeof *b);
    b->buffer_type = MYSQL_TYPE_LONGLONG;
    b->buffer = value;
    b->is_unsigned = 1;
}

static int insert_error(MYSQL *db, const struct hlog_slot *slot) {
    static const char sql[] =
        "INSERT INTO agent_error_log "
        "(sim_tick, generation, event_kind, action, target, outcome) "
        "VALUES (?, ?, ?, ?, ?, ?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[6];
    unsigned long lens[4];
    char target[33];
    size_t n;
    uint64_t tick;
    uint64_t generation;

    tick = slot->sim_tick;
    generation = slot->generation;
    n = strlen(slot->target);
    if (n >= sizeof target) {
        n = sizeof target - 1;
    }
    memcpy(target, slot->target, n);
    target[n] = '\0';
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    bind_u64(&b[0], &tick);
    bind_u64(&b[1], &generation);
    bind_str(&b[2], slot->event_kind, &lens[0]);
    bind_str(&b[3], slot->action, &lens[1]);
    bind_str(&b[4], target, &lens[2]);
    bind_str(&b[5], slot->outcome, &lens[3]);
    if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0 ||
        mysql_stmt_bind_param(st, b) != 0 ||
        mysql_stmt_execute(st) != 0) {
        note("agent_error_log: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static int insert_log(MYSQL *db, const struct hlog_slot *slot) {
    static const char sql[] =
        "INSERT INTO agent_log "
        "(sim_tick, generation, event_kind, agent_id, action, command, target, target_kind, comment, outcome) "
        "VALUES (?, ?, ?, NULL, ?, NULL, ?, NULL, NULL, ?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[6];
    unsigned long lens[4];
    char target[33];
    size_t n;
    uint64_t tick;
    uint64_t generation;

    tick = slot->sim_tick;
    generation = slot->generation;
    n = strlen(slot->target);
    if (n >= sizeof target) {
        n = sizeof target - 1;
    }
    memcpy(target, slot->target, n);
    target[n] = '\0';
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    bind_u64(&b[0], &tick);
    bind_u64(&b[1], &generation);
    bind_str(&b[2], slot->event_kind, &lens[0]);
    bind_str(&b[3], slot->action, &lens[1]);
    bind_str(&b[4], target, &lens[2]);
    bind_str(&b[5], slot->outcome, &lens[3]);
    if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0 ||
        mysql_stmt_bind_param(st, b) != 0 ||
        mysql_stmt_execute(st) != 0) {
        note("agent_log: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static MYSQL *connect_game(void) {
    MYSQL *db;
    unsigned int timeout = 2;
    if (!database[0]) {
        return NULL;
    }
    db = mysql_init(NULL);
    if (!db) {
        return NULL;
    }
    mysql_options(db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, database, 0, NULL, 0)) {
        if (!log_told) {
            note("agent_log: %s\n", mysql_error(db));
            log_told = 1;
        }
        mysql_close(db);
        return NULL;
    }
    mysql_autocommit(db, 1);
    mysql_set_character_set(db, "utf8mb4");
    return db;
}

static uint32_t admin_threshold(uint32_t max_occ, uint32_t cap) {
    uint32_t pct;

    if (cap == 0) {
        return 0;
    }
    pct = max_occ * 100u / cap;
    if (pct >= 100u) {
        return 100u;
    }
    if (pct >= 95u) {
        return 95u;
    }
    if (pct >= 90u) {
        return 90u;
    }
    if (pct >= 75u) {
        return 75u;
    }
    if (pct >= 50u) {
        return 50u;
    }
    if (pct >= 25u) {
        return 25u;
    }
    if (pct >= 10u) {
        return 10u;
    }
    if (pct >= 5u) {
        return 5u;
    }
    return 0;
}

static MYSQL_STMT *admin_stmt;
static MYSQL_STMT *admin_gc_stmt;
static MYSQL *admin_conn;
static int admin_told;
static int gc_told;
static pid_t gc_pid[PLANE_WORKERS_MAX];
static uint64_t gc_seen[PLANE_WORKERS_MAX];

static void admin_fail(void) {
    if (!admin_told) {
        note("admin_log was not written\n");
        admin_told = 1;
    }
}

static void gc_fail(void) {
    if (!gc_told) {
        note("admin_log gc was not written\n");
        gc_told = 1;
    }
}

static void admin_detach(void) {
    if (admin_stmt) {
        mysql_stmt_close(admin_stmt);
        admin_stmt = NULL;
    }
    if (admin_gc_stmt) {
        mysql_stmt_close(admin_gc_stmt);
        admin_gc_stmt = NULL;
    }
    admin_conn = NULL;
}

static int admin_insert(MYSQL *db, const char *region, uint32_t current, uint32_t max_occ,
                        uint32_t thr) {
    static const char sql[] =
        "INSERT INTO admin_log "
        "(process_name, region_name, current_occ, max_occ, threshold_pct) "
        "VALUES (?,?,?,?,?)";
    MYSQL_BIND b[5];
    unsigned long plen;
    unsigned long rlen;
    char process[] = "agenthost";
    uint32_t cur;
    uint32_t mx;
    unsigned char pct;

    if (admin_conn != db) {
        admin_detach();
        admin_conn = db;
    }
    if (!admin_stmt) {
        admin_stmt = mysql_stmt_init(db);
        if (!admin_stmt) {
            admin_detach();
            return -1;
        }
        if (mysql_stmt_prepare(admin_stmt, sql, (unsigned long)(sizeof sql - 1)) != 0) {
            mysql_stmt_close(admin_stmt);
            admin_stmt = NULL;
            admin_detach();
            return -1;
        }
    }
    plen = (unsigned long)strlen(process);
    rlen = (unsigned long)strlen(region);
    cur = current;
    mx = max_occ;
    pct = (unsigned char)thr;
    memset(b, 0, sizeof b);
    b[0].buffer_type = MYSQL_TYPE_STRING;
    b[0].buffer = process;
    b[0].buffer_length = plen;
    b[0].length = &plen;
    b[1].buffer_type = MYSQL_TYPE_STRING;
    b[1].buffer = (char *)region;
    b[1].buffer_length = rlen;
    b[1].length = &rlen;
    b[2].buffer_type = MYSQL_TYPE_LONG;
    b[2].buffer = &cur;
    b[2].is_unsigned = 1;
    b[3].buffer_type = MYSQL_TYPE_LONG;
    b[3].buffer = &mx;
    b[3].is_unsigned = 1;
    b[4].buffer_type = MYSQL_TYPE_TINY;
    b[4].buffer = &pct;
    b[4].is_unsigned = 1;
    if (mysql_stmt_bind_param(admin_stmt, b) != 0 || mysql_stmt_execute(admin_stmt) != 0) {
        admin_detach();
        return -1;
    }
    return 0;
}

static int admin_gc_insert(MYSQL *db, const char *region, uint64_t count, uint64_t pause_ns,
                           uint64_t tasks, uint64_t mailbox, uint64_t bytes) {
    static const char sql[] =
        "INSERT INTO admin_log "
        "(process_name, region_name, gc_count, gc_pause_ns, gc_tasks, "
        "gc_mailbox_full, gc_bytes) "
        "VALUES (?,?,?,?,?,?,?)";
    MYSQL_BIND b[7];
    unsigned long plen;
    unsigned long rlen;
    char process[] = "agenthost";
    uint64_t ncount;
    uint64_t npause;
    uint64_t ntasks;
    uint64_t nmailbox;
    uint64_t nbytes;

    if (admin_conn != db) {
        admin_detach();
        admin_conn = db;
    }
    if (!admin_gc_stmt) {
        admin_gc_stmt = mysql_stmt_init(db);
        if (!admin_gc_stmt) {
            admin_detach();
            return -1;
        }
        if (mysql_stmt_prepare(admin_gc_stmt, sql, (unsigned long)(sizeof sql - 1)) != 0) {
            admin_detach();
            return -1;
        }
    }
    plen = (unsigned long)strlen(process);
    rlen = (unsigned long)strlen(region);
    ncount = count;
    npause = pause_ns;
    ntasks = tasks;
    nmailbox = mailbox;
    nbytes = bytes;
    memset(b, 0, sizeof b);
    b[0].buffer_type = MYSQL_TYPE_STRING;
    b[0].buffer = process;
    b[0].buffer_length = plen;
    b[0].length = &plen;
    b[1].buffer_type = MYSQL_TYPE_STRING;
    b[1].buffer = (char *)region;
    b[1].buffer_length = rlen;
    b[1].length = &rlen;
    b[2].buffer_type = MYSQL_TYPE_LONGLONG;
    b[2].buffer = &ncount;
    b[2].is_unsigned = 1;
    b[3].buffer_type = MYSQL_TYPE_LONGLONG;
    b[3].buffer = &npause;
    b[3].is_unsigned = 1;
    b[4].buffer_type = MYSQL_TYPE_LONGLONG;
    b[4].buffer = &ntasks;
    b[4].is_unsigned = 1;
    b[5].buffer_type = MYSQL_TYPE_LONGLONG;
    b[5].buffer = &nmailbox;
    b[5].is_unsigned = 1;
    b[6].buffer_type = MYSQL_TYPE_LONGLONG;
    b[6].buffer = &nbytes;
    b[6].is_unsigned = 1;
    if (mysql_stmt_bind_param(admin_gc_stmt, b) != 0 || mysql_stmt_execute(admin_gc_stmt) != 0) {
        admin_detach();
        return -1;
    }
    return 0;
}

static int admin_live(MYSQL **db) {
    if (*db && mysql_ping(*db) == 0) {
        return 0;
    }
    admin_detach();
    if (*db) {
        mysql_close(*db);
        *db = NULL;
    }
    *db = connect_game();
    return *db ? 0 : -1;
}

static int admin_ring(MYSQL **db, int worker, int inbound, const char *which) {
    uint32_t current = 0;
    uint32_t max_occ = 0;
    uint32_t last = 0;
    uint32_t cap = 0;
    uint32_t thr;
    char region[32];

    plane_admin_read(plane, worker, inbound, &current, &max_occ, &last, &cap);
    thr = admin_threshold(max_occ, cap);
    if (thr == 0 || thr <= last) {
        return 0;
    }
    snprintf(region, sizeof region, "worker-%d-%s", worker, which);
    if (admin_live(db) != 0 || admin_insert(*db, region, current, max_occ, thr) != 0) {
        admin_fail();
        return -1;
    }
    plane_admin_set_threshold(plane, worker, inbound, thr);
    return 0;
}

static int admin_gc(MYSQL **db, int worker) {
    struct plane_sample sample;
    pid_t pid;
    char region[32];

    if (worker < 0 || worker >= PLANE_WORKERS_MAX) {
        return 0;
    }
    pid = plane_worker_pid(plane, worker);
    if (pid <= 0 || plane_stats(plane, worker, &sample) != 0) {
        return 0;
    }
    if (pid != gc_pid[worker]) {
        gc_pid[worker] = pid;
        gc_seen[worker] = 0;
    }
    if (sample.gc_count == 0 || sample.gc_count <= gc_seen[worker]) {
        return 0;
    }
    snprintf(region, sizeof region, "worker-%d-gc", worker);
    if (admin_live(db) != 0 ||
        admin_gc_insert(*db, region, sample.gc_count, sample.gc_pause_ns_last,
                        sample.tasks_completed, sample.mailbox_full,
                        sample.bytes_since_ready) != 0) {
        gc_fail();
        return -1;
    }
    gc_seen[worker] = sample.gc_count;
    return 0;
}

static void admin_sample(MYSQL **db) {
    int n;
    int i;

    if (!database[0] || !plane) {
        return;
    }
    n = plane_worker_count(plane);
    for (i = 0; i < n; i++) {
        if (admin_ring(db, i, 1, "in") != 0) {
            return;
        }
        if (admin_ring(db, i, 0, "out") != 0) {
            return;
        }
    }
    for (i = 0; i < n; i++) {
        if (admin_gc(db, i) != 0) {
            return;
        }
    }
}

static void *logger_main(void *unused) {
    MYSQL *db = NULL;
    (void)unused;
    pthread_setname_np(pthread_self(), "host-log");
    if (!database[0]) {
        if (!log_told) {
            note("agent_log: no database, inserts skipped\n");
            log_told = 1;
        }
    }
    for (;;) {
        struct hlog_slot slot;
        int have = 0;
        int stop;
        int timed_out = 0;

        pthread_mutex_lock(&log_mu);
        while (log_count == 0 && !log_stop) {
            struct timespec ts;
            int wr;

            if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
                if (pthread_cond_wait(&log_cv, &log_mu) != 0) {
                    pthread_mutex_unlock(&log_mu);
                    goto logger_out;
                }
                continue;
            }
            ts.tv_nsec += 200000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            wr = pthread_cond_timedwait(&log_cv, &log_mu, &ts);
            if (wr == ETIMEDOUT) {
                if (log_count == 0 && !log_stop) {
                    timed_out = 1;
                    break;
                }
                continue;
            }
            if (wr != 0) {
                pthread_mutex_unlock(&log_mu);
                goto logger_out;
            }
        }
        stop = log_stop;
        if (!timed_out && log_count > 0) {
            slot = log_q[log_head];
            have = 1;
        }
        pthread_mutex_unlock(&log_mu);
        if (timed_out) {
            admin_sample(&db);
            continue;
        }
        if (!have) {
            if (stop) {
                break;
            }
            continue;
        }
        if (database[0] && !stop) {
            int64_t deadline = mono_ms() + 60000;
            for (;;) {
                int leave;
                pthread_mutex_lock(&log_mu);
                leave = log_stop;
                pthread_mutex_unlock(&log_mu);
                if (leave) {
                    break;
                }
                if (!db) {
                    db = connect_game();
                }
                if (db && (slot.error ? insert_error(db, &slot) : insert_log(db, &slot)) == 0) {
                    break;
                }
                if (db) {
                    admin_detach();
                    mysql_close(db);
                    db = NULL;
                }
                pthread_mutex_lock(&log_mu);
                leave = log_stop;
                pthread_mutex_unlock(&log_mu);
                if (leave || mono_ms() >= deadline) {
                    break;
                }
                struct timespec ts = {0, 200 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
        }
        pthread_mutex_lock(&log_mu);
        if (log_count > 0) {
            log_head = (log_head + 1) % HLOG_CAP;
            log_count--;
        }
        stop = log_stop && log_count == 0;
        pthread_mutex_unlock(&log_mu);
        if (!stop) {
            admin_sample(&db);
        }
        if (stop) {
            break;
        }
    }
logger_out:
    admin_detach();
    if (db) {
        mysql_close(db);
    }
    return NULL;
}

static void logger_start(void) {
    if (pthread_create(&log_thread, NULL, logger_main, NULL) == 0) {
        log_thread_up = 1;
    }
}

static void logger_stop(void) {
    if (!log_thread_up) {
        return;
    }
    pthread_mutex_lock(&log_mu);
    log_stop = 1;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
    pthread_join(log_thread, NULL);
    log_thread_up = 0;
}

static int lookup_database(void) {
    MYSQL *db;
    MYSQL_STMT *st;
    MYSQL_BIND in, out;
    unsigned long in_len, out_len = 0;
    char found[65];
    my_bool is_null = 0;
    my_bool err = 0;
    unsigned int timeout = 2;
    static const char sql[] =
        "SELECT database_name FROM catalog WHERE game_name = ? OR config_name = ? LIMIT 1";
    int rc = -1;

    db = mysql_init(NULL);
    if (!db) {
        return -1;
    }
    mysql_options(db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, "core", 0, NULL, 0)) {
        note("catalog: %s\n", mysql_error(db));
        mysql_close(db);
        return -1;
    }
    st = mysql_stmt_init(db);
    if (!st || mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0) {
        note("catalog: %s\n", st ? mysql_stmt_error(st) : mysql_error(db));
        if (st) {
            mysql_stmt_close(st);
        }
        mysql_close(db);
        return -1;
    }
    memset(&in, 0, sizeof in);
    memset(&out, 0, sizeof out);
    memset(found, 0, sizeof found);
    in_len = (unsigned long)strlen(game_name);
    in.buffer_type = MYSQL_TYPE_STRING;
    in.buffer = game_name;
    in.buffer_length = in_len;
    in.length = &in_len;
    /* Two placeholders, same value. Bind twice with two structs. */
    {
        MYSQL_BIND params[2];
        unsigned long lens[2];
        memset(params, 0, sizeof params);
        lens[0] = lens[1] = in_len;
        params[0] = in;
        params[1] = in;
        params[0].length = &lens[0];
        params[1].length = &lens[1];
        if (mysql_stmt_bind_param(st, params) != 0 || mysql_stmt_execute(st) != 0) {
            note("catalog: %s\n", mysql_stmt_error(st));
            mysql_stmt_close(st);
            mysql_close(db);
            return -1;
        }
    }
    out.buffer_type = MYSQL_TYPE_STRING;
    out.buffer = found;
    out.buffer_length = sizeof found - 1;
    out.length = &out_len;
    out.is_null = &is_null;
    out.error = &err;
    if (mysql_stmt_bind_result(st, &out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("catalog: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        mysql_close(db);
        return -1;
    }
    if (mysql_stmt_fetch(st) == 0 && !is_null && !err && db_name_ok(found)) {
        copy_str(database, sizeof database, found);
        rc = 0;
    }
    mysql_stmt_close(st);
    mysql_close(db);
    return rc;
}

static int parse_i(const char *s, int *out) {
    char *end = NULL;
    long n;
    errno = 0;
    n = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || n < 0 || n > 100000) {
        return -1;
    }
    *out = (int)n;
    return 0;
}

static int read_host_conf(const char *path) {
    FILE *fp;
    char line[512];
    int lineno = 0;
    struct in_addr bind_addr;
    struct in_addr peers[CONTROL_PEERS_MAX];
    char bind_text[INET_ADDRSTRLEN];
    int bind_set = 0;
    int port = 0;
    int npeer = 0;
    int flush_min = 0;
    int flush_set = 0;
    fp = fopen(path, "r");
    if (!fp) {
        note("cannot read %s: %s\n", path, strerror(errno));
        return -1;
    }
    nspecs = 0;
    memset(&bind_addr, 0, sizeof bind_addr);
    memset(peers, 0, sizeof peers);
    if (inet_pton(AF_INET, "127.0.0.1", &bind_addr) != 1) {
        note("control bind failed\n");
        fclose(fp);
        return -1;
    }
    copy_str(bind_text, sizeof bind_text, "127.0.0.1");
    while (fgets(line, sizeof line, fp)) {
        char *hash;
        char *tok[40];
        int nt = 0;
        int overflow = 0;
        char *p;
        lineno++;
        hash = strchr(line, '#');
        if (hash) {
            *hash = '\0';
        }
        p = line;
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
                p++;
            }
            if (!*p) {
                break;
            }
            if (nt >= 40) {
                overflow = 1;
                break;
            }
            tok[nt++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
                p++;
            }
            if (*p) {
                *p++ = '\0';
            }
        }
        if (overflow) {
            note("bad line in %s:%d\n", path, lineno);
            fclose(fp);
            return -1;
        }
        if (nt == 0) {
            continue;
        }
        if (strcmp(tok[0], "database") == 0 && nt == 2) {
            if (!db_name_ok(tok[1])) {
                note("bad database in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            copy_str(database, sizeof database, tok[1]);
            continue;
        }
        if (strcmp(tok[0], "worker") == 0 && nt == 3) {
            int rate = 0;
            int slots = 0;
            char name[32];
            int g;
            if (tok[1][0] < '1' || tok[1][0] > '9' || tok[2][0] < '1' || tok[2][0] > '9' ||
                parse_i(tok[1], &rate) != 0 || rate < (int)PROTO_GM_RATE_MIN ||
                rate > (int)PROTO_GM_RATE_MAX ||
                parse_i(tok[2], &slots) != 0 || slots < 1 || slots > PLANE_POOL_MAX) {
                note("bad worker in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            if (nspecs >= PLANE_WORKERS_MAX) {
                note("too many workers in %s\n", path);
                fclose(fp);
                return -1;
            }
            snprintf(name, sizeof name, "worker%d", nspecs + 1);
            memset(&specs[nspecs], 0, sizeof specs[nspecs]);
            copy_str(specs[nspecs].name, sizeof specs[nspecs].name, name);
            specs[nspecs].phase1 = 1;
            specs[nspecs].threads = slots;
            specs[nspecs].connections = slots;
            specs[nspecs].nslots = slots;
            specs[nspecs].think_hz = rate;
            specs[nspecs].backoff_ms = 1000;
            for (g = 0; g < slots; g++) {
                specs[nspecs].slots[g].slot = g;
            }
            nspecs++;
            continue;
        }
        if (strcmp(tok[0], "control-bind") == 0 && nt == 2) {
            struct in_addr addr;
            if (bind_set || inet_pton(AF_INET, tok[1], &addr) != 1) {
                note("bad control-bind in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            bind_addr = addr;
            copy_str(bind_text, sizeof bind_text, tok[1]);
            bind_set = 1;
            continue;
        }
        if (strcmp(tok[0], "control-port") == 0 && nt == 2) {
            int n = 0;
            if (port != 0 || parse_i(tok[1], &n) != 0 || n < 1 || n > 65535) {
                note("bad control-port in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            port = n;
            continue;
        }
        if (strcmp(tok[0], "cache_flush") == 0 && nt == 2) {
            int n = 0;
            if (flush_set || parse_i(tok[1], &n) != 0 || n > 1440) {
                note("bad cache_flush in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            flush_min = n;
            flush_set = 1;
            continue;
        }
        if (strcmp(tok[0], "control-peer") == 0 && nt == 2) {
            struct in_addr addr;
            if (npeer >= CONTROL_PEERS_MAX || inet_pton(AF_INET, tok[1], &addr) != 1) {
                note("bad control-peer in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            peers[npeer++] = addr;
            continue;
        }
        note("unknown key in %s:%d\n", path, lineno);
        fclose(fp);
        return -1;
    }
    if (port < 1) {
        note("missing control-port in %s\n", path);
        fclose(fp);
        return -1;
    }
    if (bind_addr.s_addr != htonl(INADDR_LOOPBACK) && npeer < 1) {
        note("control-peer required in %s\n", path);
        fclose(fp);
        return -1;
    }
    if (gm_listen_fd >= 0 &&
        (port != control_port || bind_addr.s_addr != control_bind_addr.s_addr)) {
        note("control listener stays on %s:%d\n", control_bind_text, control_port);
    } else {
        control_bind_addr = bind_addr;
        copy_str(control_bind_text, sizeof control_bind_text, bind_text);
        control_port = port;
    }
    memcpy(control_peer, peers, sizeof control_peer);
    npeers = npeer;
    cache_flush_min = flush_min;
    fclose(fp);
    return 0;
}

static int beside_exe(const char *suffix, char *out, size_t outlen) {
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    char *slash;
    if (n <= 0) {
        return -1;
    }
    exe[n] = '\0';
    slash = strrchr(exe, '/');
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

static void resolve_bin(char *dst, size_t n, int from_flag, const char *env_key,
                        const char *suffix, const char *baked, int exec_bit) {
    int mode = exec_bit ? X_OK : R_OK;
    const char *env;
    char beside[PATH_MAX];
    if (from_flag && dst[0]) {
        return;
    }
    env = getenv(env_key);
    if (env && env[0] && access(env, mode) == 0) {
        copy_str(dst, n, env);
        return;
    }
    if (beside_exe(suffix, beside, sizeof beside) == 0 && access(beside, mode) == 0) {
        copy_str(dst, n, beside);
        return;
    }
    if (baked && baked[0]) {
        copy_str(dst, n, baked);
    }
}

static void usage(void) {
    note("usage: agenthost --game NAME --cnf PATH --core PATH --worker PATH --game-root PATH [--prove-clear N]\n");
}

static void parse_args(int argc, char **argv) {
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--game") == 0 && i + 1 < argc) {
            copy_str(game_name, sizeof game_name, argv[++i]);
            log_set_game(game_name);
        } else if (strcmp(argv[i], "--cnf") == 0 && i + 1 < argc) {
            copy_str(cnf_path, sizeof cnf_path, argv[++i]);
        } else if (strcmp(argv[i], "--core") == 0 && i + 1 < argc) {
            copy_str(core_path, sizeof core_path, argv[++i]);
            opt_core = 1;
        } else if (strcmp(argv[i], "--worker") == 0 && i + 1 < argc) {
            copy_str(worker_path, sizeof worker_path, argv[++i]);
            opt_worker = 1;
        } else if (strcmp(argv[i], "--game-root") == 0 && i + 1 < argc) {
            copy_str(game_root, sizeof game_root, argv[++i]);
        } else if (strcmp(argv[i], "--prove-clear") == 0 && i + 1 < argc) {
            int n = 0;
            if (parse_i(argv[++i], &n) != 0) {
                usage();
                exit(2);
            }
            prove_clear = n;
        } else {
            usage();
            exit(2);
        }
    }
}

static int cwd_ok(void) {
    char cwd[PATH_MAX];
    char suffix[96];
    size_t clen;
    size_t slen;
    if (!getcwd(cwd, sizeof cwd)) {
        note("getcwd: %s\n", strerror(errno));
        return -1;
    }
    snprintf(suffix, sizeof suffix, "/%s/agent", game_name);
    clen = strlen(cwd);
    slen = strlen(suffix);
    if (clen < slen || strcmp(cwd + clen - slen, suffix) != 0) {
        note("working directory %s is not %s\n", cwd, suffix);
        return -1;
    }
    return 0;
}

static void arm_signals(void) {
    sigset_t block;
    struct sigaction sa;
    sigemptyset(&block);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    signal_fd = signalfd(-1, &block, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signal_fd < 0) {
        note("signalfd: %s\n", strerror(errno));
        exit(1);
    }
}

static void grid_close(void) {
    if (grid_db) {
        mysql_close(grid_db);
        grid_db = NULL;
    }
}

static int grid_open(void) {
    unsigned int timeout = 2;
    if (!database[0]) {
        return 0;
    }
    if (grid_db) {
        return 0;
    }
    grid_db = mysql_init(NULL);
    if (!grid_db) {
        note("caste: connect failed\n");
        return -1;
    }
    mysql_options(grid_db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(grid_db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(grid_db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(grid_db, NULL, NULL, NULL, database, 0, NULL, 0)) {
        note("caste: %s\n", mysql_error(grid_db));
        mysql_close(grid_db);
        grid_db = NULL;
        return -1;
    }
    mysql_autocommit(grid_db, 1);
    mysql_set_character_set(grid_db, "utf8mb4");
    return 0;
}

static MYSQL_STMT *grid_prepare(const char *sql) {
    MYSQL_STMT *st;
    if (!grid_db) {
        note("caste: database\n");
        return NULL;
    }
    st = mysql_stmt_init(grid_db);
    if (!st || mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0) {
        note("caste: %s\n", st ? mysql_stmt_error(st) : mysql_error(grid_db));
        if (st) {
            mysql_stmt_close(st);
        }
        return NULL;
    }
    return st;
}

static void slot_wipe(struct slot_spec *sl) {
    int slot = sl->slot;
    memset(sl, 0, sizeof *sl);
    sl->slot = slot;
}

/* 0 found, 1 no row, -1 error. */
static int grid_lookup_id(const char *sql, const char *name, uint64_t *id) {
    MYSQL_STMT *st;
    MYSQL_BIND in;
    MYSQL_BIND out;
    unsigned long nlen = 0;
    uint64_t value = 0;
    my_bool is_null = 0;
    my_bool err = 0;
    int fetch;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(&in, 0, sizeof in);
    memset(&out, 0, sizeof out);
    bind_str(&in, name, &nlen);
    out.buffer_type = MYSQL_TYPE_LONGLONG;
    out.buffer = &value;
    out.is_unsigned = 1;
    out.is_null = &is_null;
    out.error = &err;
    if (mysql_stmt_bind_param(st, &in) != 0 || mysql_stmt_execute(st) != 0 ||
        mysql_stmt_bind_result(st, &out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    fetch = mysql_stmt_fetch(st);
    mysql_stmt_close(st);
    if (fetch == MYSQL_NO_DATA) {
        return 1;
    }
    if (fetch != 0 || is_null || err || value == 0) {
        note("caste: lookup failed\n");
        return -1;
    }
    *id = value;
    return 0;
}

static int grid_clear_slot(const char *worker, int slot) {
    static const char sql[] =
        "UPDATE worker_slot SET caste_id=NULL, script=NULL "
        "WHERE worker_name=? AND slot=?";
    MYSQL_STMT *st;
    MYSQL_BIND b[2];
    unsigned long wlen = 0;
    unsigned char slot_u;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    slot_u = (unsigned char)slot;
    memset(b, 0, sizeof b);
    bind_str(&b[0], worker, &wlen);
    b[1].buffer_type = MYSQL_TYPE_TINY;
    b[1].buffer = &slot_u;
    b[1].is_unsigned = 1;
    if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static int grid_delete_caste(uint64_t id) {
    static const char sql[] = "DELETE FROM caste WHERE id=?";
    MYSQL_STMT *st;
    MYSQL_BIND in;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(&in, 0, sizeof in);
    bind_u64(&in, &id);
    if (mysql_stmt_bind_param(st, &in) != 0 || mysql_stmt_execute(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

/* 0 when the stored display name fits sl->display. */
static int take_display(char *dst, size_t cap, const char *src, unsigned long len,
                        my_bool is_null, my_bool err) {
    if (dst == NULL || cap < 2 || is_null || err || src == NULL || len == 0 || len > 63 ||
        len >= cap) {
        return -1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
    return 0;
}

static int grid_fill_caste(const char *worker, int slot, uint64_t agent_id,
                           const char *script, int rate, uint64_t *caste_id,
                           unsigned *ordinal_out, char *display, size_t display_cap) {
    static const char qmax[] =
        "SELECT CAST(COALESCE(MAX(ordinal), 0) AS UNSIGNED) FROM caste "
        "WHERE agent_id=? AND caste_type=?";
    static const char qins[] =
        "INSERT INTO caste (agent_id, caste_type, ordinal, think_hz) VALUES (?, ?, ?, ?)";
    static const char qname[] = "SELECT display_name FROM caste WHERE id=?";
    static const char qupd[] =
        "UPDATE worker_slot SET caste_id=?, script=? "
        "WHERE worker_name=? AND slot=? AND caste_id IS NULL AND script IS NULL";
    MYSQL_STMT *st = NULL;
    MYSQL_BIND b[5];
    MYSQL_BIND out;
    unsigned long lens[2];
    uint64_t max_ord = 0;
    uint64_t new_id = 0;
    unsigned ordinal = 0;
    unsigned char slot_u;
    unsigned char rate_u;
    char name[65];
    unsigned long name_len = 0;
    my_bool is_null = 0;
    my_bool err = 0;
    int fetch;
    if (mysql_autocommit(grid_db, 0) != 0) {
        note("caste: %s\n", mysql_error(grid_db));
        return -1;
    }
    st = grid_prepare(qmax);
    if (!st) {
        goto fail;
    }
    memset(b, 0, sizeof b);
    memset(&out, 0, sizeof out);
    bind_u64(&b[0], &agent_id);
    bind_str(&b[1], script, &lens[0]);
    out.buffer_type = MYSQL_TYPE_LONGLONG;
    out.buffer = &max_ord;
    out.is_unsigned = 1;
    out.is_null = &is_null;
    out.error = &err;
    if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0 ||
        mysql_stmt_bind_result(st, &out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        goto fail;
    }
    fetch = mysql_stmt_fetch(st);
    mysql_stmt_close(st);
    st = NULL;
    if (fetch != 0 || is_null || err || max_ord >= (uint64_t)UINT32_MAX) {
        note("caste: ordinal exhausted\n");
        goto fail;
    }
    ordinal = (unsigned)max_ord + 1u;
    st = grid_prepare(qins);
    if (!st) {
        goto fail;
    }
    rate_u = (unsigned char)rate;
    memset(b, 0, sizeof b);
    bind_u64(&b[0], &agent_id);
    bind_str(&b[1], script, &lens[0]);
    b[2].buffer_type = MYSQL_TYPE_LONG;
    b[2].buffer = &ordinal;
    b[2].is_unsigned = 1;
    b[3].buffer_type = MYSQL_TYPE_TINY;
    b[3].buffer = &rate_u;
    b[3].is_unsigned = 1;
    if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        goto fail;
    }
    new_id = (uint64_t)mysql_stmt_insert_id(st);
    mysql_stmt_close(st);
    st = NULL;
    if (new_id == 0 || new_id > (uint64_t)INT32_MAX) {
        note("caste: id does not fit\n");
        goto fail;
    }
    st = grid_prepare(qname);
    if (!st) {
        goto fail;
    }
    memset(b, 0, sizeof b);
    memset(&out, 0, sizeof out);
    memset(name, 0, sizeof name);
    is_null = 0;
    err = 0;
    name_len = 0;
    bind_u64(&b[0], &new_id);
    out.buffer_type = MYSQL_TYPE_STRING;
    out.buffer = name;
    out.buffer_length = sizeof name;
    out.length = &name_len;
    out.is_null = &is_null;
    out.error = &err;
    if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0 ||
        mysql_stmt_bind_result(st, &out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        goto fail;
    }
    fetch = mysql_stmt_fetch(st);
    mysql_stmt_close(st);
    st = NULL;
    if (fetch != 0 || take_display(display, display_cap, name, name_len, is_null, err) != 0) {
        note("caste: display name\n");
        goto fail;
    }
    st = grid_prepare(qupd);
    if (!st) {
        goto fail;
    }
    slot_u = (unsigned char)slot;
    memset(b, 0, sizeof b);
    bind_u64(&b[0], &new_id);
    bind_str(&b[1], script, &lens[0]);
    bind_str(&b[2], worker, &lens[1]);
    b[3].buffer_type = MYSQL_TYPE_TINY;
    b[3].buffer = &slot_u;
    b[3].is_unsigned = 1;
    if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        goto fail;
    }
    if (mysql_stmt_affected_rows(st) != 1) {
        note("caste: slot was not empty\n");
        goto fail;
    }
    mysql_stmt_close(st);
    st = NULL;
    if (mysql_commit(grid_db) != 0) {
        note("caste: %s\n", mysql_error(grid_db));
        goto fail;
    }
    mysql_autocommit(grid_db, 1);
    *caste_id = new_id;
    *ordinal_out = ordinal;
    return 0;
fail:
    if (st) {
        mysql_stmt_close(st);
    }
    mysql_rollback(grid_db);
    mysql_autocommit(grid_db, 1);
    return -1;
}

/* 0, 1, or 2 (two or more). -1 on error. The one-row case fills id, ordinal, and display. */
static int grid_unplaced(uint64_t agent_id, const char *script, int rate, uint64_t *id_out,
                         unsigned *ordinal_out, char *display, size_t display_cap) {
    static const char sql[] =
        "SELECT c.id, c.ordinal, c.display_name FROM caste c "
        "WHERE c.agent_id=? AND c.caste_type=? AND c.think_hz=? "
        "AND NOT EXISTS (SELECT 1 FROM worker_slot w WHERE w.caste_id=c.id) "
        "ORDER BY c.ordinal LIMIT 2";
    MYSQL_STMT *st;
    MYSQL_BIND in[3];
    unsigned char rate_u;
    MYSQL_BIND out[3];
    unsigned long slen = 0;
    unsigned long name_len = 0;
    uint64_t id = 0;
    uint32_t ordinal = 0;
    char name[65];
    my_bool nulls[3];
    my_bool errs[3];
    int count = 0;
    int fetch;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(in, 0, sizeof in);
    memset(out, 0, sizeof out);
    memset(nulls, 0, sizeof nulls);
    memset(errs, 0, sizeof errs);
    memset(name, 0, sizeof name);
    rate_u = (unsigned char)rate;
    bind_u64(&in[0], &agent_id);
    bind_str(&in[1], script, &slen);
    in[2].buffer_type = MYSQL_TYPE_TINY;
    in[2].buffer = &rate_u;
    in[2].is_unsigned = 1;
    out[0].buffer_type = MYSQL_TYPE_LONGLONG;
    out[0].buffer = &id;
    out[0].is_unsigned = 1;
    out[0].is_null = &nulls[0];
    out[0].error = &errs[0];
    out[1].buffer_type = MYSQL_TYPE_LONG;
    out[1].buffer = &ordinal;
    out[1].is_unsigned = 1;
    out[1].is_null = &nulls[1];
    out[1].error = &errs[1];
    out[2].buffer_type = MYSQL_TYPE_STRING;
    out[2].buffer = name;
    out[2].buffer_length = sizeof name;
    out[2].length = &name_len;
    out[2].is_null = &nulls[2];
    out[2].error = &errs[2];
    if (mysql_stmt_bind_param(st, in) != 0 || mysql_stmt_execute(st) != 0 ||
        mysql_stmt_bind_result(st, out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    while ((fetch = mysql_stmt_fetch(st)) == 0) {
        if (nulls[0] || nulls[1] || errs[0] || errs[1] || id == 0 || ordinal < 1u ||
            take_display(display, display_cap, name, name_len, nulls[2], errs[2]) != 0) {
            mysql_stmt_close(st);
            note("caste: unplaced row\n");
            return -1;
        }
        if (count == 0) {
            *id_out = id;
            *ordinal_out = ordinal;
        }
        count++;
        name_len = 0;
        memset(name, 0, sizeof name);
    }
    mysql_stmt_close(st);
    if (fetch != MYSQL_NO_DATA) {
        note("caste: unplaced fetch\n");
        return -1;
    }
    return count;
}

/* 0 unplaced, 1 placed in some worker_slot, 2 no such caste, -1 error.
 * A found row also fills display.
 */
static int grid_caste_place(uint64_t agent_id, const char *script, unsigned ordinal,
                            uint64_t *id_out, int *rate_out, char *display,
                            size_t display_cap) {
    static const char sql[] =
        "SELECT c.id, (SELECT COUNT(*) FROM worker_slot w WHERE w.caste_id=c.id), "
        "c.display_name, c.think_hz FROM caste c "
        "WHERE c.agent_id=? AND c.caste_type=? AND c.ordinal=?";
    MYSQL_STMT *st;
    MYSQL_BIND in[3];
    MYSQL_BIND out[4];
    unsigned char rate_u = 0;
    unsigned long slen = 0;
    unsigned long name_len = 0;
    uint64_t id = 0;
    uint64_t placed = 0;
    uint32_t ord = ordinal;
    char name[65];
    my_bool nulls[4];
    my_bool errs[4];
    int fetch;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(in, 0, sizeof in);
    memset(out, 0, sizeof out);
    memset(nulls, 0, sizeof nulls);
    memset(errs, 0, sizeof errs);
    memset(name, 0, sizeof name);
    bind_u64(&in[0], &agent_id);
    bind_str(&in[1], script, &slen);
    in[2].buffer_type = MYSQL_TYPE_LONG;
    in[2].buffer = &ord;
    in[2].is_unsigned = 1;
    out[0].buffer_type = MYSQL_TYPE_LONGLONG;
    out[0].buffer = &id;
    out[0].is_unsigned = 1;
    out[0].is_null = &nulls[0];
    out[0].error = &errs[0];
    out[1].buffer_type = MYSQL_TYPE_LONGLONG;
    out[1].buffer = &placed;
    out[1].is_unsigned = 1;
    out[1].is_null = &nulls[1];
    out[1].error = &errs[1];
    out[2].buffer_type = MYSQL_TYPE_STRING;
    out[2].buffer = name;
    out[2].buffer_length = sizeof name;
    out[2].length = &name_len;
    out[2].is_null = &nulls[2];
    out[2].error = &errs[2];
    out[3].buffer_type = MYSQL_TYPE_TINY;
    out[3].buffer = &rate_u;
    out[3].is_unsigned = 1;
    out[3].is_null = &nulls[3];
    out[3].error = &errs[3];
    if (mysql_stmt_bind_param(st, in) != 0 || mysql_stmt_execute(st) != 0 ||
        mysql_stmt_bind_result(st, out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    fetch = mysql_stmt_fetch(st);
    mysql_stmt_close(st);
    if (fetch == MYSQL_NO_DATA) {
        return 2;
    }
    if (fetch != 0 || nulls[0] || nulls[1] || nulls[3] || errs[0] || errs[1] || errs[3] ||
        id == 0 || id > (uint64_t)INT32_MAX || rate_u < PROTO_GM_RATE_MIN ||
        rate_u > PROTO_GM_RATE_MAX ||
        take_display(display, display_cap, name, name_len, nulls[2], errs[2]) != 0) {
        note("caste: place lookup\n");
        return -1;
    }
    *id_out = id;
    *rate_out = (int)rate_u;
    return placed > 0 ? 1 : 0;
}

static int grid_attach(const char *worker, int slot, uint64_t caste_id, const char *script) {
    static const char sql[] =
        "UPDATE worker_slot SET caste_id=?, script=? "
        "WHERE worker_name=? AND slot=? AND caste_id IS NULL AND script IS NULL";
    MYSQL_STMT *st;
    MYSQL_BIND b[4];
    unsigned long lens[2];
    unsigned char slot_u;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    slot_u = (unsigned char)slot;
    memset(b, 0, sizeof b);
    bind_u64(&b[0], &caste_id);
    bind_str(&b[1], script, &lens[0]);
    bind_str(&b[2], worker, &lens[1]);
    b[3].buffer_type = MYSQL_TYPE_TINY;
    b[3].buffer = &slot_u;
    b[3].is_unsigned = 1;
    if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    if (mysql_stmt_affected_rows(st) != 1) {
        note("caste: slot was not empty\n");
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

/* Clear every placement of this caste, then delete the row. 0 deleted one row. */
static int grid_drop_caste(uint64_t id) {
    static const char sql[] =
        "UPDATE worker_slot SET caste_id=NULL, script=NULL WHERE caste_id=?";
    MYSQL_STMT *st;
    MYSQL_BIND in;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(&in, 0, sizeof in);
    bind_u64(&in, &id);
    if (mysql_stmt_bind_param(st, &in) != 0 || mysql_stmt_execute(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return grid_delete_caste(id);
}

static int grid_insert_missing(void) {
    static const char sql[] =
        "INSERT INTO worker_slot (worker_name, slot, think_hz) VALUES (?, ?, ?) "
        "ON DUPLICATE KEY UPDATE think_hz=?";
    int i;
    int s;
    for (i = 0; i < nspecs; i++) {
        for (s = 0; s < specs[i].nslots; s++) {
            MYSQL_STMT *st;
            MYSQL_BIND b[4];
            unsigned long wlen = 0;
            unsigned char slot_u = (unsigned char)specs[i].slots[s].slot;
            unsigned char rate_u = (unsigned char)specs[i].think_hz;
            st = grid_prepare(sql);
            if (!st) {
                return -1;
            }
            memset(b, 0, sizeof b);
            bind_str(&b[0], specs[i].name, &wlen);
            b[1].buffer_type = MYSQL_TYPE_TINY;
            b[1].buffer = &slot_u;
            b[1].is_unsigned = 1;
            b[2].buffer_type = MYSQL_TYPE_TINY;
            b[2].buffer = &rate_u;
            b[2].is_unsigned = 1;
            b[3].buffer_type = MYSQL_TYPE_TINY;
            b[3].buffer = &rate_u;
            b[3].is_unsigned = 1;
            if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
                note("caste: %s\n", mysql_stmt_error(st));
                mysql_stmt_close(st);
                return -1;
            }
            mysql_stmt_close(st);
        }
    }
    return 0;
}

static int grid_caste_info(uint64_t id, char *type, size_t type_cap, unsigned *ordinal,
                           char *owner, size_t owner_cap, uint64_t *agent_id, char *display,
                           size_t display_cap) {
    static const char sql[] =
        "SELECT c.caste_type, c.ordinal, a.agent_name, c.agent_id, c.display_name "
        "FROM caste c JOIN agent a ON a.id = c.agent_id WHERE c.id=?";
    MYSQL_STMT *st;
    MYSQL_BIND in;
    MYSQL_BIND out[5];
    char type_buf[33];
    char owner_buf[33];
    char name[65];
    unsigned long type_len = 0;
    unsigned long owner_len = 0;
    unsigned long name_len = 0;
    unsigned ord = 0;
    uint64_t owner_id = 0;
    my_bool nulls[5];
    my_bool errs[5];
    int fetch;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(&in, 0, sizeof in);
    memset(out, 0, sizeof out);
    memset(type_buf, 0, sizeof type_buf);
    memset(owner_buf, 0, sizeof owner_buf);
    memset(name, 0, sizeof name);
    memset(nulls, 0, sizeof nulls);
    memset(errs, 0, sizeof errs);
    bind_u64(&in, &id);
    out[0].buffer_type = MYSQL_TYPE_STRING;
    out[0].buffer = type_buf;
    out[0].buffer_length = sizeof type_buf;
    out[0].length = &type_len;
    out[0].is_null = &nulls[0];
    out[0].error = &errs[0];
    out[1].buffer_type = MYSQL_TYPE_LONG;
    out[1].buffer = &ord;
    out[1].is_unsigned = 1;
    out[1].is_null = &nulls[1];
    out[1].error = &errs[1];
    out[2].buffer_type = MYSQL_TYPE_STRING;
    out[2].buffer = owner_buf;
    out[2].buffer_length = sizeof owner_buf;
    out[2].length = &owner_len;
    out[2].is_null = &nulls[2];
    out[2].error = &errs[2];
    out[3].buffer_type = MYSQL_TYPE_LONGLONG;
    out[3].buffer = &owner_id;
    out[3].is_unsigned = 1;
    out[3].is_null = &nulls[3];
    out[3].error = &errs[3];
    out[4].buffer_type = MYSQL_TYPE_STRING;
    out[4].buffer = name;
    out[4].buffer_length = sizeof name;
    out[4].length = &name_len;
    out[4].is_null = &nulls[4];
    out[4].error = &errs[4];
    if (mysql_stmt_bind_param(st, &in) != 0 || mysql_stmt_execute(st) != 0 ||
        mysql_stmt_bind_result(st, out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    fetch = mysql_stmt_fetch(st);
    mysql_stmt_close(st);
    if (fetch == MYSQL_NO_DATA) {
        return 1;
    }
    if (fetch != 0 || nulls[0] || nulls[1] || nulls[2] || nulls[3] ||
        errs[0] || errs[1] || errs[2] || errs[3] ||
        type_len == 0 || type_len > 31 || owner_len == 0 || owner_len > 31 ||
        ord < 1u || owner_id == 0 ||
        take_display(display, display_cap, name, name_len, nulls[4], errs[4]) != 0) {
        return -1;
    }
    type_buf[type_len] = '\0';
    owner_buf[owner_len] = '\0';
    copy_str(type, type_cap, type_buf);
    copy_str(owner, owner_cap, owner_buf);
    *ordinal = ord;
    *agent_id = owner_id;
    return 0;
}

static void grid_take(struct worker_spec *w, struct slot_spec *sl,
                      const char *key, const char *script, const char *caste_type,
                      unsigned ordinal, uint64_t agent_row, uint64_t caste_row,
                      int plane_b, int fresh, const char *stored_display) {
    sl->kind = PROTO_LOGIN_AGENT;
    sl->ordinal = ordinal;
    sl->agent_row = agent_row;
    sl->caste_row = caste_row;
    sl->caste_id = plane_b;
    sl->db_placed = 1;
    sl->caste_fresh = fresh;
    copy_str(sl->key_name, sizeof sl->key_name, key);
    copy_str(sl->selector, sizeof sl->selector, script);
    sl->display[0] = '\0';
    if (stored_display != NULL && stored_display[0] != '\0') {
        copy_str(sl->display, sizeof sl->display, stored_display);
    } else if (ordinal >= 1u && caste_type != NULL && caste_type[0] != '\0') {
        snprintf(sl->display, sizeof sl->display, "%s-%u", caste_type, ordinal);
    }
    (void)w;
}

static int find_worker(const char *name);

static int grid_restore(void) {
    static const char sql[] =
        "SELECT worker_name, slot, caste_id, script FROM worker_slot "
        "WHERE caste_id IS NOT NULL OR script IS NOT NULL";
    MYSQL_STMT *st;
    MYSQL_BIND out[4];
    char worker[33];
    char script[33];
    unsigned long worker_len = 0;
    unsigned long script_len = 0;
    unsigned char slot_u = 0;
    uint64_t caste_id = 0;
    my_bool nulls[4];
    my_bool errs[4];
    int fetch;
    st = grid_prepare(sql);
    if (!st) {
        return -1;
    }
    memset(out, 0, sizeof out);
    out[0].buffer_type = MYSQL_TYPE_STRING;
    out[0].buffer = worker;
    out[0].buffer_length = sizeof worker;
    out[0].length = &worker_len;
    out[0].is_null = &nulls[0];
    out[0].error = &errs[0];
    out[1].buffer_type = MYSQL_TYPE_TINY;
    out[1].buffer = &slot_u;
    out[1].is_unsigned = 1;
    out[1].is_null = &nulls[1];
    out[1].error = &errs[1];
    out[2].buffer_type = MYSQL_TYPE_LONGLONG;
    out[2].buffer = &caste_id;
    out[2].is_unsigned = 1;
    out[2].is_null = &nulls[2];
    out[2].error = &errs[2];
    out[3].buffer_type = MYSQL_TYPE_STRING;
    out[3].buffer = script;
    out[3].buffer_length = sizeof script;
    out[3].length = &script_len;
    out[3].is_null = &nulls[3];
    out[3].error = &errs[3];
    if (mysql_stmt_execute(st) != 0 || mysql_stmt_bind_result(st, out) != 0 ||
        mysql_stmt_store_result(st) != 0) {
        note("caste: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    for (;;) {
        int index;
        struct slot_spec *sl;
        char type[32];
        char owner[32];
        char display[64];
        unsigned ordinal = 0;
        uint64_t agent_id = 0;
        int ck;
        memset(worker, 0, sizeof worker);
        memset(script, 0, sizeof script);
        memset(nulls, 0, sizeof nulls);
        memset(errs, 0, sizeof errs);
        worker_len = 0;
        script_len = 0;
        slot_u = 0;
        caste_id = 0;
        fetch = mysql_stmt_fetch(st);
        if (fetch == MYSQL_NO_DATA) {
            break;
        }
        if (fetch != 0 || nulls[0] || nulls[1] || errs[0] || errs[1]) {
            note("caste: restore row\n");
            continue;
        }
        worker[sizeof worker - 1] = '\0';
        index = find_worker(worker);
        if (index < 0 || slot_u >= specs[index].nslots) {
            note("caste: %s slot %u past conf\n", worker, slot_u);
            continue;
        }
        sl = &specs[index].slots[slot_u];
        if (nulls[2] || nulls[3] || errs[2] || errs[3] || script_len == 0 || script_len > 31 ||
            caste_id == 0 || caste_id > (uint64_t)INT32_MAX) {
            note("caste: %s slot %u bad row\n", worker, slot_u);
            grid_clear_slot(worker, slot_u);
            continue;
        }
        script[script_len] = '\0';
        ck = grid_caste_info(caste_id, type, sizeof type, &ordinal, owner, sizeof owner, &agent_id,
                             display, sizeof display);
        if (ck < 0) {
            note("caste: %s slot %u display\n", worker, slot_u);
            mysql_stmt_close(st);
            return -1;
        }
        if (ck > 0) {
            note("caste: %s slot %u missing caste\n", worker, slot_u);
            grid_clear_slot(worker, slot_u);
            continue;
        }
        grid_take(&specs[index], sl, owner, script, type, ordinal, agent_id, caste_id,
                  (int)caste_id, 0, display);
    }
    mysql_stmt_close(st);
    return 0;
}

static int grid_sync(void) {
    if (!database[0]) {
        return 0;
    }
    if (grid_open() != 0) {
        return -1;
    }
    if (grid_insert_missing() != 0 || grid_restore() != 0) {
        return -1;
    }
    return 0;
}

/* A failed insert removes the row it just created. A failed reattach
 * or a failed restore clears the cell and keeps the caste row.
 */
static void undo_place(int index, int si) {
    struct slot_spec *sl = &specs[index].slots[si];
    if (sl->db_placed && database[0] && grid_open() == 0) {
        if (sl->caste_fresh && sl->caste_row != 0) {
            grid_delete_caste(sl->caste_row);
        }
        grid_clear_slot(specs[index].name, sl->slot);
    }
    slot_wipe(sl);
}

/* Unload frees the cell and keeps the caste row. */
static void unplace_keep(int index, int si) {
    struct slot_spec *sl = &specs[index].slots[si];
    if (sl->db_placed && database[0] && grid_open() == 0) {
        grid_clear_slot(specs[index].name, sl->slot);
    }
    slot_wipe(sl);
}

static int think_name_empty(const struct plane_msg *msg) {
    int i;
    for (i = 0; i < 32; i++) {
        if (msg->name[i] != '\0') {
            return 0;
        }
    }
    return 1;
}

static int send_slot_op(int index, int si, int op) {
    struct plane_msg msg;
    struct slot_spec *sl = &specs[index].slots[si];
    uint32_t accepted = 0;
    int rc;
    memset(&msg, 0, sizeof msg);
    msg.id = next_id++;
    msg.op = op;
    msg.a = sl->slot;
    if (op == PLANE_OP_LOAD) {
        msg.b = sl->caste_id;
        msg.flags = (uint32_t)PROTO_LOGIN_AGENT;
        copy_str(msg.name, sizeof msg.name, sl->selector);
        copy_str(msg.key, sizeof msg.key, sl->key_name);
        copy_str(msg.caste, sizeof msg.caste, sl->display);
    }
    rc = plane_try_send(plane, index, &msg, 1, &accepted);
    if (rc == 0 && accepted == 1) {
        sl->op_id = msg.id;
        sl->op = op;
        sl->inflight = 1;
        return 0;
    }
    return -1;
}

static int loads_settled(int index) {
    int s;
    for (s = 0; s < specs[index].nslots; s++) {
        if (specs[index].slots[s].op_id != 0 || !specs[index].slots[s].answered) {
            return 0;
        }
    }
    return 1;
}

static void advance_phase1(int index) {
    struct worker_spec *w = &specs[index];
    int s;
    if (w->boot == 0) {
        int pending = 0;
        for (s = 0; s < w->nslots; s++) {
            if (w->slots[s].answered || w->slots[s].op_id != 0) {
                continue;
            }
            /* Empty at boot. GM load fills the selector. Do not log in. */
            if (w->slots[s].selector[0] == '\0') {
                w->slots[s].answered = 1;
                continue;
            }
            if (send_slot_op(index, s, PLANE_OP_LOAD) != 0) {
                pending = 1;
            }
        }
        if (!pending) {
            w->boot = 1;
        }
        return;
    }
    if (w->boot == 1) {
        if (!loads_settled(index)) {
            return;
        }
        if (prove_clear == 0 && w->nslots > 0 && w->slots[0].slot == 0 && w->slots[0].ready) {
            w->boot = 2;
        } else {
            w->boot = 6;
            return;
        }
    }
    if (w->boot == 2) {
        if (send_slot_op(index, 0, PLANE_OP_CLEAR) != 0) {
            return;
        }
        w->slots[0].ready = 0;
        w->boot = 3;
        return;
    }
    if (w->boot == 3) {
        if (w->slots[0].op_id != 0) {
            return;
        }
        w->slots[0].answered = 0;
        w->boot = 4;
    }
    if (w->boot == 4) {
        if (send_slot_op(index, 0, PLANE_OP_LOAD) != 0) {
            return;
        }
        w->boot = 5;
        return;
    }
    if (w->boot == 5) {
        if (w->slots[0].op_id != 0) {
            return;
        }
        w->boot = 6;
    }
}

static void send_one_think(int index, int32_t slot, int32_t caste) {
    struct plane_msg msg;
    uint32_t accepted = 0;
    memset(&msg, 0, sizeof msg);
    msg.id = next_id++;
    msg.op = PLANE_OP_THINK;
    msg.a = slot;
    msg.b = caste;
    if (!think_name_empty(&msg)) {
        note("THINK slot name is not empty\n");
        exit(1);
    }
    plane_try_send(plane, index, &msg, 1, &accepted);
}

/* One grid per worker. Slot s is due at origin + n * period + s * step.
   A pass posts only the earliest due slot, and only when it is ready. */
static int think_gap_ms(int rate);
static int think_live[PLANE_WORKERS_MAX];
static int64_t think_due[PLANE_WORKERS_MAX][PLANE_POOL_MAX];
static int cache_live[PLANE_WORKERS_MAX];
static int64_t cache_due[PLANE_WORKERS_MAX][PLANE_POOL_MAX];

static void think_grid_clear(int index) {
    if (index >= 0 && index < PLANE_WORKERS_MAX) {
        think_live[index] = 0;
    }
}

static void think_grid_clear_all(void) {
    int i;
    for (i = 0; i < PLANE_WORKERS_MAX; i++) {
        think_live[i] = 0;
    }
}

static int think_period_ms(int index) {
    return think_gap_ms(specs[index].think_hz);
}

static void think_advance(int index, int slot, int64_t now, int period) {
    int64_t due = think_due[index][slot];
    int64_t late;
    int64_t jumps;
    if (now < due) {
        return;
    }
    if (period < 1) {
        period = 1;
    }
    late = now - due;
    jumps = late / period + 1;
    think_due[index][slot] = due + jumps * period;
}

static void think_arm(int index, int64_t now) {
    int nslots = specs[index].nslots;
    int period = think_period_ms(index);
    int step;
    int s;
    if (nslots < 1) {
        nslots = 1;
    }
    if (nslots > PLANE_POOL_MAX) {
        nslots = PLANE_POOL_MAX;
    }
    step = period / nslots;
    for (s = 0; s < nslots; s++) {
        think_due[index][s] = now + (int64_t)s * step;
    }
    think_live[index] = 1;
}

static void think_worker(int index, int64_t now) {
    int nslots = specs[index].nslots;
    int period;
    int earliest = -1;
    int s;
    if (nslots < 1 || nslots > PLANE_POOL_MAX) {
        think_live[index] = 0;
        return;
    }
    period = think_period_ms(index);
    if (!think_live[index]) {
        think_arm(index, now);
    }
    for (s = 0; s < nslots; s++) {
        if (now < think_due[index][s]) {
            continue;
        }
        if (earliest < 0 || think_due[index][s] < think_due[index][earliest]) {
            earliest = s;
        }
    }
    if (earliest >= 0 && specs[index].slots[earliest].ready) {
        send_one_think(index, specs[index].slots[earliest].slot,
                       specs[index].slots[earliest].caste_id);
    }
    for (s = 0; s < nslots; s++) {
        think_advance(index, s, now, period);
    }
}

static int think_wait_ms(int64_t now) {
    int wait_ms = 200;
    int i;
    int s;
    for (i = 0; i < nspecs; i++) {
        int nslots;
        if (!think_live[i]) {
            continue;
        }
        nslots = specs[i].nslots;
        if (nslots > PLANE_POOL_MAX) {
            nslots = PLANE_POOL_MAX;
        }
        for (s = 0; s < nslots; s++) {
            int64_t gap = think_due[i][s] - now;
            int g;
            if (gap <= 0) {
                g = 0;
            } else if (gap > 200) {
                g = 200;
            } else {
                g = (int)gap;
            }
            if (g < wait_ms) {
                wait_ms = g;
            }
        }
    }
    for (i = 0; i < nspecs; i++) {
        int nslots;
        if (!cache_live[i]) {
            continue;
        }
        nslots = specs[i].nslots;
        if (nslots > PLANE_POOL_MAX) {
            nslots = PLANE_POOL_MAX;
        }
        for (s = 0; s < nslots; s++) {
            int64_t gap = cache_due[i][s] - now;
            int g;
            if (gap <= 0) {
                g = 0;
            } else if (gap > 200) {
                g = 200;
            } else {
                g = (int)gap;
            }
            if (g < wait_ms) {
                wait_ms = g;
            }
        }
    }
    return wait_ms;
}

/* One flush grid per worker. Slot s is first due at now + s * step,
   then every period. A pass sends only the earliest due slot and
   does not move any other due slot. A ring that does not accept the
   message leaves that slot due. */
static int cache_period_ms(void) {
    return cache_flush_min * 60 * 1000;
}

static void cache_grid_clear(int index) {
    if (index >= 0 && index < PLANE_WORKERS_MAX) {
        cache_live[index] = 0;
    }
}

static void cache_grid_clear_all(void) {
    int i;
    for (i = 0; i < PLANE_WORKERS_MAX; i++) {
        cache_live[i] = 0;
    }
}

static void cache_advance(int index, int slot, int64_t now, int period) {
    int64_t due = cache_due[index][slot];
    int64_t late;
    int64_t jumps;
    if (now < due) {
        return;
    }
    if (period < 1) {
        period = 1;
    }
    late = now - due;
    jumps = late / period + 1;
    cache_due[index][slot] = due + jumps * period;
}

static void cache_arm(int index, int64_t now) {
    int nslots = specs[index].nslots;
    int period = cache_period_ms();
    int step;
    int s;
    if (nslots < 1) {
        nslots = 1;
    }
    if (nslots > PLANE_POOL_MAX) {
        nslots = PLANE_POOL_MAX;
    }
    step = period / nslots;
    for (s = 0; s < nslots; s++) {
        cache_due[index][s] = now + (int64_t)s * step;
    }
    cache_live[index] = 1;
}

static int send_one_cache(int index, int32_t slot) {
    struct plane_msg msg;
    uint32_t accepted = 0;
    int rc;
    memset(&msg, 0, sizeof msg);
    msg.id = next_id++;
    msg.op = PLANE_OP_CACHE;
    msg.a = slot;
    rc = plane_try_send(plane, index, &msg, 1, &accepted);
    if (rc == 0 && accepted == 1) {
        return 0;
    }
    return -1;
}

static void cache_worker(int index, int64_t now) {
    int nslots = specs[index].nslots;
    int period;
    int earliest = -1;
    int s;
    if (cache_flush_min <= 0) {
        return;
    }
    if (nslots < 1 || nslots > PLANE_POOL_MAX) {
        cache_live[index] = 0;
        return;
    }
    period = cache_period_ms();
    if (!cache_live[index]) {
        cache_arm(index, now);
    }
    for (s = 0; s < nslots; s++) {
        if (now < cache_due[index][s]) {
            continue;
        }
        if (earliest < 0 || cache_due[index][s] < cache_due[index][earliest]) {
            earliest = s;
        }
    }
    if (earliest < 0) {
        return;
    }
    if (send_one_cache(index, specs[index].slots[earliest].slot) != 0) {
        return;
    }
    cache_advance(index, earliest, now, period);
}

static int write_full(int fd, const void *buf, size_t n) {
    const char *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (w == 0) {
            return -1;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_full_ms(int fd, void *buf, size_t n, int ms) {
    char *p = buf;
    int64_t deadline = mono_ms() + ms;
    while (n > 0) {
        struct pollfd pfd;
        int wait;
        ssize_t r;
        int64_t now = mono_ms();
        if (now >= deadline) {
            return -1;
        }
        wait = (int)(deadline - now);
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (poll(&pfd, 1, wait) <= 0) {
            return -1;
        }
        r = read(fd, p, n);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            return -1;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int gm_send(int fd, uint16_t op, uint16_t status, const char *text) {
    struct proto_frame frame;
    struct proto_gm_reply body;
    size_t len;
    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)PROTO_VIEW_GM_REPLY;
    frame.nbytes = (uint32_t)sizeof body;
    body.op = op;
    body.status = status;
    len = text ? strlen(text) : 0;
    if (len > PROTO_GM_TEXT_MAX) {
        len = PROTO_GM_TEXT_MAX;
    }
    if (len > 0) {
        memcpy(body.text, text, len);
    }
    body.text_len = (uint16_t)len;
    if (write_full(fd, &frame, sizeof frame) != 0) {
        return -1;
    }
    return write_full(fd, &body, sizeof body);
}

static void gm_status_line(char *dst, size_t cap, unsigned status, const char *why) {
    const char *tail_sp = (why && why[0]) ? " " : "";
    const char *tail = (why && why[0]) ? why : "";
    if (gm_park_op == (uint16_t)PROTO_GM_SLOTS) {
        snprintf(dst, cap, "slots %s status %u%s%s", gm_park_worker, status, tail_sp, tail);
        return;
    }
    if (gm_park_op == (uint16_t)PROTO_GM_UNLOAD || gm_park_op == (uint16_t)PROTO_GM_DROP) {
        const char *verb = gm_park_op == (uint16_t)PROTO_GM_DROP ? "drop" : "unload";
        if (!gm_park_placed) {
            if (gm_park_row != 0) {
                snprintf(dst, cap, "%s %s %s id %llu status %u%s%s", verb, gm_park_key,
                         gm_park_display, gm_park_row, status, tail_sp, tail);
                return;
            }
            snprintf(dst, cap, "%s %s %s status %u%s%s", verb, gm_park_key, gm_park_display,
                     status, tail_sp, tail);
            return;
        }
        if (gm_park_row != 0) {
            snprintf(dst, cap, "%s %s %s %s slot %d id %llu status %u%s%s", verb, gm_park_key,
                     gm_park_display, gm_park_worker, gm_park_slot, gm_park_row, status, tail_sp,
                     tail);
            return;
        }
        snprintf(dst, cap, "%s %s %s %s slot %d status %u%s%s", verb, gm_park_key, gm_park_display,
                 gm_park_worker, gm_park_slot, status, tail_sp, tail);
        return;
    }
    if (!gm_park_placed) {
        snprintf(dst, cap, "load %s %s status %u%s%s", gm_park_key, gm_park_script, status,
                 tail_sp, tail);
        return;
    }
    if (gm_park_row != 0 && status == 0) {
        snprintf(dst, cap, "load %s %s %s slot %d %s id %llu status 0", gm_park_key,
                 gm_park_script, gm_park_worker, gm_park_slot, gm_park_display, gm_park_row);
        return;
    }
    if (gm_park_row != 0) {
        snprintf(dst, cap, "load %s %s %s slot %d %s id %llu status %u%s%s", gm_park_key,
                 gm_park_script, gm_park_worker, gm_park_slot, gm_park_display, gm_park_row,
                 status, tail_sp, tail);
        return;
    }
    snprintf(dst, cap, "load %s %s %s slot %d %s status %u%s%s", gm_park_key, gm_park_script,
             gm_park_worker, gm_park_slot, gm_park_display, status, tail_sp, tail);
}

static void gm_close_park(void) {
    if (gm_park_fd >= 0) {
        close(gm_park_fd);
        gm_park_fd = -1;
    }
}

static void gm_fail_park(const char *why) {
    char text[256];
    if (gm_park_fd < 0) {
        return;
    }
    gm_status_line(text, sizeof text, 4, why);
    (void)gm_send(gm_park_fd, gm_park_op, 4, text);
    gm_close_park();
    gm_park_id = 0;
    gm_park_placed = 0;
    gm_park_drop = 0;
    gm_park_index = -1;
}

static void gm_finish_park(unsigned status) {
    char text[256];
    if (gm_park_fd < 0) {
        gm_park_id = 0;
        gm_park_placed = 0;
        gm_park_index = -1;
        return;
    }
    gm_status_line(text, sizeof text, status, NULL);
    (void)gm_send(gm_park_fd, gm_park_op, (uint16_t)status, text);
    gm_close_park();
    gm_park_id = 0;
    gm_park_placed = 0;
    gm_park_drop = 0;
    gm_park_index = -1;
}

static void format_slots(const struct worker_spec *w, char *dst, size_t cap) {
    int s;
    size_t used = 0;
    dst[0] = '\0';
    for (s = 0; s < w->nslots; s++) {
        const struct slot_spec *sl = &w->slots[s];
        char line[192];
        int n;
        const char *state;
        if (sl->inflight || sl->kind != 0) {
            state = (sl->inflight || !sl->ready) ? "not-ready" : "ready";
            if (sl->caste_id > 0) {
                n = snprintf(line, sizeof line, "%d %s %s %s id %d %s\n", sl->slot,
                             sl->key_name, sl->display, sl->selector, sl->caste_id, state);
            } else {
                n = snprintf(line, sizeof line, "%d %s %s %s %s\n", sl->slot, sl->key_name,
                             sl->display, sl->selector, state);
            }
        } else {
            n = snprintf(line, sizeof line, "%d empty\n", sl->slot);
        }
        if (n < 0 || (size_t)n >= sizeof line || used + (size_t)n >= cap) {
            break;
        }
        memcpy(dst + used, line, (size_t)n);
        used += (size_t)n;
        dst[used] = '\0';
    }
}

static int find_worker(const char *name) {
    int i;
    for (i = 0; i < nspecs; i++) {
        if (strcmp(specs[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void gm_field(char *dst, size_t cap, const uint8_t *src, uint8_t len) {
    if (cap == 0) {
        return;
    }
    if ((size_t)len >= cap) {
        len = (uint8_t)(cap - 1);
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void gm_reply_close(int fd, uint16_t op, uint16_t status, const char *text) {
    (void)gm_send(fd, op, status, text);
    close(fd);
}

static int workers_at_rate(int rate) {
    int i;
    int n = 0;
    for (i = 0; i < nspecs; i++) {
        if (specs[i].phase1 && specs[i].think_hz == rate) {
            n++;
        }
    }
    return n;
}

static int find_empty_slot(int rate, int *index, int *si) {
    int i;
    int s;
    for (i = 0; i < nspecs; i++) {
        if (!specs[i].phase1 || specs[i].think_hz != rate) {
            continue;
        }
        for (s = 0; s < specs[i].nslots; s++) {
            struct slot_spec *sl = &specs[i].slots[s];
            if (!sl->held && !sl->inflight && sl->kind == 0 && sl->selector[0] == '\0') {
                *index = i;
                *si = s;
                return 0;
            }
        }
    }
    return -1;
}

static int slot_accepts_op(int index, int si) {
    uint32_t state = 0;
    if (plane == NULL || plane_worker_state(plane, index, &state) != 0 ||
        state != PLANE_STATE_READY || specs[index].boot != 6 ||
        specs[index].slots[si].op_id != 0) {
        return 0;
    }
    return 1;
}

static void park_arm(int fd, int index, int si, uint16_t op) {
    struct slot_spec *sl = &specs[index].slots[si];
    memset(gm_park_worker, 0, sizeof gm_park_worker);
    memset(gm_park_key, 0, sizeof gm_park_key);
    memset(gm_park_script, 0, sizeof gm_park_script);
    memset(gm_park_display, 0, sizeof gm_park_display);
    copy_str(gm_park_worker, sizeof gm_park_worker, specs[index].name);
    copy_str(gm_park_key, sizeof gm_park_key, sl->key_name);
    copy_str(gm_park_script, sizeof gm_park_script, sl->selector);
    copy_str(gm_park_display, sizeof gm_park_display, sl->display);
    gm_park_op = op;
    gm_park_slot = sl->slot;
    gm_park_row = (unsigned long long)sl->caste_row;
    gm_park_placed = 1;
    gm_park_index = index;
    gm_park_id = sl->op_id;
    gm_park_deadline = mono_ms() + 35000;
    gm_park_fd = fd;
}

static int memory_ordinal(const char *key, const char *script, unsigned *ordinal) {
    unsigned max = 0;
    int i;
    int s;
    for (i = 0; i < nspecs; i++) {
        for (s = 0; s < specs[i].nslots; s++) {
            struct slot_spec *sl = &specs[i].slots[s];
            if (sl->kind == 0 || strcmp(sl->key_name, key) != 0 ||
                strcmp(sl->selector, script) != 0) {
                continue;
            }
            if (sl->ordinal > max) {
                max = sl->ordinal;
            }
        }
    }
    if (max == UINT32_MAX) {
        return -1;
    }
    *ordinal = max + 1u;
    return 0;
}

static void gm_load(int fd, uint16_t op, const char *key, const char *script, unsigned want,
                    int force_new, int rate) {
    char text[256];
    int index = -1;
    int si = -1;
    int have_db = database[0] != '\0';
    int fresh = 0;
    uint64_t agent_id = 0;
    uint64_t caste_id = 0;
    unsigned ordinal = 0;
    char display[64];
    struct slot_spec *sl;
    if (gm_park_fd >= 0) {
        snprintf(text, sizeof text, "load %s %s status 4 busy", key, script);
        gm_reply_close(fd, op, 4, text);
        return;
    }
    gm_park_drop = 0;
    gm_park_op = op;
    gm_park_placed = 0;
    copy_str(gm_park_key, sizeof gm_park_key, key);
    copy_str(gm_park_script, sizeof gm_park_script, script);
    gm_park_display[0] = '\0';
    gm_park_row = 0;
    display[0] = '\0';
    if (!have_db && (force_new || want >= 1u)) {
        gm_status_line(text, sizeof text, 3, NULL);
        gm_reply_close(fd, op, 3, text);
        return;
    }
    if (have_db) {
        int found;
        int unplaced;
        if (grid_open() != 0) {
            gm_status_line(text, sizeof text, 4, "database");
            gm_reply_close(fd, op, 4, text);
            return;
        }
        found = grid_lookup_id("SELECT id FROM agent WHERE agent_name=?", key, &agent_id);
        if (found < 0) {
            gm_status_line(text, sizeof text, 4, "database");
            gm_reply_close(fd, op, 4, text);
            return;
        }
        if (found > 0) {
            gm_status_line(text, sizeof text, 4, "unknown-key");
            gm_reply_close(fd, op, 4, text);
            return;
        }
        if (agent_id > (uint64_t)INT32_MAX) {
            gm_status_line(text, sizeof text, 4, "database");
            gm_reply_close(fd, op, 4, text);
            return;
        }
        if (force_new) {
            fresh = 1;
        } else if (want >= 1u) {
            int stored_rate = 0;
            int place = grid_caste_place(agent_id, script, want, &caste_id, &stored_rate,
                                         display, sizeof display);
            if (place < 0) {
                gm_status_line(text, sizeof text, 4, "database");
                gm_reply_close(fd, op, 4, text);
                return;
            }
            if (place == 2) {
                gm_status_line(text, sizeof text, 3, NULL);
                gm_reply_close(fd, op, 3, text);
                return;
            }
            if (place == 1) {
                gm_status_line(text, sizeof text, 4, "already-live");
                gm_reply_close(fd, op, 4, text);
                return;
            }
            if (stored_rate != rate) {
                gm_status_line(text, sizeof text, 4, "rate");
                gm_reply_close(fd, op, 4, text);
                return;
            }
            ordinal = want;
        } else {
            unplaced = grid_unplaced(agent_id, script, rate, &caste_id, &ordinal, display,
                                     sizeof display);
            if (unplaced < 0) {
                gm_status_line(text, sizeof text, 4, "database");
                gm_reply_close(fd, op, 4, text);
                return;
            }
            if (unplaced > 1) {
                gm_status_line(text, sizeof text, 4, "ambiguous");
                gm_reply_close(fd, op, 4, text);
                return;
            }
            fresh = (unplaced == 0);
        }
    }
    if (find_empty_slot(rate, &index, &si) != 0) {
        gm_status_line(text, sizeof text, 4, workers_at_rate(rate) == 0 ? "rate" : "grid-full");
        gm_reply_close(fd, op, 4, text);
        return;
    }
    if (!slot_accepts_op(index, si)) {
        gm_status_line(text, sizeof text, 4, "busy");
        gm_reply_close(fd, op, 4, text);
        return;
    }
    sl = &specs[index].slots[si];
    if (have_db) {
        if (fresh) {
            if (grid_fill_caste(specs[index].name, sl->slot, agent_id, script, rate, &caste_id,
                                &ordinal, display, sizeof display) != 0) {
                gm_status_line(text, sizeof text, 4, "database");
                gm_reply_close(fd, op, 4, text);
                return;
            }
        } else if (grid_attach(specs[index].name, sl->slot, caste_id, script) != 0) {
            gm_status_line(text, sizeof text, 4, "database");
            gm_reply_close(fd, op, 4, text);
            return;
        }
        if (display[0] == '\0') {
            gm_status_line(text, sizeof text, 4, "database");
            gm_reply_close(fd, op, 4, text);
            return;
        }
        grid_take(&specs[index], sl, key, script, script, ordinal, agent_id, caste_id,
                  (int)caste_id, fresh, display);
    } else {
        if (memory_ordinal(key, script, &ordinal) != 0) {
            gm_status_line(text, sizeof text, 3, NULL);
            gm_reply_close(fd, op, 3, text);
            return;
        }
        grid_take(&specs[index], sl, key, script, script, ordinal, 0, 0, 0, 0, NULL);
        sl->db_placed = 0;
    }
    if (send_slot_op(index, si, PLANE_OP_LOAD) != 0) {
        copy_str(gm_park_worker, sizeof gm_park_worker, specs[index].name);
        copy_str(gm_park_display, sizeof gm_park_display, sl->display);
        gm_park_row = (unsigned long long)sl->caste_row;
        gm_park_slot = sl->slot;
        gm_park_placed = 1;
        undo_place(index, si);
        gm_status_line(text, sizeof text, 4, "ring-full");
        gm_park_placed = 0;
        gm_reply_close(fd, op, 4, text);
        return;
    }
    park_arm(fd, index, si, op);
}

static int find_loaded(const char *key, const char *display, int *index, int *si) {
    int i;
    int s;
    int count = 0;
    for (i = 0; i < nspecs; i++) {
        for (s = 0; s < specs[i].nslots; s++) {
            struct slot_spec *sl = &specs[i].slots[s];
            if (sl->kind == 0) {
                continue;
            }
            if (strcmp(sl->key_name, key) != 0 || strcmp(sl->display, display) != 0) {
                continue;
            }
            count++;
            *index = i;
            *si = s;
        }
    }
    return count;
}

static void gm_unload(int fd, const char *key, const char *script, unsigned ordinal) {
    char text[256];
    char display[64];
    int index = -1;
    int si = -1;
    int count;
    if (gm_park_fd >= 0) {
        snprintf(text, sizeof text, "unload %s %s-%u status 4 busy", key, script, ordinal);
        gm_reply_close(fd, (uint16_t)PROTO_GM_UNLOAD, 4, text);
        return;
    }
    snprintf(display, sizeof display, "%s-%u", script, ordinal);
    gm_park_drop = 0;
    gm_park_op = (uint16_t)PROTO_GM_UNLOAD;
    gm_park_placed = 0;
    copy_str(gm_park_key, sizeof gm_park_key, key);
    gm_park_script[0] = '\0';
    copy_str(gm_park_display, sizeof gm_park_display, display);
    count = find_loaded(key, display, &index, &si);
    if (count == 0) {
        gm_status_line(text, sizeof text, 3, NULL);
        gm_reply_close(fd, (uint16_t)PROTO_GM_UNLOAD, 3, text);
        return;
    }
    if (count > 1) {
        gm_status_line(text, sizeof text, 4, "ambiguous");
        gm_reply_close(fd, (uint16_t)PROTO_GM_UNLOAD, 4, text);
        return;
    }
    if (!slot_accepts_op(index, si)) {
        gm_status_line(text, sizeof text, 4, "busy");
        gm_reply_close(fd, (uint16_t)PROTO_GM_UNLOAD, 4, text);
        return;
    }
    if (send_slot_op(index, si, PLANE_OP_CLEAR) != 0) {
        copy_str(gm_park_worker, sizeof gm_park_worker, specs[index].name);
        gm_park_slot = specs[index].slots[si].slot;
        gm_park_placed = 1;
        gm_status_line(text, sizeof text, 4, "ring-full");
        gm_park_placed = 0;
        gm_reply_close(fd, (uint16_t)PROTO_GM_UNLOAD, 4, text);
        return;
    }
    park_arm(fd, index, si, (uint16_t)PROTO_GM_UNLOAD);
}

static void gm_drop(int fd, const char *key, const char *script, unsigned ordinal) {
    char text[256];
    char display[64];
    int index = -1;
    int si = -1;
    int count;
    uint64_t agent_id = 0;
    uint64_t caste_id = 0;
    int place;
    if (gm_park_fd >= 0) {
        snprintf(text, sizeof text, "drop %s %s-%u status 4 busy", key, script, ordinal);
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
        return;
    }
    snprintf(display, sizeof display, "%s-%u", script, ordinal);
    gm_park_drop = 0;
    gm_park_op = (uint16_t)PROTO_GM_DROP;
    gm_park_placed = 0;
    gm_park_row = 0;
    copy_str(gm_park_key, sizeof gm_park_key, key);
    gm_park_script[0] = '\0';
    copy_str(gm_park_display, sizeof gm_park_display, display);
    count = find_loaded(key, display, &index, &si);
    if (count > 1) {
        gm_status_line(text, sizeof text, 4, "ambiguous");
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
        return;
    }
    if (count == 1) {
        if (!slot_accepts_op(index, si)) {
            gm_status_line(text, sizeof text, 4, "busy");
            gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
            return;
        }
        if (send_slot_op(index, si, PLANE_OP_CLEAR) != 0) {
            copy_str(gm_park_worker, sizeof gm_park_worker, specs[index].name);
            gm_park_slot = specs[index].slots[si].slot;
            gm_park_row = (unsigned long long)specs[index].slots[si].caste_row;
            gm_park_placed = 1;
            gm_status_line(text, sizeof text, 4, "ring-full");
            gm_park_placed = 0;
            gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
            return;
        }
        gm_park_drop = 1;
        park_arm(fd, index, si, (uint16_t)PROTO_GM_DROP);
        return;
    }
    if (!database[0]) {
        gm_status_line(text, sizeof text, 3, NULL);
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 3, text);
        return;
    }
    if (grid_open() != 0) {
        gm_status_line(text, sizeof text, 4, "database");
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
        return;
    }
    {
        int found = grid_lookup_id("SELECT id FROM agent WHERE agent_name=?", key, &agent_id);
        if (found < 0) {
            gm_status_line(text, sizeof text, 4, "database");
            gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
            return;
        }
        if (found > 0) {
            gm_status_line(text, sizeof text, 4, "unknown-key");
            gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
            return;
        }
    }
    {
        char stored[64];
        int stored_rate = 0;

        place = grid_caste_place(agent_id, script, ordinal, &caste_id, &stored_rate, stored,
                                 sizeof stored);
    }
    if (place < 0) {
        gm_status_line(text, sizeof text, 4, "database");
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
        return;
    }
    if (place == 2) {
        gm_status_line(text, sizeof text, 3, NULL);
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 3, text);
        return;
    }
    if (grid_drop_caste(caste_id) != 0) {
        gm_status_line(text, sizeof text, 4, "database");
        gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 4, text);
        return;
    }
    gm_park_row = (unsigned long long)caste_id;
    gm_status_line(text, sizeof text, 0, NULL);
    gm_reply_close(fd, (uint16_t)PROTO_GM_DROP, 0, text);
}

static void gm_handle(int fd) {
    struct proto_frame frame;
    struct proto_gm_admin body;
    char worker[32];
    char key[32];
    char script[32];
    int index;
    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    memset(worker, 0, sizeof worker);
    memset(key, 0, sizeof key);
    memset(script, 0, sizeof script);
    if (read_full_ms(fd, &frame, sizeof frame, 1000) != 0 ||
        frame.nbytes != sizeof body ||
        read_full_ms(fd, &body, sizeof body, 1000) != 0) {
        close(fd);
        return;
    }
    if (frame.magic != PROTO_VIEW_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
        frame.reserved != 0 || frame.type != (uint16_t)PROTO_VIEW_GM ||
        !proto_gm_admin_ok(&body)) {
        close(fd);
        return;
    }
    gm_field(worker, sizeof worker, body.worker, body.worker_len);
    gm_field(key, sizeof key, body.key, body.key_len);
    gm_field(script, sizeof script, body.script, body.script_len);
    if (body.op == (uint16_t)PROTO_GM_SLOTS) {
        char text[PROTO_GM_TEXT_MAX];
        index = find_worker(worker);
        if (index < 0) {
            snprintf(text, sizeof text, "slots %s status 4 unknown-worker", worker);
            gm_reply_close(fd, body.op, 4, text);
            return;
        }
        format_slots(&specs[index], text, sizeof text);
        gm_reply_close(fd, body.op, 0, text);
        return;
    }
    if (body.op == (uint16_t)PROTO_GM_LOAD) {
        gm_load(fd, body.op, key, script, body.ordinal, 0, body.reserved1);
        return;
    }
    if (body.op == (uint16_t)PROTO_GM_LOAD_NEW) {
        gm_load(fd, body.op, key, script, 0, 1, body.reserved1);
        return;
    }
    if (body.op == (uint16_t)PROTO_GM_DROP) {
        gm_drop(fd, key, script, body.ordinal);
        return;
    }
    gm_unload(fd, key, script, body.ordinal);
}

static int peer_allowed(int fd) {
    struct sockaddr_in peer;
    socklen_t len = sizeof peer;
    int i;
    memset(&peer, 0, sizeof peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &len) != 0 || peer.sin_family != AF_INET) {
        return 0;
    }
    if (peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
        return 1;
    }
    for (i = 0; i < npeers; i++) {
        if (peer.sin_addr.s_addr == control_peer[i].s_addr) {
            return 1;
        }
    }
    return 0;
}

static void gm_accept(void) {
    int fd;
    if (gm_listen_fd < 0) {
        return;
    }
    fd = accept4(gm_listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        return;
    }
    if (!peer_allowed(fd)) {
        struct sockaddr_in peer;
        socklen_t len = sizeof peer;
        char shown[INET_ADDRSTRLEN];
        memset(&peer, 0, sizeof peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &len) == 0 &&
            inet_ntop(AF_INET, &peer.sin_addr, shown, sizeof shown) != NULL) {
            note("control peer refused %s\n", shown);
        } else {
            note("control peer refused\n");
        }
        close(fd);
        return;
    }
    gm_handle(fd);
}

static void gm_check_timeout(void) {
    char text[256];
    if (gm_park_fd < 0) {
        return;
    }
    if (mono_ms() < gm_park_deadline) {
        return;
    }
    gm_status_line(text, sizeof text, 4, "timeout");
    (void)gm_send(gm_park_fd, gm_park_op, 4, text);
    gm_close_park();
}

static int gm_bind(void) {
    struct sockaddr_in addr;
    int fd;
    int on = 1;
    /* Drop a socket left by the UNIX listener. The name is not the control channel. */
    unlink("gm.sock");
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        note("control socket: %s\n", strerror(errno));
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0) {
        note("control socket: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr = control_bind_addr;
    addr.sin_port = htons((uint16_t)control_port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 2) != 0) {
        note("control socket: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    note("control %s:%d\n", control_bind_text, control_port);
    gm_listen_fd = fd;
    return 0;
}

static void gm_unbind(void) {
    gm_close_park();
    if (gm_listen_fd >= 0) {
        close(gm_listen_fd);
        gm_listen_fd = -1;
    }
}

static void drain_replies(void) {
    int i;
    for (i = 0; i < nspecs; i++) {
        struct plane_msg msgs[8];
        uint32_t got = 0;
        uint32_t n;
        if (plane_try_recv(plane, i, msgs, 8, &got) != 0) {
            continue;
        }
        for (n = 0; n < got; n++) {
            int s;
            for (s = 0; s < specs[i].nslots; s++) {
                struct slot_spec *sl = &specs[i].slots[s];
                char outcome[16];
                char failed_name[32];
                if (sl->op_id == 0 || msgs[n].id != sl->op_id) {
                    continue;
                }
                if (sl->op == PLANE_OP_LOAD) {
                    if (msgs[n].status == 0) {
                        sl->ready = 1;
                        sl->held = 1;
                    } else {
                        snprintf(outcome, sizeof outcome, "%d", msgs[n].status);
                        copy_str(failed_name, sizeof failed_name, sl->selector);
                        host_log("worker", "fail", failed_name, outcome);
                        undo_place(i, s);
                    }
                } else if (sl->op == PLANE_OP_CLEAR) {
                    if (msgs[n].status == 0) {
                        /* prove-clear reloads this slot. It does not touch the row. */
                        int reload = (prove_clear == 0 && specs[i].boot == 3 && s == 0);
                        int drop = gm_park_drop && msgs[n].id == gm_park_id;
                        uint64_t drop_id = sl->caste_row;
                        if (reload) {
                            sl->ready = 0;
                            sl->held = 0;
                        } else {
                            unplace_keep(i, s);
                            if (drop && (drop_id == 0 || grid_delete_caste(drop_id) != 0)) {
                                msgs[n].status = 4;
                            }
                        }
                    } else {
                        snprintf(outcome, sizeof outcome, "%d", msgs[n].status);
                        host_log("worker", "fail", sl->selector, outcome);
                    }
                }
                if (msgs[n].id == gm_park_id) {
                    gm_finish_park((unsigned)msgs[n].status);
                }
                sl->op_id = 0;
                sl->op = 0;
                sl->inflight = 0;
                sl->answered = 1;
            }
        }
    }
}

static void spawn_one(int index) {
    long ncpu;
    int ingress;
    int pool_cpu;
    ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) {
        ncpu = 1;
    }
    ingress = (int)((1 + index) % (int)ncpu);
    pool_cpu = (int)((ingress + 1) % (int)ncpu);
    host_log("worker", "spawn", specs[index].name, "ok");
    specs[index].start_sent = 0;
    specs[index].start_id = 0;
    specs[index].boot = 0;
    {
        int s;
        for (s = 0; s < specs[index].nslots; s++) {
            specs[index].slots[s].op_id = 0;
            specs[index].slots[s].op = 0;
            specs[index].slots[s].ready = 0;
            specs[index].slots[s].answered = 0;
            specs[index].slots[s].held = 0;
            specs[index].slots[s].inflight = 0;
        }
    }
    if (plane_spawn(plane, index, specs[index].threads, ingress, pool_cpu,
                    specs[index].connections, specs[index].nslots) != 0) {
        const char *err = plane_last_error();
        host_log("worker", "fail", specs[index].name, (err && err[0]) ? err : "failed");
        specs[index].next_spawn_ms = mono_ms() + specs[index].backoff_ms;
        if (specs[index].backoff_ms < 30000) {
            specs[index].backoff_ms *= 2;
            if (specs[index].backoff_ms > 30000) {
                specs[index].backoff_ms = 30000;
            }
        }
        return;
    }
    /* Image ready is not a login. */
    specs[index].next_spawn_ms = 0;
    host_log("worker", "ready", specs[index].name, "ok");
}

static void reap_workers(void) {
    for (;;) {
        int status = 0;
        pid_t got = waitpid(-1, &status, WNOHANG);
        int i;
        if (got <= 0) {
            return;
        }
        for (i = 0; i < nspecs; i++) {
            pid_t pid = plane_worker_pid(plane, i);
            if (pid != got) {
                continue;
            }
            plane_worker_reaped(plane, i);
            specs[i].start_sent = 0;
            specs[i].boot = 0;
            {
                int s;
                for (s = 0; s < specs[i].nslots; s++) {
                    specs[i].slots[s].op_id = 0;
                    specs[i].slots[s].op = 0;
                    specs[i].slots[s].ready = 0;
                    specs[i].slots[s].held = 0;
                    specs[i].slots[s].inflight = 0;
                    specs[i].slots[s].answered = 0;
                }
            }
            if (gm_park_fd >= 0 && gm_park_index == i) {
                gm_fail_park("busy");
            }
            if (status == 0) {
                host_log("worker", "reap", specs[i].name, "ok");
            } else {
                char outcome[16];
                snprintf(outcome, sizeof outcome, "%d", status);
                host_log("worker", "reap", specs[i].name, outcome);
            }
            if (!specs[i].expect_exit && !shutting_down && !reload_req) {
                specs[i].next_spawn_ms = mono_ms() + specs[i].backoff_ms;
                if (specs[i].backoff_ms < 30000) {
                    specs[i].backoff_ms *= 2;
                    if (specs[i].backoff_ms > 30000) {
                        specs[i].backoff_ms = 30000;
                    }
                }
            }
            specs[i].expect_exit = 0;
            think_grid_clear(i);
        }
    }
}

static void stop_workers(void) {
    int i;
    for (i = 0; i < nspecs; i++) {
        specs[i].expect_exit = 1;
        specs[i].start_sent = 0;
    }
    if (plane) {
        plane_destroy(plane);
        plane = NULL;
    }
}

static int open_plane(void) {
    if (plane_create(&plane, core_path, worker_path) != 0) {
        note("plane: %s\n", plane_last_error());
        return -1;
    }
    plane_set_worker_args(plane, cnf_path, game_name, database);
    return 0;
}

static void reload_conf(void) {
    think_grid_clear_all();
    cache_grid_clear_all();
    stop_workers();
    grid_close();
    database[0] = '\0';
    if (read_host_conf("agenthost.conf") != 0) {
        host_log("host", "reload", game_name, "failed");
        nspecs = 0;
        return;
    }
    if (!database[0] && lookup_database() != 0) {
        note("agent_log: no database, inserts skipped\n");
    }
    if (database[0] && grid_sync() != 0) {
        note("caste: grid was not restored\n");
    }
    if (open_plane() != 0) {
        host_log("host", "reload", game_name, "failed");
        return;
    }
    host_log("host", "reload", game_name, "ok");
    reload_req = 0;
}

static void drain_signals(void) {
    for (;;) {
        struct signalfd_siginfo info;
        ssize_t n = read(signal_fd, &info, sizeof info);
        if (n != (ssize_t)sizeof info) {
            return;
        }
        if (info.ssi_signo == SIGCHLD) {
            reap_workers();
        } else if (info.ssi_signo == SIGHUP) {
            reload_req = 1;
        } else if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) {
            if (shutting_down) {
                kill_fast = 1;
            }
            shutting_down = 1;
        }
    }
}

static int think_gap_ms(int rate) {
    if (rate < (int)PROTO_GM_RATE_MIN) {
        rate = (int)PROTO_GM_RATE_MIN;
    }
    return 10000 / rate;
}

static void control_loop(void) {
    while (!shutting_down) {
        int64_t now;
        int i;
        if (reload_req) {
            reload_conf();
        }
        now = mono_ms();
        {
            struct pollfd pfds[3];
            int np = 0;
            int p;
            pfds[np].fd = signal_fd;
            pfds[np].events = POLLIN;
            np++;
            if (gm_listen_fd >= 0) {
                pfds[np].fd = gm_listen_fd;
                pfds[np].events = POLLIN;
                np++;
            }
            if (gm_park_fd >= 0) {
                pfds[np].fd = gm_park_fd;
                pfds[np].events = POLLIN;
                np++;
            }
            poll(pfds, (nfds_t)np, think_wait_ms(now));
            for (p = 0; p < np; p++) {
                if (pfds[p].fd == gm_listen_fd && (pfds[p].revents & POLLIN)) {
                    gm_accept();
                }
                if (gm_park_fd >= 0 && pfds[p].fd == gm_park_fd &&
                    (pfds[p].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    gm_close_park();
                }
            }
        }
        drain_signals();
        if (shutting_down) {
            break;
        }
        if (!plane) {
            continue;
        }
        reap_workers();
        drain_replies();
        gm_check_timeout();
        now = mono_ms();
        for (i = 0; i < nspecs; i++) {
            uint32_t state = 0;
            pid_t pid = plane_worker_pid(plane, i);
            if (pid > 0 && plane_worker_state(plane, i, &state) == 0 &&
                state == PLANE_STATE_READY) {
                if (specs[i].phase1) {
                    advance_phase1(i);
                }
            }
            if (pid <= 0 && specs[i].next_spawn_ms <= now && !specs[i].expect_exit) {
                spawn_one(i);
            }
        }
        now = mono_ms();
        for (i = 0; i < nspecs; i++) {
            uint32_t state = 0;
            pid_t pid = plane_worker_pid(plane, i);
            int live = pid > 0 && plane_worker_state(plane, i, &state) == 0 &&
                       state == PLANE_STATE_READY && specs[i].phase1 &&
                       specs[i].boot == 6;
            if (!live) {
                think_grid_clear(i);
                cache_grid_clear(i);
                continue;
            }
            think_worker(i, now);
            cache_worker(i, now);
        }
    }
}

int main(int argc, char **argv) {
    struct stat st;

    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) {
        return 1;
    }
    copy_str(game_root, sizeof game_root, "/home/gamed");
    parse_args(argc, argv);
    if (!name_ok(game_name) || !cnf_path[0] || !game_root[0]) {
        usage();
        return 2;
    }
    resolve_bin(core_path, sizeof core_path, opt_core, "AGENT_LISP_CORE",
                "/agent.core", AGENT_LISP_CORE_DEFAULT, 0);
    resolve_bin(worker_path, sizeof worker_path, opt_worker, "AGENT_LISP_WORKER",
                "/agentworker", AGENT_LISP_WORKER_DEFAULT, 1);
    if (access(core_path, R_OK) != 0 || access(worker_path, X_OK) != 0) {
        note("missing core or worker binary\n");
        return 1;
    }
    if (stat(cnf_path, &st) != 0 || !S_ISREG(st.st_mode) || access(cnf_path, R_OK) != 0) {
        note("credential file is not readable\n");
        return 1;
    }
    if (cwd_ok() != 0) {
        return 1;
    }
    if (read_host_conf("agenthost.conf") != 0) {
        return 1;
    }
    if (!database[0] && lookup_database() != 0) {
        note("agent_log: no database, inserts skipped\n");
        log_told = 1;
    }
    arm_signals();
    if (database[0] && grid_sync() != 0) {
        note("caste: grid was not restored\n");
    }
    if (gm_bind() != 0) {
        grid_close();
        return 1;
    }
    if (open_plane() != 0) {
        gm_unbind();
        grid_close();
        return 1;
    }
    logger_start();
    host_log("host", "start", game_name, "ok");
    control_loop();
    gm_unbind();
    stop_workers();
    host_log("host", "stop", game_name, "ok");
    logger_stop();
    grid_close();
    if (signal_fd >= 0) {
        close(signal_fd);
    }
    (void)kill_fast;
    return 0;
}
