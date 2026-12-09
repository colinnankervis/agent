/* Two C processes. The rings stay administrative.
 * The master posix_spawns and reaps agenthost.
 *
 *   agenthost                       one per game name
 *     rings, memfds, the only publisher
 *     posix_spawn / reap
 *   agentworker                     one SBCL image
 *     lisp-main ingress, capped pool
 *     map and decisions stay in this process
 *
 * Do not:
 * - Call initialize_lisp, an alien callable, or agent_lisp_* from a
 *   wire, socket, logger, or timer thread. A pthread this runtime did
 *   not create cannot run Lisp, and waiting there waits out a GC pause.
 * - Spawn an SBCL thread per order, request, or tick. The pool is capped.
 *   Logical work is a task on the pool.
 * - Grow one image toward the machine's core count because SBCL has no
 *   GIL. One image is one heap and one stop-the-world GC. Scale with
 *   processes.
 * - compile, load, or eval on the tick path. That work is serialized
 *   and belongs on the control plane (agent-lisp:compile-off-tick).
 * - Share a mutable Lisp graph across workers on the hot path. Cross the
 *   process boundary only with the POD slots in these rings.
 * - Put the map, a decision, or the log on a ring. try_send returns when
 *   the ring is full. The control thread keeps going.
 * - Fork after initialize_lisp. The host is a C process. Each SBCL image
 *   is its own process. The host does not link the runtime.
 * - Call into Lisp by name from C. The worker's ingress loop is the
 *   only C code that enters the image, and it only feeds the pool.
 *   Decisions run on pool threads. Those threads call C.
 * - Install a Lisp function pointer in the host. A pointer is only
 *   valid in the image that created it. plane_wire_install stays a
 *   same-process function pointer. The host does not use it.
 * - Cons inside a per-tick arena and store that object in the mailbox.
 *   Arena memory is rewound after the task. Replies are unboxed integers
 *   in preallocated cells.
 */
#ifndef LISP_PLANE_H
#define LISP_PLANE_H

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One image must not grow a huge pool. Scale out with processes. */
#define PLANE_WORKERS_MAX 16
#define PLANE_POOL_MAX 8
#define PLANE_RING_CAP 1024

/* The shared ring head in lisp_plane.c keeps max_occupancy at
   offset 40 and last_threshold at offset 44. Tail stays at 64,
   head at 128, and slots at 192. The producer updates
   max_occupancy. The host logger updates last_threshold. */

#define PLANE_OP_THINK 1 /* a = slot, b = routing id. name, key, and flags are 0. */
/* Opcode 2 was PLANE_OP_START. It is not reused. */
#define PLANE_OP_LOAD 3  /* a = slot, b = caste.id or 0, name = script, key = key file.
                            flags bits 0..7 are login type 2.
                            bits 8..31 are 0. */
#define PLANE_OP_CLEAR 4 /* a = slot. b, name, key, caste, and flags are 0. */
/* Opcode 5 stays unused. Do not rebuild agent.core to add it. */
#define PLANE_OP_CACHE 6 /* a = slot. b, name, key, caste, and flags are 0.
                            The C pump flushes that slot's map cache.
                            Lisp does not see this opcode. There is no reply. */

#define PLANE_STATE_INIT 0u
#define PLANE_STATE_READY 1u
#define PLANE_STATE_STOP 2u
#define PLANE_STATE_DEAD 3u

/* 160-byte slot so the script, the key, and the caste display name
   each sit on their own line. name and key are NUL-terminated and at
   most 31 bytes. caste is NUL-terminated and at most 63 bytes. They
   are not paths and they are not script bodies. LOAD fills name, key,
   and caste. THINK, CLEAR, and CACHE leave all three empty and leave
   flags 0. */
struct plane_msg {
    uint64_t id;
    int32_t op;
    int32_t a;
    int32_t b;
    int32_t status;
    int32_t result;
    uint32_t flags;
    char name[32];
    char key[32];
    char caste[64];
};

struct plane_sample {
    uint64_t gc_pause_ns_last;
    uint64_t gc_pause_ns_max;
    uint64_t gc_count;
    uint64_t bytes_since_ready;
    uint64_t tasks_completed;
    uint64_t inbound_drops;
    uint64_t published;
    uint64_t mailbox_full;
    int pin_cpu;
    int pin_result;
    int arenas;
    int alive;
    int state;
};

struct plane;

/* Allocates the plane, resolves the core and the worker binary, and
   spawns nothing. core_path or worker_path may be NULL to search. */
int plane_create(struct plane **out, const char *core_path, const char *worker_path);

/* Paths the worker argv carries. Not secrets. NULL leaves that argument off. */
void plane_set_worker_args(struct plane *plane, const char *cnf, const char *game,
                           const char *database);

/* One memfd and one posix_spawn. Blocks until READY or 30 seconds.
   index is the slot. A dead slot may be reused. */
/* connections and slots are 0 on the legacy path, which omits those flags.
   A positive connections value is passed as --connections. A positive
   slots value is passed as --slots. */
int plane_spawn(struct plane *plane, int index, int pool_size, int cpu, int pool_cpu,
                int connections, int slots);

pid_t plane_worker_pid(const struct plane *plane, int index);

/* The control thread already reaped this pid. Do not waitpid it again. */
void plane_worker_reaped(struct plane *plane, int index);

int plane_worker_state(const struct plane *plane, int index, uint32_t *state);

/* Stop and free. Idempotent on a NULL plane. */
void plane_destroy(struct plane *plane);

/* Never blocks. A short ring drops the tail of the batch, counts those
   drops, and returns -1 with *accepted < n. The caller must continue.
   -2: bad index or dead worker, nothing written.
   -3: a second thread published to this ring (SPSC). Nothing written.
   One thread owns a given worker's inbound ring for the life of the
   process. */
int plane_try_send(struct plane *plane, int worker,
                   const struct plane_msg *msgs, uint32_t n,
                   uint32_t *accepted);

/* Never blocks. *got is 0 when the outbound ring is empty.
   -2: bad index or dead worker. -3: second consumer. */
int plane_try_recv(struct plane *plane, int worker,
                   struct plane_msg *msgs, uint32_t n,
                   uint32_t *got);

int plane_stats(struct plane *plane, int worker, struct plane_sample *out);
int plane_worker_count(const struct plane *plane);

/* One worker ring. inbound selects host to worker. capacity is 0
   when the plane is missing, the worker is reaped, or the ring is
   not mapped. The read does not publish. The host logger is the
   only writer of last_threshold. */
void plane_admin_read(struct plane *plane, int worker, int inbound,
                      uint32_t *current, uint32_t *max_occ, uint32_t *last,
                      uint32_t *capacity);
void plane_admin_set_threshold(struct plane *plane, int worker, int inbound,
                               uint32_t threshold);

/* Reaps workers. Idempotent. Startup/shutdown only. */
int plane_stop(struct plane *plane);

const char *plane_last_error(void);

/* Pin the calling thread. Returns the cpu used, or -1 if the OS refused.
   cpu values wrap onto the online set so a small machine still runs.
   Failure to pin is reported and is not fatal: the process still serves. */
int agent_pin_self(int cpu);

/* Local specialization. The call runs in this process and does not
   enter Lisp. The host does not use this on the slice. */
typedef int (*plane_wire_fn)(int a, int b, void *userdata);
void plane_wire_install(plane_wire_fn fn, void *userdata);
int plane_wire_call(int a, int b, int *result);

/* In-process SPSC check. Does not need SBCL. */
int plane_ring_self_test(void);

#ifdef __cplusplus
}
#endif

#endif
