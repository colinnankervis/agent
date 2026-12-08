#include "belief.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(BELIEF_WORLD_SIDE == 800u, "belief world side");

#define BELIEF_PACK_KEEP 64u

/* Container packs stay in this process. They are not written to a file. */
struct belief_pack {
	uint64_t object_id;
	uint32_t count;
	uint32_t cap;
	uint64_t item_id[PROTO_MAP6_CARGO_CAP];
	uint32_t item_kind[PROTO_MAP6_CARGO_CAP];
	int32_t item_qty[PROTO_MAP6_CARGO_CAP];
};

struct belief_cache {
	pthread_mutex_t mu;
	uint32_t width;
	uint32_t height;
	uint64_t world_gen;
	uint64_t watermark;
	int ready;
	int known_gen;
	struct proto_map6_cell *cells;
	struct proto_map_object objects[PROTO_MAP6_OBJECT_CAP];
	uint16_t name_len[PROTO_MAP6_OBJECT_CAP];
	char name[PROTO_MAP6_OBJECT_CAP][PROTO_VIEW_NAME_MAX + 1];
	uint32_t object_count;
	struct belief_pack packs[BELIEF_PACK_KEEP];
	uint32_t pack_n;
};

static struct proto_map6_cell *cell_at(struct belief_cache *map, uint32_t x, uint32_t y)
{
	return &map->cells[(size_t)y * map->width + x];
}

static int on_map(const struct belief_cache *map, int32_t x, int32_t y)
{
	return x >= 0 && y >= 0 && (uint32_t)x < map->width && (uint32_t)y < map->height;
}

static int32_t wrap_axis(int32_t v, int32_t world)
{
	if (world <= 0)
		return v;
	v %= world;
	if (v < 0)
		v += world;
	return v;
}

/* dx and dy are the wrapped distance east and north of the origin.
 * A window that crosses 799 and 0 still matches.
 */
static int in_window(int32_t x, int32_t y, int32_t origin_x, int32_t origin_y)
{
	int32_t dx = wrap_axis(x - origin_x, (int32_t)BELIEF_WORLD_SIDE);
	int32_t dy = wrap_axis(y - origin_y, (int32_t)BELIEF_WORLD_SIDE);

	return dx >= 0 && dx < (int32_t)PROTO_VIEW6_SIDE && dy >= 0 &&
	       dy < (int32_t)PROTO_VIEW6_SIDE;
}

static void wipe_objects(struct belief_cache *map)
{
	memset(map->objects, 0, sizeof map->objects);
	memset(map->name_len, 0, sizeof map->name_len);
	memset(map->name, 0, sizeof map->name);
	map->object_count = 0;
}

static void wipe_packs(struct belief_cache *map)
{
	memset(map->packs, 0, sizeof map->packs);
	map->pack_n = 0;
}

static void clear_cells(struct belief_cache *map, uint64_t world_gen)
{
	memset(map->cells, 0, (size_t)map->width * (size_t)map->height * sizeof *map->cells);
	wipe_objects(map);
	wipe_packs(map);
	map->watermark = 0;
	map->world_gen = world_gen;
	map->known_gen = 1;
}

/* Caller holds map->mu. 1 means write nothing. A first stamp may
 * record world_gen 0. A later 0 does not clear a known non-zero
 * generation. A different non-zero generation clears first.
 */
static int skip_gen(struct belief_cache *map, uint64_t world_gen)
{
	if (!map->known_gen) {
		map->world_gen = world_gen;
		map->known_gen = 1;
		return 0;
	}
	if (world_gen == 0 && map->world_gen != 0)
		return 1;
	if (world_gen != map->world_gen)
		clear_cells(map, world_gen);
	return 0;
}

/* 1 when terrain 0 must not replace a stored non-zero terrain. */
static int skip_terrain(const struct belief_cache *map, int32_t x, int32_t y,
			uint32_t terrain_id)
{
	if (terrain_id != 0 || !on_map(map, x, y))
		return 0;
	return map->cells[(size_t)y * map->width + (size_t)x].terrain_id != 0;
}

/* The incoming cell was terrain 0 and the stored terrain was kept.
 * Call after the cell writes. A real terrain in the same window
 * is not kept.
 */
static int terrain_kept(const struct belief_cache *map, const struct proto_map6_cell *cells,
			uint32_t ncells, int32_t x, int32_t y)
{
	uint32_t i;
	int empty = 0;

	if (cells == NULL || !on_map(map, x, y))
		return 0;
	if (map->cells[(size_t)y * map->width + (size_t)x].terrain_id == 0)
		return 0;
	for (i = 0; i < ncells; i++) {
		int32_t cx = wrap_axis(cells[i].x, (int32_t)BELIEF_WORLD_SIDE);
		int32_t cy = wrap_axis(cells[i].y, (int32_t)BELIEF_WORLD_SIDE);

		if (cx != x || cy != y)
			continue;
		if (cells[i].terrain_id != 0)
			return 0;
		empty = 1;
	}
	return empty;
}

struct belief_cache *belief_cache_new(void)
{
	struct belief_cache *map;

	map = calloc(1, sizeof *map);
	if (map == NULL)
		return NULL;
	map->cells = calloc((size_t)BELIEF_WORLD_SIDE * (size_t)BELIEF_WORLD_SIDE, sizeof *map->cells);
	if (map->cells == NULL) {
		free(map);
		return NULL;
	}
	if (pthread_mutex_init(&map->mu, NULL) != 0) {
		free(map->cells);
		free(map);
		return NULL;
	}
	map->width = BELIEF_WORLD_SIDE;
	map->height = BELIEF_WORLD_SIDE;
	map->ready = 1;
	return map;
}

void belief_cache_free(struct belief_cache *map)
{
	if (map == NULL)
		return;
	pthread_mutex_destroy(&map->mu);
	free(map->cells);
	free(map);
}

int belief_cache_ready(const struct belief_cache *map)
{
	int ready;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	ready = map->ready;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return ready;
}

uint32_t belief_cache_width(const struct belief_cache *map)
{
	uint32_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->width;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

uint32_t belief_cache_height(const struct belief_cache *map)
{
	uint32_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->height;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

uint64_t belief_cache_world_gen(const struct belief_cache *map)
{
	uint64_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->world_gen;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

uint64_t belief_cache_watermark(const struct belief_cache *map)
{
	uint64_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->watermark;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

static int upsert_object(struct belief_cache *map, const struct proto_map_object *obj,
			 const char *text, uint16_t text_n)
{
	uint32_t i;
	uint32_t slot;

	if (text_n > PROTO_VIEW_NAME_MAX)
		text_n = 0;
	for (i = 0; i < map->object_count; i++) {
		if (map->objects[i].object_id != obj->object_id)
			continue;
		map->objects[i] = *obj;
		map->name_len[i] = text_n;
		memset(map->name[i], 0, sizeof map->name[i]);
		if (text_n != 0 && text != NULL)
			memcpy(map->name[i], text, text_n);
		return 0;
	}
	if (map->object_count >= PROTO_MAP6_OBJECT_CAP)
		return 0;
	slot = map->object_count++;
	map->objects[slot] = *obj;
	map->name_len[slot] = text_n;
	memset(map->name[slot], 0, sizeof map->name[slot]);
	if (text_n != 0 && text != NULL)
		memcpy(map->name[slot], text, text_n);
	return 0;
}

int belief_cache_merge(struct belief_cache *map, int32_t origin_x, int32_t origin_y,
		       uint64_t world_gen, const struct proto_map6_cell *cells, uint32_t ncells,
		       const struct proto_map_object *objs, uint32_t nobjs,
		       const char *const *names)
{
	uint32_t i;

	if (map == NULL || (ncells != 0 && cells == NULL))
		return -1;
	pthread_mutex_lock(&map->mu);
	if (skip_gen(map, world_gen)) {
		pthread_mutex_unlock(&map->mu);
		return 0;
	}
	for (i = 0; i < ncells; i++) {
		struct proto_map6_cell cell = cells[i];

		cell.x = wrap_axis(cell.x, (int32_t)BELIEF_WORLD_SIDE);
		cell.y = wrap_axis(cell.y, (int32_t)BELIEF_WORLD_SIDE);
		if (!on_map(map, cell.x, cell.y))
			continue;
		if (skip_terrain(map, cell.x, cell.y, cell.terrain_id))
			continue;
		*cell_at(map, (uint32_t)cell.x, (uint32_t)cell.y) = cell;
		if (cell.watermark > map->watermark)
			map->watermark = cell.watermark;
	}
	i = 0;
	while (i < map->object_count) {
		uint32_t o;
		int seen = 0;

		if (!in_window(map->objects[i].x, map->objects[i].y, origin_x, origin_y)) {
			i++;
			continue;
		}
		if (terrain_kept(map, cells, ncells, map->objects[i].x, map->objects[i].y)) {
			i++;
			continue;
		}
		for (o = 0; o < nobjs; o++) {
			if (objs != NULL && objs[o].object_id == map->objects[i].object_id) {
				seen = 1;
				break;
			}
		}
		if (seen) {
			i++;
			continue;
		}
		map->object_count--;
		map->objects[i] = map->objects[map->object_count];
		map->name_len[i] = map->name_len[map->object_count];
		memcpy(map->name[i], map->name[map->object_count], sizeof map->name[i]);
	}
	for (i = 0; i < nobjs; i++) {
		struct proto_map_object obj;
		uint16_t name_n = 0;

		if (objs == NULL)
			break;
		obj = objs[i];
		obj.x = wrap_axis(obj.x, (int32_t)BELIEF_WORLD_SIDE);
		obj.y = wrap_axis(obj.y, (int32_t)BELIEF_WORLD_SIDE);
		if (!in_window(obj.x, obj.y, origin_x, origin_y) || !on_map(map, obj.x, obj.y))
			continue;
		if (names != NULL && names[i] != NULL)
			name_n = (uint16_t)strlen(names[i]);
		upsert_object(map, &obj, names != NULL ? names[i] : NULL, name_n);
	}
	pthread_mutex_unlock(&map->mu);
	return 0;
}

static int take_bytes(const uint8_t **p, const uint8_t *end, void *dst, size_t n)
{
	if ((size_t)(end - *p) < n)
		return -1;
	memcpy(dst, *p, n);
	*p += n;
	return 0;
}

/* kept holds object ids this payload has already replaced. */
static void drop_at(struct belief_cache *map, int32_t x, int32_t y, const uint64_t *kept,
		    uint32_t nkept)
{
	uint32_t i = 0;

	while (i < map->object_count) {
		uint32_t k;
		int keep = 0;

		if (map->objects[i].x != x || map->objects[i].y != y) {
			i++;
			continue;
		}
		for (k = 0; k < nkept; k++) {
			if (kept[k] == map->objects[i].object_id) {
				keep = 1;
				break;
			}
		}
		if (keep) {
			i++;
			continue;
		}
		map->object_count--;
		map->objects[i] = map->objects[map->object_count];
		map->name_len[i] = map->name_len[map->object_count];
		memcpy(map->name[i], map->name[map->object_count], sizeof map->name[i]);
	}
}

/* Caller holds map->mu. id 0 and count above the cap are skipped. */
static int set_pack_locked(struct belief_cache *map, uint64_t object_id, uint32_t count,
			   uint32_t cap, const uint64_t *item_id, const uint32_t *item_kind,
			   const int32_t *item_qty)
{
	struct belief_pack *slot = NULL;
	uint32_t i;

	if (object_id == 0 || count > PROTO_MAP6_CARGO_CAP)
		return 1;
	if (count > 0 && (item_id == NULL || item_kind == NULL || item_qty == NULL))
		return 1;
	for (i = 0; i < map->pack_n; i++) {
		if (map->packs[i].object_id == object_id) {
			slot = &map->packs[i];
			break;
		}
	}
	if (slot == NULL) {
		if (map->pack_n >= BELIEF_PACK_KEEP) {
			memmove(&map->packs[0], &map->packs[1],
				(BELIEF_PACK_KEEP - 1u) * sizeof map->packs[0]);
			map->pack_n = BELIEF_PACK_KEEP - 1u;
		}
		slot = &map->packs[map->pack_n++];
	}
	memset(slot, 0, sizeof *slot);
	slot->object_id = object_id;
	slot->count = count;
	slot->cap = cap;
	for (i = 0; i < count; i++) {
		slot->item_id[i] = item_id[i];
		slot->item_kind[i] = item_kind[i];
		slot->item_qty[i] = item_qty[i];
	}
	return 0;
}

static struct belief_pack *pack_of(struct belief_cache *map, uint64_t object_id)
{
	uint32_t i;

	for (i = 0; i < map->pack_n; i++) {
		if (map->packs[i].object_id == object_id)
			return &map->packs[i];
	}
	return NULL;
}

/* The first CARGO_REPLACE for an account replaces the pack. Later
 * rows with object_id 0 are the empty marker and add nothing.
 */
static void cargo_replace_locked(struct belief_cache *map, uint64_t *seen, uint32_t *nseen,
				 uint64_t account, uint64_t object, uint32_t kind, int32_t qty)
{
	struct belief_pack *slot;
	uint32_t i;
	int first = 1;

	if (account == 0)
		return;
	for (i = 0; i < *nseen; i++) {
		if (seen[i] == account) {
			first = 0;
			break;
		}
	}
	if (first) {
		if (*nseen >= BELIEF_PACK_KEEP)
			return;
		seen[(*nseen)++] = account;
		set_pack_locked(map, account, 0, PROTO_MAP6_CARGO_CAP, NULL, NULL, NULL);
	}
	if (object == 0)
		return;
	slot = pack_of(map, account);
	if (slot == NULL || slot->count >= PROTO_MAP6_CARGO_CAP)
		return;
	slot->item_id[slot->count] = object;
	slot->item_kind[slot->count] = kind;
	slot->item_qty[slot->count] = qty;
	slot->count++;
	if (slot->cap == 0)
		slot->cap = PROTO_MAP6_CARGO_CAP;
}

/* Body is 28 bytes plus a name and pad to 4. name_len 0 is 28. */
static int cargo_body(const uint8_t *body, uint32_t n, uint64_t *account, uint64_t *object,
		      uint32_t *kind, int32_t *qty)
{
	uint16_t name_len;
	uint16_t reserved;
	uint32_t pad;

	if (n < 28u)
		return -1;
	memcpy(account, body, sizeof *account);
	memcpy(object, body + 8, sizeof *object);
	memcpy(kind, body + 16, sizeof *kind);
	memcpy(qty, body + 20, sizeof *qty);
	memcpy(&name_len, body + 24, sizeof name_len);
	memcpy(&reserved, body + 26, sizeof reserved);
	if (reserved != 0 || name_len > PROTO_VIEW_NAME_MAX)
		return -1;
	pad = (4u - ((uint32_t)name_len % 4u)) % 4u;
	if (n != 28u + (uint32_t)name_len + pad)
		return -1;
	return 0;
}

int belief_cache_delta(struct belief_cache *map, const void *payload, uint32_t nbytes)
{
	const uint8_t *p;
	const uint8_t *end;
	struct proto_view_map_delta hdr;
	struct proto_view6_window win;
	uint64_t replaced[PROTO_MAP6_OBJECT_CAP];
	uint32_t nreplaced = 0;
	uint64_t cleared[BELIEF_PACK_KEEP];
	uint32_t ncleared = 0;
	uint32_t i;
	int rc = 0;

	if (map == NULL || payload == NULL)
		return -1;
	pthread_mutex_lock(&map->mu);
	if (!map->ready) {
		rc = -1;
		goto out;
	}
	p = payload;
	end = p + nbytes;
	if (take_bytes(&p, end, &hdr, sizeof hdr) != 0 || hdr.reserved != 0 ||
	    hdr.ruleset_id != 6u || hdr.flags != 0) {
		rc = -1;
		goto out;
	}
	if (take_bytes(&p, end, &win, sizeof win) != 0 || win.reserved0 != 0 ||
	    win.reserved1 != 0 || win.world_gen != hdr.world_gen) {
		rc = -1;
		goto out;
	}
	if (skip_gen(map, hdr.world_gen))
		goto out;
	for (i = 0; i < hdr.op_count; i++) {
		struct proto_delta_op op;
		const uint8_t *body;

		if (take_bytes(&p, end, &op, sizeof op) != 0 || op.reserved != 0 ||
		    (size_t)(end - p) < op.nbytes) {
			rc = -1;
			goto out;
		}
		body = p;
		p += op.nbytes;
		if (op.code == (uint16_t)PROTO_DELTA_CELL_REPLACE) {
			struct proto_map6_cell cell;

			if (op.nbytes != sizeof cell) {
				rc = -1;
				goto out;
			}
			memcpy(&cell, body, sizeof cell);
			cell.x = wrap_axis(cell.x, (int32_t)map->width);
			cell.y = wrap_axis(cell.y, (int32_t)map->height);
			if (!on_map(map, cell.x, cell.y)) {
				rc = -1;
				goto out;
			}
			if (skip_terrain(map, cell.x, cell.y, cell.terrain_id))
				continue;
			*cell_at(map, (uint32_t)cell.x, (uint32_t)cell.y) = cell;
			if (cell.watermark > map->watermark)
				map->watermark = cell.watermark;
			drop_at(map, cell.x, cell.y, replaced, nreplaced);
		} else if (op.code == (uint16_t)PROTO_DELTA_OBJECT_REPLACE) {
			struct proto_map_object obj;
			uint16_t name_n = 0;
			uint16_t reserved = 0;
			const uint8_t *text;
			uint32_t pad;
			uint32_t need;

			if (op.nbytes < sizeof obj + 4u) {
				rc = -1;
				goto out;
			}
			memcpy(&obj, body, sizeof obj);
			memcpy(&name_n, body + sizeof obj, sizeof name_n);
			memcpy(&reserved, body + sizeof obj + sizeof name_n, sizeof reserved);
			if (reserved != 0 || name_n > PROTO_VIEW_NAME_MAX) {
				rc = -1;
				goto out;
			}
			pad = (4u - ((uint32_t)name_n % 4u)) % 4u;
			need = (uint32_t)sizeof obj + 4u + name_n + pad;
			if (op.nbytes != need) {
				rc = -1;
				goto out;
			}
			text = body + sizeof obj + 4u;
			obj.x = wrap_axis(obj.x, (int32_t)map->width);
			obj.y = wrap_axis(obj.y, (int32_t)map->height);
			if (!on_map(map, obj.x, obj.y)) {
				rc = -1;
				goto out;
			}
			upsert_object(map, &obj, (const char *)text, name_n);
			if (nreplaced < PROTO_MAP6_OBJECT_CAP)
				replaced[nreplaced++] = obj.object_id;
		} else if (op.code == (uint16_t)PROTO_DELTA_CARGO_REPLACE ||
			   op.code == (uint16_t)PROTO_DELTA_CARGO_ADD) {
			uint64_t account_id;
			uint64_t object_id;
			uint32_t kind;
			int32_t qty;

			if (cargo_body(body, op.nbytes, &account_id, &object_id, &kind, &qty) != 0) {
				rc = -1;
				goto out;
			}
			if (op.code == (uint16_t)PROTO_DELTA_CARGO_REPLACE)
				cargo_replace_locked(map, cleared, &ncleared, account_id, object_id,
						     kind, qty);
		} else if (op.code == (uint16_t)PROTO_DELTA_CARGO_REMOVE) {
			if (op.nbytes != 16u) {
				rc = -1;
				goto out;
			}
		} else {
			rc = -1;
			goto out;
		}
	}
	if (p != end)
		rc = -1;
out:
	pthread_mutex_unlock(&map->mu);
	return rc;
}

/* Fold the origin into the square. A window may cross the edge. */
static void clamp_locked(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			 int32_t *view_x, int32_t *view_y)
{
	if (!map->ready || view_w == 0 || view_h == 0 || view_w > map->width ||
	    view_h > map->height) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	*view_x = wrap_axis(*view_x, (int32_t)map->width);
	*view_y = wrap_axis(*view_y, (int32_t)map->height);
}

void belief_cache_span(const struct belief_cache *map, uint32_t term_cols, uint32_t term_rows,
		       uint32_t *view_w, uint32_t *view_h)
{
	uint32_t w = 0;
	uint32_t h = 0;

	if (map != NULL) {
		pthread_mutex_lock((pthread_mutex_t *)&map->mu);
		if (map->ready && term_cols > 0 && term_rows > 0) {
			w = map->width < term_cols ? map->width : term_cols;
			h = map->height < term_rows ? map->height : term_rows;
		}
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	}
	if (view_w != NULL)
		*view_w = w;
	if (view_h != NULL)
		*view_h = h;
}

void belief_cache_clamp(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			int32_t *view_x, int32_t *view_y)
{
	if (view_x == NULL || view_y == NULL)
		return;
	if (map == NULL) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	clamp_locked(map, view_w, view_h, view_x, view_y);
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
}

static void include_seen(int *any, int32_t *min_x, int32_t *min_y, int32_t *max_x,
			 int32_t *max_y, int32_t x, int32_t y)
{
	if (!*any) {
		*min_x = x;
		*max_x = x;
		*min_y = y;
		*max_y = y;
		*any = 1;
		return;
	}
	if (x < *min_x)
		*min_x = x;
	if (y < *min_y)
		*min_y = y;
	if (x > *max_x)
		*max_x = x;
	if (y > *max_y)
		*max_y = y;
}

/* Center the view on terrain and objects. An empty map stays put. */
static void seen_origin(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			int32_t *view_x, int32_t *view_y)
{
	int any = 0;
	int32_t min_x = 0;
	int32_t min_y = 0;
	int32_t max_x = 0;
	int32_t max_y = 0;
	int32_t span_x;
	int32_t span_y;
	uint32_t y;
	uint32_t x;
	uint32_t i;

	if (view_w == 0 || view_h == 0)
		return;
	for (y = 0; y < map->height; y++) {
		for (x = 0; x < map->width; x++) {
			const struct proto_map6_cell *cell = &map->cells[(size_t)y * map->width + x];

			if (cell->terrain_id == 0)
				continue;
			include_seen(&any, &min_x, &min_y, &max_x, &max_y, (int32_t)x,
				     (int32_t)y);
		}
	}
	for (i = 0; i < map->object_count; i++) {
		int32_t ox = map->objects[i].x;
		int32_t oy = map->objects[i].y;

		if (!on_map(map, ox, oy))
			continue;
		include_seen(&any, &min_x, &min_y, &max_x, &max_y, ox, oy);
	}
	if (!any)
		return;
	span_x = max_x - min_x + 1;
	span_y = max_y - min_y + 1;
	if (span_x >= (int32_t)view_w)
		*view_x = min_x + (span_x - (int32_t)view_w) / 2;
	else
		*view_x = min_x - ((int32_t)view_w - span_x) / 2;
	if (span_y >= (int32_t)view_h)
		*view_y = min_y + (span_y - (int32_t)view_h) / 2;
	else
		*view_y = min_y - ((int32_t)view_h - span_y) / 2;
}

void belief_cache_home(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
		       int have_player, int32_t player_x, int32_t player_y, int32_t *view_x,
		       int32_t *view_y)
{
	int32_t x = 0;
	int32_t y = 0;

	if (view_x == NULL || view_y == NULL)
		return;
	if (map == NULL) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (have_player && view_w > 0 && view_h > 0) {
		uint32_t col = view_w / 2u;
		uint32_t row = view_h / 2u;

		x = player_x - (int32_t)col;
		y = player_y - (int32_t)((view_h - 1u) - row);
	} else {
		seen_origin(map, view_w, view_h, &x, &y);
	}
	clamp_locked(map, view_w, view_h, &x, &y);
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	*view_x = x;
	*view_y = y;
}

int belief_cache_nudge(const struct belief_cache *map, uint32_t view_w, uint32_t view_h, int dx,
		       int dy, int32_t *view_x, int32_t *view_y)
{
	int32_t x;
	int32_t y;
	int moved;

	if (map == NULL || view_x == NULL || view_y == NULL)
		return 0;
	x = *view_x + dx;
	y = *view_y + dy;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	clamp_locked(map, view_w, view_h, &x, &y);
	moved = x != *view_x || y != *view_y;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	*view_x = x;
	*view_y = y;
	return moved;
}

/* Kind 30. Accounts 1 through 9 draw that digit. Any other body draws P. */
char belief_player_glyph(uint64_t object_id)
{
	uint64_t account;

	if (object_id < PROTO_PLAYER_OBJECT_BASE)
		return 'P';
	account = object_id - PROTO_PLAYER_OBJECT_BASE;
	if (account >= 1u && account <= 9u)
		return (char)('0' + (int)account);
	return 'P';
}

static char terrain_glyph(uint32_t terrain)
{
	if (terrain == 0)
		return ' ';
	if (terrain == PROTO_TERRAIN_WATER)
		return '~';
	if (terrain == PROTO_TERRAIN_COAST)
		return '.';
	if (terrain == PROTO_TERRAIN_PLAINS)
		return ',';
	if (terrain == PROTO_TERRAIN_FOREST)
		return ';';
	if (terrain == PROTO_TERRAIN_MOUNTAIN)
		return '^';
	return '?';
}

/* 0 is a login player and covers the cell. 1 is a living letter.
 * 2 is a corpse letter. Then a bag, a hall, meat, and anything else.
 */
static int glyph_class(uint32_t kind)
{
	if (kind == 30u)
		return 0;
	if (kind == 40u || kind == 50u || kind == 60u || kind == 70u || kind == 80u ||
	    kind == 90u)
		return 1;
	if (kind == 31u || kind == 41u || kind == 51u || kind == 61u || kind == 71u ||
	    kind == 81u || kind == 91u)
		return 2;
	if (kind == 22u)
		return 3;
	if (kind == 20u)
		return 4;
	if (kind == 11u)
		return 5;
	return 6;
}

static char kind_glyph(uint32_t kind, uint64_t object_id)
{
	if (kind == 30u)
		return belief_player_glyph(object_id);
	if (kind == 31u)
		return 'p';
	if (kind == 40u)
		return 'H';
	if (kind == 41u)
		return 'h';
	if (kind == 50u)
		return 'D';
	if (kind == 51u)
		return 'd';
	if (kind == 60u)
		return 'R';
	if (kind == 61u)
		return 'r';
	if (kind == 70u)
		return 'S';
	if (kind == 71u)
		return 's';
	if (kind == 80u)
		return 'L';
	if (kind == 81u)
		return 'l';
	if (kind == 90u)
		return 'B';
	if (kind == 91u)
		return 'b';
	if (kind == 22u)
		return '@';
	if (kind == 20u)
		return '#';
	if (kind == 11u)
		return '{';
	return '?';
}

/* Kind 30 covers the cell. Otherwise the lowest living letter
 * wins, then the lowest corpse letter, then a bag, a hall, and
 * meat. A named glyph beats ?. 0 means no object.
 */
static char object_glyph(const struct belief_cache *map, int32_t x, int32_t y)
{
	int have = 0;
	int best_class = 7;
	uint32_t best_kind = 0;
	char best = 0;
	uint32_t i;

	for (i = 0; i < map->object_count; i++) {
		const struct proto_map_object *obj = &map->objects[i];
		int class;

		if (obj->x != x || obj->y != y)
			continue;
		class = glyph_class(obj->designation_id);
		if (have && class > best_class)
			continue;
		if (have && class == best_class &&
		    ((class != 1 && class != 2) || obj->designation_id >= best_kind))
			continue;
		have = 1;
		best_class = class;
		best_kind = obj->designation_id;
		best = kind_glyph(obj->designation_id, obj->object_id);
	}
	if (!have)
		return 0;
	return best;
}

int belief_cache_paint(const struct belief_cache *map, int32_t view_x, int32_t view_y,
		       uint32_t view_w, uint32_t view_h, int have_live, int32_t live_x,
		       int32_t live_y, int have_player, int32_t player_x, int32_t player_y,
		       char player_glyph, char *chars, uint8_t *dim)
{
	uint32_t row;
	uint32_t col;

	if (map == NULL || chars == NULL || dim == NULL || view_w == 0 || view_h == 0)
		return -1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return -1;
	}
	for (row = 0; row < view_h; row++) {
		int32_t y = view_y + (int32_t)view_h - 1 - (int32_t)row;

		for (col = 0; col < view_w; col++) {
			int32_t x = view_x + (int32_t)col;
			int32_t sx = wrap_axis(x, (int32_t)map->width);
			int32_t sy = wrap_axis(y, (int32_t)map->height);
			size_t at = (size_t)row * view_w + col;
			char glyph = ' ';
			int live = 0;

			if (on_map(map, sx, sy)) {
				char obj = object_glyph(map, sx, sy);

				if (obj != 0)
					glyph = obj;
				else
					glyph = terrain_glyph(cell_at((struct belief_cache *)map,
								      (uint32_t)sx, (uint32_t)sy)
								      ->terrain_id);
			}
			if (have_player && player_glyph != 0 &&
			    wrap_axis(x, (int32_t)map->width) ==
				    wrap_axis(player_x, (int32_t)map->width) &&
			    wrap_axis(y, (int32_t)map->height) ==
				    wrap_axis(player_y, (int32_t)map->height))
				glyph = player_glyph;
			if (have_live && in_window(x, y, live_x, live_y))
				live = 1;
			chars[at] = glyph;
			dim[at] = (uint8_t)(live ? 0 : 1);
		}
	}
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return 0;
}

int belief_walkable(uint32_t terrain)
{
	return terrain == PROTO_TERRAIN_COAST || terrain == PROTO_TERRAIN_PLAINS ||
	       terrain == PROTO_TERRAIN_FOREST;
}

int32_t belief_wrap(int32_t v, uint16_t side, uint16_t wide)
{
	int32_t world;

	if (side == 0 || wide == 0)
		return v;
	world = (int32_t)side * (int32_t)wide;
	return wrap_axis(v, world);
}

int belief_leaf_index(int32_t x, int32_t y, uint16_t side, uint16_t wide, uint32_t *index)
{
	int32_t world;
	int32_t sx;
	int32_t sy;
	int32_t gx;
	int32_t gy;

	if (index == NULL || side == 0 || wide == 0)
		return -1;
	world = (int32_t)side * (int32_t)wide;
	sx = wrap_axis(x, world);
	sy = wrap_axis(y, world);
	gx = sx / (int32_t)side;
	gy = sy / (int32_t)side;
	*index = (uint32_t)gy * wide + (uint32_t)gx;
	return 0;
}

static int32_t axis_gap(int32_t a, int32_t b)
{
	int32_t world = (int32_t)BELIEF_WORLD_SIDE;
	int32_t d;

	a = wrap_axis(a, world);
	b = wrap_axis(b, world);
	d = a - b;
	if (d < 0)
		d = -d;
	if (world - d < d)
		d = world - d;
	return d;
}

int belief_cache_nearest(struct belief_cache *map, uint32_t designation, int32_t from_x,
			 int32_t from_y, uint32_t required, uint64_t *object_id, int32_t *x,
			 int32_t *y)
{
	uint32_t i;
	int have = 0;
	uint64_t best_id = 0;
	int32_t best_x = 0;
	int32_t best_y = 0;
	int32_t best_d = 0;

	if (map == NULL || object_id == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return 1;
	}
	for (i = 0; i < map->object_count; i++) {
		const struct proto_map_object *obj = &map->objects[i];
		int32_t dx;
		int32_t dy;
		int32_t dist;

		if (designation != 0 && obj->designation_id != designation)
			continue;
		if (required != 0 && (obj->flags & required) != required)
			continue;
		dx = axis_gap(obj->x, from_x);
		dy = axis_gap(obj->y, from_y);
		dist = dx > dy ? dx : dy;
		if (!have || dist < best_d || (dist == best_d && obj->object_id < best_id)) {
			have = 1;
			best_d = dist;
			best_id = obj->object_id;
			best_x = obj->x;
			best_y = obj->y;
		}
	}
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	if (!have)
		return 1;
	*object_id = best_id;
	*x = best_x;
	*y = best_y;
	return 0;
}

int belief_cache_locate(struct belief_cache *map, uint64_t object_id, int32_t *x, int32_t *y)
{
	uint32_t i;

	if (map == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return 1;
	}
	for (i = 0; i < map->object_count; i++) {
		if (map->objects[i].object_id != object_id)
			continue;
		*x = wrap_axis(map->objects[i].x, (int32_t)map->width);
		*y = wrap_axis(map->objects[i].y, (int32_t)map->height);
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return 0;
	}
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return 1;
}

int belief_cache_forget(struct belief_cache *map, uint64_t object_id)
{
	uint32_t i;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	i = 0;
	while (i < map->object_count) {
		if (map->objects[i].object_id != object_id) {
			i++;
			continue;
		}
		map->object_count--;
		map->objects[i] = map->objects[map->object_count];
		map->name_len[i] = map->name_len[map->object_count];
		memcpy(map->name[i], map->name[map->object_count], sizeof map->name[i]);
	}
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return 0;
}

int belief_cache_set_pack(struct belief_cache *map, uint64_t object_id, uint32_t count,
			  uint32_t cap, const uint64_t *item_id, const uint32_t *item_kind,
			  const int32_t *item_qty)
{
	int rc;

	if (map == NULL)
		return 1;
	pthread_mutex_lock(&map->mu);
	rc = set_pack_locked(map, object_id, count, cap, item_id, item_kind, item_qty);
	pthread_mutex_unlock(&map->mu);
	return rc;
}

int belief_cache_find_open(struct belief_cache *map, uint32_t designation, int32_t from_x,
			   int32_t from_y, uint64_t *object_id, int32_t *x, int32_t *y)
{
	uint32_t i;
	int have = 0;
	uint64_t best_id = 0;
	int32_t best_x = 0;
	int32_t best_y = 0;
	int32_t best_d = 0;

	if (map == NULL || object_id == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock(&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock(&map->mu);
		return 1;
	}
	for (i = 0; i < map->object_count; i++) {
		const struct proto_map_object *obj = &map->objects[i];
		const struct belief_pack *pack;
		int32_t dx;
		int32_t dy;
		int32_t dist;

		if (designation != 0 && obj->designation_id != designation)
			continue;
		pack = pack_of(map, obj->object_id);
		if (pack == NULL || pack->cap == 0 || pack->count >= pack->cap)
			continue;
		dx = axis_gap(obj->x, from_x);
		dy = axis_gap(obj->y, from_y);
		dist = dx > dy ? dx : dy;
		if (!have || dist < best_d || (dist == best_d && obj->object_id < best_id)) {
			have = 1;
			best_d = dist;
			best_id = obj->object_id;
			best_x = obj->x;
			best_y = obj->y;
		}
	}
	pthread_mutex_unlock(&map->mu);
	if (!have)
		return 1;
	*object_id = best_id;
	*x = best_x;
	*y = best_y;
	return 0;
}
