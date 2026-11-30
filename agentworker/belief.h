/* In-memory belief map. This process never opens a path.
 * docs/architecture/ruleset6.md
 */
#ifndef AGENT_BELIEF_H
#define AGENT_BELIEF_H

#include "ruleset_contract.h"
#include "view/view.h"

#include <stdint.h>

struct belief_cache;

struct belief_cache *belief_cache_new(void);
void belief_cache_free(struct belief_cache *map);

int belief_cache_ready(const struct belief_cache *map);
uint32_t belief_cache_width(const struct belief_cache *map);
uint32_t belief_cache_height(const struct belief_cache *map);
uint64_t belief_cache_world_gen(const struct belief_cache *map);
uint64_t belief_cache_watermark(const struct belief_cache *map);
uint32_t belief_cache_chunks(const struct belief_cache *map);

/* One MAP_IMAGE payload, without the frame header. 1 the image is
 * complete. 0 this chunk is stored and PROTO_VIEW_MORE is set.
 * -1 the bytes are not a chunk of this image.
 */
int belief_cache_image(struct belief_cache *map, const void *payload, uint32_t nbytes);

/* One MAP_DELTA payload. 0 applied. -1 there is no base, the
 * world_gen does not match, or the bytes are short.
 */
int belief_cache_delta(struct belief_cache *map, const void *payload, uint32_t nbytes);

/* Copy one ruleset-6 viewport by world coordinate. Names may be
 * NULL. 0 the window was stored. -1 world_gen does not match or
 * the image is not ready.
 */
int belief_cache_merge(struct belief_cache *map, int32_t origin_x, int32_t origin_y,
		       uint64_t world_gen, const struct proto_map6_cell *cells,
		       uint32_t ncells, const struct proto_map_object *objs, uint32_t nobjs,
		       const char *const *names);

/* The rectangle is the smaller of the map and the terminal. */
void belief_cache_span(const struct belief_cache *map, uint32_t term_cols, uint32_t term_rows,
		       uint32_t *view_w, uint32_t *view_h);

/* view_x and view_y are the world cell at the left column and the
 * bottom row. The player is brought on screen when have_player is set.
 */
void belief_cache_home(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
		       int have_player, int32_t player_x, int32_t player_y, int32_t *view_x,
		       int32_t *view_y);
void belief_cache_clamp(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			int32_t *view_x, int32_t *view_y);
int belief_cache_nudge(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
		       int dx, int dy, int32_t *view_x, int32_t *view_y);

/* Row 0 is the top of the screen, which is the highest world y.
 * dim is 0 inside the live 9x9 and 1 for every other drawn cell.
 * Terrain 0 with no object is a space. chars and dim are view_h
 * by view_w. A player glyph replaces that world cell.
 */
int belief_cache_paint(const struct belief_cache *map, int32_t view_x, int32_t view_y,
		       uint32_t view_w, uint32_t view_h, int have_live, int32_t live_x,
		       int32_t live_y, int have_player, int32_t player_x, int32_t player_y,
		       char player_glyph, char *chars, uint8_t *dim);

char belief_player_glyph(uint64_t object_id);

/* 0 found. 1 none. Designation 0 matches any object.
 * required 0 keeps every match. A non-zero required keeps objects
 * that have every one of those bits. Chebyshev distance. A tie
 * keeps the lower object id.
 */
int belief_cache_nearest(struct belief_cache *map, uint32_t designation, int32_t from_x,
			 int32_t from_y, uint32_t required, uint64_t *object_id, int32_t *x,
			 int32_t *y);

/* 0 always. A missing cache or a missing id drops nothing. */
int belief_cache_forget(struct belief_cache *map, uint64_t object_id);

/* One connection. Phase starts unknown. open moves it to loading.
 * saw_other moves unknown to clear. The first complete image moves
 * loading to ready. fail and reset wake a waiter.
 * wait returns 0 when the phase is clear or ready. -1 on failure
 * or when 30 seconds pass.
 */
int agent_belief_open(int slot);
void agent_belief_reset(int slot);
void agent_belief_fail(int slot);
void agent_belief_saw_other(int slot);
int agent_belief_active(int slot);
/* 1 parse the frame. 0 discard a flag-clear frame. -1 the phase
 * has no image and has not been marked clear.
 */
int agent_belief_take_map(int slot);
/* 1 the image is complete and this is the first time it became ready.
 * 0 stored, or a later refresh finished. -1 the bytes are bad.
 */
int agent_belief_image(int slot, const void *payload, uint32_t nbytes, int *first_ready);
/* 0 applied. 2 world_gen does not match and the cache is unchanged.
 * -1 the bytes are bad or the image is not ready, and the cache is freed.
 */
int agent_belief_delta(int slot, const void *payload, uint32_t nbytes);
int agent_belief_ready(int slot);
/* 0 stored. 1 nothing to store. -1 world_gen does not match. */
int agent_belief_merge_observed(int slot, const struct agent_observed *view);
/* 0 this call armed one refresh. 1 a refresh is already waiting. */
int agent_belief_note_refresh(int slot);
void agent_belief_clear_refresh(int slot);
int agent_belief_request(int slot, struct proto_view_map_request *req);
int agent_belief_wait(int slot);

#endif
