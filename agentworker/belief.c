/* Agent cache. Same wire image as the client. No file is opened.
 */
#include "belief.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct belief_cache {
	pthread_mutex_t mu;
	uint32_t width;
	uint32_t height;
	uint64_t world_gen;
	uint64_t watermark;
	int assembling;
	int ready;
	int known_gen;
	uint32_t max_x;
	uint32_t max_y;
	uint32_t chunks;
	struct proto_map6_cell *cells;
	uint8_t *filled;
	struct proto_map_object objects[PROTO_MAP6_OBJECT_CAP];
	uint16_t name_len[PROTO_MAP6_OBJECT_CAP];
	char name[PROTO_MAP6_OBJECT_CAP][PROTO_VIEW_NAME_MAX + 1];
	uint32_t object_count;
};

static struct proto_map6_cell *cell_at(struct belief_cache *map, uint32_t x, uint32_t y)
{
	return &map->cells[(size_t)y * PROTO_MAP6_SIDE_MAX + x];
}

static int on_map(const struct belief_cache *map, int32_t x, int32_t y)
{
	return x >= 0 && y >= 0 && (uint32_t)x < map->width && (uint32_t)y < map->height;
}

static int in_window(int32_t x, int32_t y, int32_t origin_x, int32_t origin_y)
{
	return x >= origin_x && y >= origin_y &&
	       x < origin_x + (int32_t)PROTO_VIEW6_SIDE &&
	       y < origin_y + (int32_t)PROTO_VIEW6_SIDE;
}

static void wipe_objects(struct belief_cache *map)
{
	memset(map->objects, 0, sizeof map->objects);
	memset(map->name_len, 0, sizeof map->name_len);
	memset(map->name, 0, sizeof map->name);
	map->object_count = 0;
}

static void begin_image(struct belief_cache *map)
{
	memset(map->filled, 0, (size_t)PROTO_MAP6_CELL_CAP);
	wipe_objects(map);
	map->assembling = 1;
	map->ready = 0;
	map->known_gen = 0;
	map->max_x = 0;
	map->max_y = 0;
	map->chunks = 0;
	map->watermark = 0;
	map->width = 0;
	map->height = 0;
}

struct belief_cache *belief_cache_new(void)
{
	struct belief_cache *map;

	map = calloc(1, sizeof *map);
	if (map == NULL)
		return NULL;
	map->cells = calloc((size_t)PROTO_MAP6_CELL_CAP, sizeof *map->cells);
	map->filled = calloc((size_t)PROTO_MAP6_CELL_CAP, 1);
	if (map->cells == NULL || map->filled == NULL ||
	    pthread_mutex_init(&map->mu, NULL) != 0) {
		free(map->cells);
		free(map->filled);
		free(map);
		return NULL;
	}
	return map;
}

void belief_cache_free(struct belief_cache *map)
{
	if (map == NULL)
		return;
	pthread_mutex_destroy(&map->mu);
	free(map->cells);
	free(map->filled);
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

uint32_t belief_cache_chunks(const struct belief_cache *map)
{
	uint32_t n;

	if (map == NULL)
		return 0;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	n = map->chunks;
	pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
	return n;
}

static int take_bytes(const uint8_t **p, const uint8_t *end, void *dst, size_t n)
{
	if ((size_t)(end - *p) < n)
		return -1;
	if (n != 0)
		memcpy(dst, *p, n);
	*p += n;
	return 0;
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

static int note_cell(struct belief_cache *map, const struct proto_map6_cell *cell)
{
	size_t idx;

	if (cell->x < 0 || cell->y < 0)
		return -1;
	if ((uint32_t)cell->x >= PROTO_MAP6_SIDE_MAX || (uint32_t)cell->y >= PROTO_MAP6_SIDE_MAX)
		return -1;
	idx = (size_t)cell->y * PROTO_MAP6_SIDE_MAX + (uint32_t)cell->x;
	map->cells[idx] = *cell;
	map->filled[idx] = 1;
	if ((uint32_t)cell->x + 1u > map->max_x)
		map->max_x = (uint32_t)cell->x + 1u;
	if ((uint32_t)cell->y + 1u > map->max_y)
		map->max_y = (uint32_t)cell->y + 1u;
	if (cell->watermark > map->watermark)
		map->watermark = cell->watermark;
	return 0;
}

static int finish_image(struct belief_cache *map)
{
	uint32_t x;
	uint32_t y;
	uint32_t i;

	if (map->max_x == 0 || map->max_y == 0)
		return -1;
	for (y = 0; y < map->max_y; y++) {
		for (x = 0; x < map->max_x; x++) {
			if (!map->filled[(size_t)y * PROTO_MAP6_SIDE_MAX + x])
				return -1;
		}
	}
	map->width = map->max_x;
	map->height = map->max_y;
	i = 0;
	while (i < map->object_count) {
		if (on_map(map, map->objects[i].x, map->objects[i].y)) {
			i++;
			continue;
		}
		map->object_count--;
		map->objects[i] = map->objects[map->object_count];
		map->name_len[i] = map->name_len[map->object_count];
		memcpy(map->name[i], map->name[map->object_count], sizeof map->name[i]);
	}
	map->assembling = 0;
	map->ready = 1;
	return 0;
}

static int read_names(struct belief_cache *map, const uint8_t **p, const uint8_t *end,
		      uint32_t expect_objects)
{
	struct proto_view_names hdr;
	uint32_t i;

	(void)expect_objects;
	if (take_bytes(p, end, &hdr, sizeof hdr) != 0 || hdr.reserved != 0)
		return -1;
	for (i = 0; i < hdr.count; i++) {
		struct proto_view_name one;
		char text[PROTO_VIEW_NAME_MAX];
		uint32_t pad;
		uint32_t slot;
		int found = 0;

		if (take_bytes(p, end, &one, sizeof one) != 0)
			return -1;
		if (one.reserved != 0 || one.len > PROTO_VIEW_NAME_MAX)
			return -1;
		if (one.len != 0 && take_bytes(p, end, text, one.len) != 0)
			return -1;
		pad = (4u - ((uint32_t)one.len % 4u)) % 4u;
		if (pad != 0) {
			uint8_t skip[4];

			if (take_bytes(p, end, skip, pad) != 0)
				return -1;
		}
		for (slot = 0; slot < map->object_count; slot++) {
			if (map->objects[slot].object_id != one.object_id)
				continue;
			map->name_len[slot] = one.len;
			memset(map->name[slot], 0, sizeof map->name[slot]);
			if (one.len != 0)
				memcpy(map->name[slot], text, one.len);
			found = 1;
			break;
		}
		if (!found)
			return -1;
	}
	return 0;
}

int belief_cache_image(struct belief_cache *map, const void *payload, uint32_t nbytes)
{
	const uint8_t *p;
	const uint8_t *end;
	struct proto_view_snapshot snap;
	struct proto_view6_window win;
	uint32_t i;
	int more;
	int rc = 0;

	if (map == NULL || payload == NULL)
		return -1;
	pthread_mutex_lock(&map->mu);
	if (!map->assembling)
		begin_image(map);
	p = payload;
	end = p + nbytes;
	if (take_bytes(&p, end, &snap, sizeof snap) != 0 || snap.reserved != 0 ||
	    snap.ruleset_id != 6u || snap.cell_count == 0 ||
	    snap.cell_count > PROTO_VIEW_MAX_CELLS ||
	    snap.object_count > PROTO_MAP6_OBJECT_CAP) {
		rc = -1;
		goto out;
	}
	if (take_bytes(&p, end, &win, sizeof win) != 0 || win.reserved0 != 0 ||
	    win.reserved1 != 0) {
		rc = -1;
		goto out;
	}
	if (!map->known_gen) {
		map->world_gen = win.world_gen;
		map->known_gen = 1;
	} else if (win.world_gen != map->world_gen) {
		rc = -1;
		goto out;
	}
	for (i = 0; i < snap.cell_count; i++) {
		struct proto_map6_cell cell;

		if (take_bytes(&p, end, &cell, sizeof cell) != 0 || note_cell(map, &cell) != 0) {
			rc = -1;
			goto out;
		}
	}
	for (i = 0; i < snap.object_count; i++) {
		struct proto_map_object obj;

		if (take_bytes(&p, end, &obj, sizeof obj) != 0) {
			rc = -1;
			goto out;
		}
		upsert_object(map, &obj, NULL, 0);
	}
	if (read_names(map, &p, end, snap.object_count) != 0 || p != end) {
		rc = -1;
		goto out;
	}
	map->chunks++;
	more = (snap.flags & (uint32_t)PROTO_VIEW_MORE) != 0;
	if (!more) {
		if (finish_image(map) != 0) {
			rc = -1;
			goto out;
		}
		rc = 1;
	}
out:
	if (rc < 0)
		map->assembling = 0;
	pthread_mutex_unlock(&map->mu);
	return rc;
}

static int drop_unreplaced(struct belief_cache *map, int32_t x, int32_t y,
			   const uint64_t *kept, uint32_t nkept)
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
	    hdr.ruleset_id != 6u || (hdr.flags & (uint32_t)PROTO_VIEW_MORE) != 0) {
		rc = -1;
		goto out;
	}
	if (take_bytes(&p, end, &win, sizeof win) != 0 || win.reserved0 != 0 ||
	    win.reserved1 != 0 || win.world_gen != hdr.world_gen ||
	    hdr.world_gen != map->world_gen) {
		rc = -1;
		goto out;
	}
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
			if (!on_map(map, cell.x, cell.y)) {
				rc = -1;
				goto out;
			}
			*cell_at(map, (uint32_t)cell.x, (uint32_t)cell.y) = cell;
			if (cell.watermark > map->watermark)
				map->watermark = cell.watermark;
			drop_unreplaced(map, cell.x, cell.y, replaced, nreplaced);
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
			if (op.nbytes != need || !on_map(map, obj.x, obj.y)) {
				rc = -1;
				goto out;
			}
			text = body + sizeof obj + 4u;
			upsert_object(map, &obj, (const char *)text, name_n);
			if (nreplaced < PROTO_MAP6_OBJECT_CAP)
				replaced[nreplaced++] = obj.object_id;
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

int belief_cache_merge(struct belief_cache *map, int32_t origin_x, int32_t origin_y,
		       uint64_t world_gen, const struct proto_map6_cell *cells, uint32_t ncells,
		       const struct proto_map_object *objs, uint32_t nobjs,
		       const char *const *names)
{
	uint32_t i;
	int rc = 0;

	if (map == NULL || (ncells != 0 && cells == NULL))
		return -1;
	pthread_mutex_lock(&map->mu);
	if (!map->ready || world_gen != map->world_gen) {
		rc = -1;
		goto out;
	}
	for (i = 0; i < ncells; i++) {
		const struct proto_map6_cell *cell = &cells[i];

		if (!on_map(map, cell->x, cell->y))
			continue;
		*cell_at(map, (uint32_t)cell->x, (uint32_t)cell->y) = *cell;
		if (cell->watermark > map->watermark)
			map->watermark = cell->watermark;
	}
	i = 0;
	while (i < map->object_count) {
		uint32_t o;
		int seen = 0;

		if (!in_window(map->objects[i].x, map->objects[i].y, origin_x, origin_y)) {
			i++;
			continue;
		}
		for (o = 0; o < nobjs; o++) {
			if (objs[o].object_id == map->objects[i].object_id) {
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
		uint16_t name_n = 0;

		if (objs == NULL)
			break;
		if (!in_window(objs[i].x, objs[i].y, origin_x, origin_y) ||
		    !on_map(map, objs[i].x, objs[i].y))
			continue;
		if (names != NULL && names[i] != NULL)
			name_n = (uint16_t)strlen(names[i]);
		upsert_object(map, &objs[i], names != NULL ? names[i] : NULL, name_n);
	}
out:
	pthread_mutex_unlock(&map->mu);
	return rc;
}

static void clamp_locked(const struct belief_cache *map, uint32_t view_w, uint32_t view_h,
			 int32_t *view_x, int32_t *view_y)
{
	int32_t x = *view_x;
	int32_t y = *view_y;
	int32_t max_x;
	int32_t max_y;

	if (!map->ready || view_w == 0 || view_h == 0 || view_w > map->width ||
	    view_h > map->height) {
		*view_x = 0;
		*view_y = 0;
		return;
	}
	max_x = (int32_t)(map->width - view_w);
	max_y = (int32_t)(map->height - view_h);
	if (x < 0)
		x = 0;
	if (y < 0)
		y = 0;
	if (x > max_x)
		x = max_x;
	if (y > max_y)
		y = max_y;
	*view_x = x;
	*view_y = y;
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
		if (player_x >= (int32_t)view_w)
			x = player_x - (int32_t)view_w + 1;
		if (player_y >= (int32_t)view_h)
			y = player_y - (int32_t)view_h + 1;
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
			size_t at = (size_t)row * view_w + col;
			char glyph = ' ';
			int live = 0;

			if (on_map(map, x, y)) {
				char obj = object_glyph(map, x, y);

				if (obj != 0)
					glyph = obj;
				else
					glyph = terrain_glyph(cell_at((struct belief_cache *)map,
								      (uint32_t)x, (uint32_t)y)
								      ->terrain_id);
			}
			if (have_player && x == player_x && y == player_y && player_glyph != 0)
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

int belief_cache_nearest(struct belief_cache *map, uint32_t designation, int32_t from_x,
			 int32_t from_y, uint32_t required, uint64_t *object_id, int32_t *x,
			 int32_t *y)
{
	uint32_t i;
	int have = 0;
	uint64_t best_id = 0;
	int32_t best_x = 0;
	int32_t best_y = 0;
	int64_t best_d = 0;

	if (map == NULL || object_id == NULL || x == NULL || y == NULL)
		return 1;
	pthread_mutex_lock((pthread_mutex_t *)&map->mu);
	if (!map->ready) {
		pthread_mutex_unlock((pthread_mutex_t *)&map->mu);
		return 1;
	}
	for (i = 0; i < map->object_count; i++) {
		const struct proto_map_object *obj = &map->objects[i];
		int64_t dx;
		int64_t dy;
		int64_t dist;

		if (designation != 0 && obj->designation_id != designation)
			continue;
		if (required != 0 && (obj->flags & required) != required)
			continue;
		dx = (int64_t)obj->x - (int64_t)from_x;
		dy = (int64_t)obj->y - (int64_t)from_y;
		if (dx < 0)
			dx = -dx;
		if (dy < 0)
			dy = -dy;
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
