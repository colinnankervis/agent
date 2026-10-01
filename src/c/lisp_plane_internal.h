/* Worker-process side of the rings. The supervisor stays on lisp_plane.h.
   Layout of the shared region stays in lisp_plane.c. */
#ifndef LISP_PLANE_INTERNAL_H
#define LISP_PLANE_INTERNAL_H

#include "lisp_plane.h"

#include <stdint.h>

struct mp_region;
struct mp_ring;
struct mp_control;

/* Child receives the shared mapping on this fd via posix_spawn dup2. */
#define MP_PLANE_FD 3

struct mp_region *mp_region_create(uint32_t worker_index, uint32_t pool_size);
struct mp_region *mp_region_from_fd(int fd);
void mp_region_close(struct mp_region *region);
struct mp_control *mp_region_control(struct mp_region *region);
struct mp_ring *mp_region_inbound(struct mp_region *region);
struct mp_ring *mp_region_outbound(struct mp_region *region);

int mp_ring_write(struct mp_ring *ring, const struct mp_msg *msgs,
                  uint32_t n, uint32_t *wrote);
int mp_ring_peek(struct mp_ring *ring, struct mp_msg *dst, uint32_t maxn,
                 uint32_t *got);
void mp_ring_commit(struct mp_ring *ring, uint32_t n);
uint32_t mp_ring_space(struct mp_ring *ring);

uint32_t mp_control_state(struct mp_control *control);
void mp_control_store_state(struct mp_control *control, uint32_t state);
int mp_control_cas_state(struct mp_control *control, uint32_t expected, uint32_t next);
void mp_control_set_pin(struct mp_control *control, int cpu, int result);
void mp_control_set_sample(struct mp_control *control, uint64_t last_ns, uint64_t max_ns,
                           uint64_t gc_count, uint64_t bytes, uint64_t tasks,
                           uint64_t mailbox_full, int arenas);

#endif
