/* In-memory belief map. One 800 by 800 world cache.
 * This process never opens a path.
 * docs/architecture/ruleset6.md
 */
#ifndef AGENT_BELIEF_H
#define AGENT_BELIEF_H

#include "ruleset_contract.h"
#include "view/view.h"

#include <stdint.h>

#define BELIEF_LEAF_SIDE 200u
#define BELIEF_LEAVES_WIDE 4u
#define BELIEF_WORLD_SIDE (BELIEF_LEAF_SIDE * BELIEF_LEAVES_WIDE)

struct belief_cache;

struct belief_cache *belief_cache_new(void);
void belief_cache_free(struct belief_cache *map);

int belief_cache_ready(const struct belief_cache *map);
uint32_t belief_cache_width(const struct belief_cache *map);
uint32_t belief_cache_height(const struct belief_cache *map);
uint64_t belief_cache_world_gen(const struct belief_cache *map);
uint64_t belief_cache_watermark(const struct belief_cache *map);

/* Copy one ruleset-6 viewport by world coordinate. Coordinates wrap
 * into 0..799. A first stamp may record world_gen 0. Once a
 * non-zero generation is known, a later 0 does not clear the square
 * and does not write cells or objects. A different non-zero
 * world_gen clears the cache and stamps this window. A cell whose
 * terrain_id is 0 does not overwrite a stored non-zero terrain_id
 * and does not drop objects on that cell. Cells outside the window
 * stay. Names may be NULL.
 * 0 the window was stored, or a later generation 0 was ignored.
 * -1 map is NULL, or cells are missing.
 */
int belief_cache_merge(struct belief_cache *map, int32_t origin_x, int32_t origin_y,
		       uint64_t world_gen, const struct proto_map6_cell *cells,
		       uint32_t ncells, const struct proto_map_object *objs, uint32_t nobjs,
		       const char *const *names);

/* Apply one MAP_DELTA. Coordinates wrap into 0..799. A first stamp
 * may record world_gen 0. Once a non-zero generation is known, a
 * later 0 does not clear the square and does not write cells or
 * objects. A different non-zero world_gen clears the cache and
 * applies these ops. A cell whose terrain_id is 0 does not overwrite
 * a stored non-zero terrain_id and does not drop objects on that
 * cell. A real terrain replace drops objects on that cell that this
 * payload has not replaced. Object ops in a real generation still
 * apply. CARGO_REPLACE replaces that container's pack with the items
 * in this payload. object_id 0 marks an empty pack. CARGO_ADD and
 * CARGO_REMOVE are accepted and leave packs unchanged.
 * 0 applied, or a later generation 0 was ignored. -1 the payload
 * is unusable.
 */
int belief_cache_delta(struct belief_cache *map, const void *payload, uint32_t nbytes);

/* 0 stored. 1 the cache is missing, the id is 0, or count exceeds
 * the pack cap. A count of 0 may pass NULL item pointers. A pack
 * is stored while the slot is still loading.
 */
int belief_cache_set_pack(struct belief_cache *map, uint64_t object_id, uint32_t count,
			  uint32_t cap, const uint64_t *item_id, const uint32_t *item_kind,
			  const int32_t *item_qty);

/* 0 found. 1 none. The nearest object of this designation whose
 * remembered pack has count < cap. A missing pack and cap 0 are
 * skipped. Chebyshev distance on the 800 torus. A tie keeps the
 * lower object id.
 */
int belief_cache_find_open(struct belief_cache *map, uint32_t designation, int32_t from_x,
			   int32_t from_y, uint64_t *object_id, int32_t *x, int32_t *y);

/* The rectangle is the smaller of the map and the terminal. */
void belief_cache_span(const struct belief_cache *map, uint32_t term_cols, uint32_t term_rows,
		       uint32_t *view_w, uint32_t *view_h);

/* view_x and view_y are the world cell at the left column and the
 * bottom row. The player is placed on the center cell when
 * have_player is set. Otherwise the window opens on seen terrain
 * and objects. The origin then wraps into the square.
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
 * The view origin may sit outside 0..799. Each sample wraps.
 * Terrain 0 with no object is a space. chars and dim are view_h
 * by view_w. A player glyph replaces the wrapped world cell.
 */
int belief_cache_paint(const struct belief_cache *map, int32_t view_x, int32_t view_y,
		       uint32_t view_w, uint32_t view_h, int have_live, int32_t live_x,
		       int32_t live_y, int have_player, int32_t player_x, int32_t player_y,
		       char player_glyph, char *chars, uint8_t *dim);

char belief_player_glyph(uint64_t object_id);

/* Coast, plains, and forest. */
int belief_walkable(uint32_t terrain);
int32_t belief_wrap(int32_t v, uint16_t side, uint16_t wide);
int belief_leaf_index(int32_t x, int32_t y, uint16_t side, uint16_t wide, uint32_t *index);

/* 0 found. 1 none. Designation 0 matches any object.
 * required 0 keeps every match. A non-zero required keeps objects
 * that have every one of those bits. Chebyshev distance on the
 * 800 torus. A tie keeps the lower object id.
 */
int belief_cache_nearest(struct belief_cache *map, uint32_t designation, int32_t from_x,
			 int32_t from_y, uint32_t required, uint64_t *object_id, int32_t *x,
			 int32_t *y);

/* 0 found. 1 none. The stored cell is wrapped into 0..799. */
int belief_cache_locate(struct belief_cache *map, uint64_t object_id, int32_t *x, int32_t *y);

/* 0 always. A missing cache or a missing id drops nothing. */
int belief_cache_forget(struct belief_cache *map, uint64_t object_id);

/* One connection. Phase starts unknown. open moves it to loading.
 * saw_other moves unknown to clear. The first own viewport moves
 * loading to ready. An empty roster admits a loading slot so think
 * may start. That admit does not stamp a window and leaves the
 * phase loading. fail and reset clear it and wake a waiter.
 * wait returns 0 when the phase is clear or ready, or when an
 * empty roster has been admitted. -1 on failure or when 30 seconds
 * pass.
 */
int agent_belief_open(int slot);
void agent_belief_reset(int slot);
void agent_belief_fail(int slot);
void agent_belief_saw_other(int slot);
/* 2 this call admitted a loading slot. 0 already admitted, already
 * ready, or the slot is not loading. Does not stamp a window.
 */
int agent_belief_admit(int slot);
int agent_belief_active(int slot);
/* 1 parse a delta. 0 discard a flag-clear frame. -1 the phase
 * has not opened a cache and has not been marked clear.
 */
int agent_belief_take_map(int slot);
/* 0 applied. -1 the bytes are bad or the cache is missing, and a
 * bad payload frees the cache.
 */
int agent_belief_delta(int slot, const void *payload, uint32_t nbytes);
int agent_belief_ready(int slot);
/* 0 stored. 2 this call moved the slot from loading to ready.
 * 1 nothing to store. -1 the window could not be stored.
 */
int agent_belief_merge_observed(int slot, const struct agent_observed *view);
int agent_belief_wait(int slot);
/* 0 found in the cache. 1 none. */
int agent_belief_locate(int slot, uint64_t object_id, int32_t *x, int32_t *y);

#endif
