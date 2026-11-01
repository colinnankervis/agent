/* Worker-process side of the rings. The supervisor stays on lisp_plane.h.
   Layout of the shared region stays in lisp_plane.c. */
#ifndef LISP_PLANE_INTERNAL_H
#define LISP_PLANE_INTERNAL_H

#include "lisp_plane.h"

#include <stdint.h>

struct plane_region;
struct plane_ring;
struct plane_control;

/* Child receives the shared mapping on this fd via posix_spawn dup2. */
#define PLANE_FD 3

struct plane_region *plane_region_create(uint32_t worker_index, uint32_t pool_size);
struct plane_region *plane_region_from_fd(int fd);
void plane_region_close(struct plane_region *region);
struct plane_control *plane_region_control(struct plane_region *region);
struct plane_ring *plane_region_inbound(struct plane_region *region);
struct plane_ring *plane_region_outbound(struct plane_region *region);

int plane_ring_write(struct plane_ring *ring, const struct plane_msg *msgs,
                  uint32_t n, uint32_t *wrote);
int plane_ring_peek(struct plane_ring *ring, struct plane_msg *dst, uint32_t maxn,
                 uint32_t *got);
void plane_ring_commit(struct plane_ring *ring, uint32_t n);
uint32_t plane_ring_space(struct plane_ring *ring);

uint32_t plane_control_state(struct plane_control *control);
void plane_control_store_state(struct plane_control *control, uint32_t state);
int plane_control_cas_state(struct plane_control *control, uint32_t expected, uint32_t next);
void plane_control_set_pin(struct plane_control *control, int cpu, int result);
void plane_control_set_sample(struct plane_control *control, uint64_t last_ns, uint64_t max_ns,
                           uint64_t gc_count, uint64_t bytes, uint64_t tasks,
                           uint64_t mailbox_full, int arenas);

#endif
