/* Two planes. The wire never enters Lisp.
 *
 *   C++ process                         SBCL process i
 *   +------------------------------+    +----------------------------------+
 *   | pinned wire threads          |    | one heap, one stop-the-world GC  |
 *   |   NIC, parse, book, timers   |    | lisp-main: ingress only          |
 *   |   try_send / try_recv        |    | pool of N sb-threads (capped)    |
 *   |   plane_wire_call: local fn ptr |===>| bounded mailbox, preallocated    |
 *   |   full ring: drop, continue  |memfd| optional per-tick arena rewind  |
 *   +------------------------------+    | compile/load: control plane only |
 *        one SPSC ring pair per process +----------------------------------+
 *        scale by adding processes, not by threads inside one image
 *
 * Do not:
 * - Call initialize_lisp, an alien callable, or agent_lisp_* from a
 *   wire, NIC, book, or timer thread. A pthread this runtime did not
 *   create cannot run Lisp, and waiting there waits out a GC pause.
 * - Spawn an SBCL thread per order, request, or tick. The pool is capped.
 *   One thread per feed, book, or strategy is a real pattern. One thread
 *   per request is not. Logical work is a task on the pool.
 * - Grow one image toward the machine's core count because SBCL has no
 *   GIL. One image is one heap and one stop-the-world GC. More threads
 *   on a large heap make pauses worse. Read gc_pause_ns_max and
 *   bytes_since_ready before raising PLANE_POOL_MAX. Scale with processes.
 * - compile, load, or eval on the tick path. That work is serialized and
 *   belongs on the control plane (agent-lisp:compile-off-tick).
 * - Share a mutable Lisp graph across workers on the hot path. Cross the
 *   process boundary only with the POD slots in these rings.
 * - Put the exchange or the wire behind a chatty RPC, stdio, or a
 *   blocking submit() to one Lisp image. try_send returns when the ring
 *   is full. The wire keeps going.
 * - Embed this runtime on every C++ worker, or fork after initialize_lisp.
 *   The supervisor is a C++ process. Each SBCL image is its own process.
 * - Call into Lisp by name from C. The worker's ingress loop is the
 *   only C code that enters the image, and it only feeds the pool.
 *   Decisions run on pool threads. Those threads call C.
 * - Install a Lisp function pointer in the wire process. A pointer is
 *   only valid in the image that created it. The wire calls a function
 *   installed with plane_wire_install. Moving code across the boundary is a
 *   shared object loaded off the tick path, then installed here.
 * - Cons inside a per-tick arena and store that object in the mailbox.
 *   Arena memory is rewound after the task. Replies are unboxed integers
 *   in preallocated cells.
 */
#ifndef LISP_PLANE_H
#define LISP_PLANE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One image must not grow a huge pool. Scale out with processes. */
#define PLANE_WORKERS_MAX 16
#define PLANE_POOL_MAX 8
#define PLANE_RING_CAP 1024

#define PLANE_ADD 1
#define PLANE_MUL 2

#define PLANE_STATE_INIT 0u
#define PLANE_STATE_READY 1u
#define PLANE_STATE_STOP 2u
#define PLANE_STATE_DEAD 3u

/* 64-byte slot so adjacent messages do not share a cache line. */
struct plane_msg {
    uint64_t id;
    int32_t op;
    int32_t a;
    int32_t b;
    int32_t status;
    int32_t result;
    uint32_t flags;
    uint8_t _pad1[32];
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

/* Startup only. Forks nothing that has initialized Lisp, because this
   process never calls initialize_lisp. Blocks until each worker is
   READY or the boot timeout hits. Not a wire-path call. */
int plane_start(struct plane **out, int nworkers, int pool_size,
                   const char *core_path);

/* Never blocks. A short ring drops the tail of the batch, counts those
   drops, and returns -1 with *accepted < n. The wire must continue.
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

/* Reaps workers. Idempotent. Startup/shutdown only. */
int plane_stop(struct plane *plane);

const char *plane_last_error(void);

/* Pin the calling thread. Returns the cpu used, or -1 if the OS refused.
   cpu values wrap onto the online set so a small machine still runs.
   Failure to pin is reported and is not fatal: the process still serves. */
int agent_pin_self(int cpu);

/* Local specialization. The call runs in this process and does not
   enter Lisp. Install on the control plane, before the wire thread
   starts issuing calls. */
typedef int (*plane_wire_fn)(int a, int b, void *userdata);
void plane_wire_install(plane_wire_fn fn, void *userdata);
int plane_wire_call(int a, int b, int *result);

/* In-process SPSC check used by the host before it spawns anyone. */
int plane_ring_self_test(void);

#ifdef __cplusplus
}
#endif

#endif
