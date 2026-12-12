/* In-memory belief map. One slot per scaffold leaf.
 * Files are agents/<agent>/castes/<caste>/map_cache/<store>/leaf/<n>.str.
 * Packs stay in this process.
 * docs/architecture/ruleset6.md
 */
#ifndef AGENT_BELIEF_H
#define AGENT_BELIEF_H

#include "ruleset_contract.h"
#include "view/view.h"

#include <stddef.h>
#include <stdint.h>

#define BELIEF_LEAF_SIDE 200u
#define BELIEF_LEAVES_WIDE 4u
#define BELIEF_WORLD_SIDE (BELIEF_LEAF_SIDE * BELIEF_LEAVES_WIDE)

struct belief_cache;

struct belief_cache *belief_cache_new(void);
void belief_cache_free(struct belief_cache *map);
void belief_cache_retain(struct belief_cache *map);

/* NULL or an empty root is the worker directory. The names are one
 * path component each. 0 stored. -1 a name is empty, ".", "..",
 * contains '/', or does not fit. Does not open a file.
 */
int belief_cache_prepare(struct belief_cache *map, const char *root, const char *agent,
			 const char *caste);

/* Apply one grid and load the leaf directory.
 * map NULL checks the fields only and opens nothing.
 * 0 the grid is stored, or the fields are usable when map is NULL.
 * -1 the fields are bad, the cache was not prepared, or this cache
 *    already has a grid. An existing grid is left in place.
 * -2 a leaf file is unusable. bad_path receives that path.
 * -3 the slot table could not be allocated.
 * A missing leaf directory is an empty grid. ready does not require a leaf.
 */
int belief_cache_open_grid(struct belief_cache *map, uint16_t leaves_wide, uint16_t side,
			   uint16_t leaf_count, uint16_t reserved, uint64_t world_gen,
			   const uint8_t *name, uint8_t name_len, char *bad_path, size_t bad_cap);

/* Write dirty leaves, then unlink same-generation blanks.
 * Copies under the cache mutex and writes after releasing it.
 * 0 written. 1 nothing to write. -1 a write or unlink failed.
 * A failed write leaves the previous file. No grid writes nothing.
 * The caller keeps map alive for the whole call.
 */
int belief_cache_store(struct belief_cache *map);

int belief_cache_ready(const struct belief_cache *map);
uint32_t belief_cache_width(const struct belief_cache *map);
uint32_t belief_cache_height(const struct belief_cache *map);
uint64_t belief_cache_world_gen(const struct belief_cache *map);
uint64_t belief_cache_watermark(const struct belief_cache *map);

/* Before a grid, side 200 and width 4. After a grid, the frame's
 * side and leaves_wide. map may be NULL.
 */
void belief_cache_axes(const struct belief_cache *map, uint16_t *side, uint16_t *wide);

/* Copy one ruleset-6 viewport by world coordinate. Coordinates wrap
 * into the grid. Before a grid this returns 1 and writes nothing.
 * The grid's generation is already known. Once that generation is
 * non-zero, world_gen 0 returns without clearing or writing. A
 * different non-zero generation frees every leaf, wipes packs, keeps
 * the shape, and stamps this window. A leaf is allocated only when
 * the piece has non-zero terrain or an object. Terrain 0 is not
 * stored and does not drop objects. An object stays until a stamp
 * views its cell with non-zero terrain and omits it.
 * A leaf that is left with only terrain 0 and no objects is dropped.
 * Names may be NULL. Object name bytes stay empty when names is NULL.
 * 0 the window was applied, including a terrain-0 window that
 * allocated nothing. 1 there is no grid yet, or this window is a
 * generation-0 ignore. -1 map is NULL, cells are missing, or a leaf
 * could not be allocated.
 */
int belief_cache_merge(struct belief_cache *map, int32_t origin_x, int32_t origin_y,
		       uint64_t world_gen, const struct proto_map6_cell *cells,
		       uint32_t ncells, const struct proto_map_object *objs, uint32_t nobjs,
		       const char *const *names);

/* Apply one MAP_DELTA. Before a grid this returns 0 and writes nothing.
 * A generation-0 ignore returns 0 and writes nothing. A different
 * non-zero generation frees every leaf, wipes packs, and applies these
 * ops. Terrain rules match belief_cache_merge. A non-zero terrain
 * replace drops objects on that cell that this payload has not
 * replaced. Terrain 0 does not.
 * CARGO_REPLACE replaces that container's pack. object_id 0 marks an
 * empty pack. CARGO_ADD and CARGO_REMOVE are accepted and leave packs
 * unchanged. A cargo op does not create a leaf.
 * 0 applied, ignored, or there is no grid yet. -1 the payload is unusable.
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
 * skipped. Chebyshev distance on the grid. Before a grid, none.
 * A tie keeps the lower object id.
 */
int belief_cache_find_open(struct belief_cache *map, uint32_t designation, int32_t from_x,
			   int32_t from_y, uint64_t *object_id, int32_t *x, int32_t *y);

/* The rectangle is the smaller of the map and the terminal.
 * Before a grid the span is zero.
 */
void belief_cache_span(const struct belief_cache *map, uint32_t term_cols, uint32_t term_rows,
		       uint32_t *view_w, uint32_t *view_h);

/* view_x and view_y are the world cell at the left column and the
 * bottom row. The player is placed on the center cell when
 * have_player is set. Otherwise the window opens on seen terrain
 * and objects. The origin then wraps into the grid.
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
 * Each sample wraps into the grid. A missing leaf is a space.
 * Terrain 0 with no object is a space. chars and dim are view_h
 * by view_w. A player glyph replaces the wrapped world cell.
 * -1 when the cache has no grid.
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
 * that have every one of those bits. Chebyshev distance on the grid.
 * Before a grid, none. A tie keeps the lower object id.
 */
int belief_cache_nearest(struct belief_cache *map, uint32_t designation, int32_t from_x,
			 int32_t from_y, uint32_t required, uint64_t *object_id, int32_t *x,
			 int32_t *y);

/* 0 found. 1 none. The stored cell is wrapped into the grid. */
int belief_cache_locate(struct belief_cache *map, uint64_t object_id, int32_t *x, int32_t *y);

/* 0 writes a stored non-zero terrain. 1 the cache is missing, the
 * cell was never stored, or the stored terrain is 0.
 */
int belief_cache_terrain(struct belief_cache *map, int32_t x, int32_t y, uint32_t *terrain);

/* 0 writes the first cardinal of a forward search from the body.
 * 1 none. Stops after 4096 visited cells, or at a neighbor of the
 * goal. A search that stops short returns the first cardinal of the
 * closest cell it reached, when that cell is no farther than the
 * start. A missing leaf and terrain 0 are open. Known water and
 * mountain are closed. A non-carried object closes its cell. The
 * body cell, goal_id, and self_id stay open. skip is a banned first
 * cardinal, or 0. Paths that start with that cardinal are not
 * chosen. No step when the cache is missing, not ready, or the
 * step buffers were not allocated with the grid.
 */
int belief_cache_first_step(struct belief_cache *map, int32_t from_x, int32_t from_y, int32_t to_x,
			    int32_t to_y, uint64_t goal_id, uint64_t self_id, uint16_t skip,
			    uint16_t *cardinal);

/* 0 always. A missing cache or a missing id drops nothing.
 * The leaf that lost the id is marked. A leaf that becomes blank
 * takes the unlink bit.
 */
int belief_cache_forget(struct belief_cache *map, uint64_t object_id);

/* One connection. Phase starts unknown. open moves it to loading
 * and does not open a file. saw_other moves unknown to clear. The
 * first applied viewport moves loading to ready. A generation-0
 * ignore leaves the caste loading. An empty roster admits a loading
 * slot so think may start. That admit does not stamp a window and
 * leaves the phase loading. fail and reset write dirty leaves, then
 * clear the phase and wake a waiter. A kill writes nothing.
 * wait returns 0 when the phase is clear or ready, or when an
 * empty roster has been admitted. -1 on failure or when 30 seconds
 * pass.
 * open returns 1 when the shell is allocated. 0 when the slot is
 * already loading or ready. -1 when allocation fails. -2 when the
 * names are unusable: stderr already says belief map load failed,
 * and one agent_error_log row is queued. The caller does not log
 * belief-map failed.
 * open_grid returns 0 when the grid is stored. A null cache checks
 * the fields and opens no directory. -1 a bad frame.
 * A second grid is -1 and the first grid stays. -2 a leaf file is
 * unusable: stderr and one map-cache row are already queued.
 * -3 the slots could not be allocated.
 */
int agent_belief_open(int slot);
int agent_belief_open_grid(int slot, uint16_t leaves_wide, uint16_t side, uint16_t leaf_count,
			   uint16_t reserved, uint64_t world_gen, const uint8_t *name,
			   uint8_t name_len);
void agent_belief_reset(int slot);
void agent_belief_fail(int slot);
/* Empty root is the worker directory. Tests pass a temporary directory. */
void agent_belief_cache_root(const char *root);
/* 0 written. 1 nothing to write, or the slot has no cache.
 * -1 the write failed. The login stays up.
 */
int agent_belief_flush(int slot);
void agent_belief_saw_other(int slot);
/* 2 this call admitted a loading slot. 0 already admitted, already
 * ready, or the slot is not loading. Does not stamp a window.
 */
int agent_belief_admit(int slot);
int agent_belief_active(int slot);
/* 1 parse a delta. 0 discard a clear-phase frame. -1 the phase
 * has not opened a cache and has not been marked clear.
 */
int agent_belief_take_map(int slot);
/* 0 applied, ignored, or there is no grid yet. -1 the bytes are bad,
 * and a bad payload frees the cache.
 */
int agent_belief_delta(int slot, const void *payload, uint32_t nbytes);
int agent_belief_ready(int slot);
/* 0 stored, or a generation-0 ignore while the slot is already ready.
 * 2 this call moved the slot from loading to ready.
 * 1 nothing to store. -1 the window could not be stored.
 */
int agent_belief_merge_observed(int slot, const struct agent_observed *view);
int agent_belief_wait(int slot);
/* 0 found in the cache. 1 none. */
int agent_belief_locate(int slot, uint64_t object_id, int32_t *x, int32_t *y);
/* 0 writes a stored non-zero terrain. 1 none. Slot lock, then the cache lock. */
int agent_belief_terrain(int slot, int32_t x, int32_t y, uint32_t *terrain);
/* 0 writes one cardinal. 1 none. Slot lock, then the cache lock.
 * skip is a banned first cardinal, or 0.
 */
int agent_belief_first_step(int slot, int32_t from_x, int32_t from_y, int32_t to_x, int32_t to_y,
			    uint64_t goal_id, uint64_t self_id, uint16_t skip, uint16_t *cardinal);
/* The accepted grid, or the compiled 200 by 4 before a grid. */
void agent_belief_axes(uint16_t *side, uint16_t *wide);

#endif
