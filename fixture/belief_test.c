/* Flag clear searches the published 9x9. A ready cache is searched
 * instead. The first own viewport opens the cache. A teammate delta
 * before that is stored and does not.
 */
#include "agent.h"
#include "belief.h"
#include "layer.h"

#include <stdio.h>
#include <string.h>

static int fails;

static void expect(int cond, const char *msg)
{
	if (cond)
		return;
	fprintf(stderr, "fail: %s\n", msg);
	fails++;
}

static void fill_at(struct agent_observed *view, int32_t ox, int32_t oy, uint64_t world_gen)
{
	uint32_t i = 0;
	int y;
	int x;

	memset(view, 0, sizeof *view);
	view->have_window = 1;
	view->origin_x = ox;
	view->origin_y = oy;
	view->world_gen = world_gen;
	view->ruleset_id = 6;
	view->generation = 1;
	for (y = 0; y < (int)PROTO_VIEW6_SIDE; y++) {
		for (x = 0; x < (int)PROTO_VIEW6_SIDE; x++) {
			view->cells[i].x = ox + x;
			view->cells[i].y = oy + y;
			view->cells[i].material_id = PROTO_TERRAIN_PLAINS;
			view->cell_watermark[i] = 3;
			i++;
		}
	}
	view->cell_count = i;
}

static void add_obj(struct agent_observed *view, uint64_t id, int32_t x, int32_t y,
		    uint32_t designation, uint32_t flags)
{
	struct proto_map_object *obj;

	obj = &view->objects[view->object_count++];
	memset(obj, 0, sizeof *obj);
	obj->object_id = id;
	obj->x = x;
	obj->y = y;
	obj->designation_id = designation;
	obj->flags = flags;
}

static uint32_t pack_delta(uint8_t *buf, uint32_t cap, uint64_t world_gen,
			  const struct proto_map6_cell *cells, uint32_t ncells,
			  const struct proto_map_object *objs, uint32_t nobjs)
{
	struct proto_view_map_delta hdr;
	struct proto_view6_window win;
	uint32_t n = 0;
	uint32_t i;

	memset(&hdr, 0, sizeof hdr);
	memset(&win, 0, sizeof win);
	hdr.world_gen = world_gen;
	hdr.op_count = ncells + nobjs;
	hdr.ruleset_id = 6;
	win.world_gen = world_gen;
	if (sizeof hdr + sizeof win > cap)
		return 0;
	memcpy(buf + n, &hdr, sizeof hdr);
	n += (uint32_t)sizeof hdr;
	memcpy(buf + n, &win, sizeof win);
	n += (uint32_t)sizeof win;
	for (i = 0; i < ncells; i++) {
		struct proto_delta_op op;

		memset(&op, 0, sizeof op);
		op.code = (uint16_t)PROTO_DELTA_CELL_REPLACE;
		op.nbytes = (uint32_t)sizeof cells[i];
		if (n + sizeof op + sizeof cells[i] > cap)
			return 0;
		memcpy(buf + n, &op, sizeof op);
		n += (uint32_t)sizeof op;
		memcpy(buf + n, &cells[i], sizeof cells[i]);
		n += (uint32_t)sizeof cells[i];
	}
	for (i = 0; i < nobjs; i++) {
		struct proto_delta_op op;
		uint16_t name_len = 0;
		uint16_t name_reserved = 0;

		memset(&op, 0, sizeof op);
		op.code = (uint16_t)PROTO_DELTA_OBJECT_REPLACE;
		op.nbytes = (uint32_t)sizeof objs[i] + 4u;
		if (n + sizeof op + op.nbytes > cap)
			return 0;
		memcpy(buf + n, &op, sizeof op);
		n += (uint32_t)sizeof op;
		memcpy(buf + n, &objs[i], sizeof objs[i]);
		n += (uint32_t)sizeof objs[i];
		memcpy(buf + n, &name_len, sizeof name_len);
		n += (uint32_t)sizeof name_len;
		memcpy(buf + n, &name_reserved, sizeof name_reserved);
		n += (uint32_t)sizeof name_reserved;
	}
	return n;
}

static void expect_at(uint64_t id, int32_t want_x, int32_t want_y, const char *msg)
{
	int32_t x = 0;
	int32_t y = 0;

	expect(agent_belief_locate(0, id, &x, &y) == 0, msg);
	expect(x == want_x && y == want_y, msg);
}

static char glyph_at(struct belief_cache *map, int32_t x, int32_t y)
{
	char ch = '?';
	uint8_t dim = 0;

	if (belief_cache_paint(map, x, y, 1, 1, 0, 0, 0, 0, 0, 0, 0, &ch, &dim) != 0)
		return '?';
	return ch;
}

/* A first stamp may record generation 0 and terrain 0. A later
 * generation 0 does not clear a known generation. Terrain 0 does
 * not wipe stored terrain or the objects on that cell.
 */
static void stamp_rules(void)
{
	struct belief_cache *map;
	struct proto_map6_cell cell;
	struct proto_map_object obj;
	uint8_t buf[512];
	uint32_t n;
	int32_t x = 0;
	int32_t y = 0;
	uint64_t mark;

	map = belief_cache_new();
	expect(map != NULL, "cache allocates");
	if (map == NULL)
		return;

	memset(&cell, 0, sizeof cell);
	cell.x = 0;
	cell.y = 0;
	cell.terrain_id = 0;
	cell.watermark = 2;
	expect(belief_cache_merge(map, 0, 0, 0, &cell, 1, NULL, 0, NULL) == 0,
	       "first stamp accepts generation 0");
	expect(belief_cache_world_gen(map) == 0, "first stamp records generation 0");
	expect(belief_cache_watermark(map) == 2, "first stamp records terrain 0");
	expect(glyph_at(map, 0, 0) == ' ', "terrain 0 paints as empty");

	memset(&cell, 0, sizeof cell);
	memset(&obj, 0, sizeof obj);
	cell.x = 1;
	cell.y = 0;
	cell.terrain_id = PROTO_TERRAIN_PLAINS;
	cell.watermark = 3;
	obj.object_id = 7;
	obj.x = 1;
	obj.y = 0;
	obj.designation_id = 51;
	expect(belief_cache_merge(map, 0, 0, 0, &cell, 1, &obj, 1, NULL) == 0,
	       "same generation 0 keeps the square");
	expect(glyph_at(map, 0, 0) == ' ', "earlier terrain 0 stays");
	expect(belief_cache_locate(map, 7, &x, &y) == 0 && x == 1 && y == 0,
	       "generation 0 object is stored");

	memset(&cell, 0, sizeof cell);
	cell.x = 2;
	cell.y = 0;
	cell.terrain_id = PROTO_TERRAIN_FOREST;
	cell.watermark = 4;
	expect(belief_cache_merge(map, 0, 0, 4, &cell, 1, NULL, 0, NULL) == 0,
	       "non-zero generation clears");
	expect(belief_cache_world_gen(map) == 4, "generation is 4");
	expect(belief_cache_locate(map, 7, &x, &y) == 1, "clear drops the generation 0 object");
	expect(glyph_at(map, 2, 0) == ';', "new window stores forest");
	expect(glyph_at(map, 0, 0) == ' ', "cleared cell is empty");
	mark = belief_cache_watermark(map);
	expect(mark == 4, "clear then stamp watermark");

	memset(&cell, 0, sizeof cell);
	memset(&obj, 0, sizeof obj);
	cell.x = 2;
	cell.y = 0;
	cell.terrain_id = PROTO_TERRAIN_WATER;
	cell.watermark = 40;
	obj.object_id = 8;
	obj.x = 3;
	obj.y = 0;
	obj.designation_id = 51;
	expect(belief_cache_merge(map, 0, 0, 0, &cell, 1, &obj, 1, NULL) == 0,
	       "later generation 0 merge is ignored");
	expect(belief_cache_world_gen(map) == 4, "generation 0 merge does not clear");
	expect(belief_cache_watermark(map) == mark, "generation 0 merge writes no watermark");
	expect(belief_cache_locate(map, 8, &x, &y) == 1, "generation 0 merge writes no object");
	expect(glyph_at(map, 2, 0) == ';', "generation 0 merge leaves forest");

	n = pack_delta(buf, (uint32_t)sizeof buf, 0, &cell, 1, &obj, 1);
	expect(n != 0 && belief_cache_delta(map, buf, n) == 0, "later generation 0 delta is ignored");
	expect(belief_cache_locate(map, 8, &x, &y) == 1, "generation 0 delta writes no object");
	expect(glyph_at(map, 2, 0) == ';', "generation 0 delta leaves forest");
	expect(belief_cache_world_gen(map) == 4, "generation 0 delta does not clear");

	memset(&obj, 0, sizeof obj);
	obj.object_id = 11;
	obj.x = 2;
	obj.y = 0;
	obj.designation_id = 51;
	n = pack_delta(buf, (uint32_t)sizeof buf, 4, NULL, 0, &obj, 1);
	expect(n != 0 && belief_cache_delta(map, buf, n) == 0, "object op in the real generation");
	expect(belief_cache_locate(map, 11, &x, &y) == 0 && x == 2 && y == 0, "deer sits on forest");

	memset(&cell, 0, sizeof cell);
	memset(&obj, 0, sizeof obj);
	cell.x = 2;
	cell.y = 0;
	cell.terrain_id = 0;
	cell.watermark = 99;
	obj.object_id = 12;
	obj.x = 4;
	obj.y = 0;
	obj.designation_id = 51;
	n = pack_delta(buf, (uint32_t)sizeof buf, 4, &cell, 1, &obj, 1);
	expect(n != 0 && belief_cache_delta(map, buf, n) == 0, "terrain 0 cell with an object op");
	expect(belief_cache_locate(map, 11, &x, &y) == 0, "terrain 0 does not drop the deer");
	expect(belief_cache_locate(map, 12, &x, &y) == 0 && x == 4 && y == 0,
	       "object op still applies beside the skipped cell");
	expect(belief_cache_watermark(map) == mark, "skipped terrain 0 does not move the watermark");
	expect(belief_cache_forget(map, 11) == 0, "forget the deer to see terrain");
	expect(glyph_at(map, 2, 0) == ';', "terrain 0 does not wipe forest");

	memset(&cell, 0, sizeof cell);
	memset(&obj, 0, sizeof obj);
	cell.x = 4;
	cell.y = 0;
	cell.terrain_id = PROTO_TERRAIN_PLAINS;
	cell.watermark = 5;
	obj.object_id = 12;
	obj.x = 4;
	obj.y = 0;
	obj.designation_id = 51;
	expect(belief_cache_merge(map, 0, 0, 4, &cell, 1, &obj, 1, NULL) == 0,
	       "plains under the deer");
	expect(glyph_at(map, 4, 0) == 'd', "the deer covers plains");
	memset(&cell, 0, sizeof cell);
	cell.x = 4;
	cell.y = 0;
	cell.terrain_id = 0;
	cell.watermark = 80;
	expect(belief_cache_merge(map, 0, 0, 4, &cell, 1, NULL, 0, NULL) == 0,
	       "merge terrain 0 skips the cell");
	expect(belief_cache_locate(map, 12, &x, &y) == 0 && x == 4 && y == 0,
	       "merge terrain 0 does not drop the deer");
	expect(belief_cache_watermark(map) == 5, "merge terrain 0 keeps the plains watermark");
	expect(belief_cache_forget(map, 12) == 0, "forget to see plains");
	expect(glyph_at(map, 4, 0) == ',', "terrain 0 does not wipe plains");

	memset(&cell, 0, sizeof cell);
	memset(&obj, 0, sizeof obj);
	cell.x = 5;
	cell.y = 0;
	cell.terrain_id = 0;
	cell.watermark = 6;
	obj.object_id = 13;
	obj.x = 5;
	obj.y = 0;
	obj.designation_id = 51;
	expect(belief_cache_merge(map, 0, 0, 4, &cell, 1, &obj, 1, NULL) == 0,
	       "object on empty terrain");
	cell.watermark = 8;
	n = pack_delta(buf, (uint32_t)sizeof buf, 4, &cell, 1, NULL, 0);
	expect(n != 0 && belief_cache_delta(map, buf, n) == 0, "terrain 0 replace on empty terrain");
	expect(belief_cache_locate(map, 13, &x, &y) == 1, "empty terrain still drops its object");
	expect(belief_cache_watermark(map) == 8, "terrain 0 is stored when the cell was empty");

	memset(&cell, 0, sizeof cell);
	memset(&obj, 0, sizeof obj);
	cell.x = 6;
	cell.y = 0;
	cell.terrain_id = PROTO_TERRAIN_PLAINS;
	cell.watermark = 7;
	obj.object_id = 14;
	obj.x = 6;
	obj.y = 0;
	obj.designation_id = 51;
	n = pack_delta(buf, (uint32_t)sizeof buf, 9, &cell, 1, &obj, 1);
	expect(n != 0 && belief_cache_delta(map, buf, n) == 0, "different generation clears");
	expect(belief_cache_world_gen(map) == 9, "generation is 9");
	expect(belief_cache_locate(map, 14, &x, &y) == 0, "new generation keeps its deer");
	expect(glyph_at(map, 2, 0) == ' ', "old forest is cleared");
	expect(glyph_at(map, 4, 0) == ' ', "old plains are cleared");

	belief_cache_free(map);
}

int main(void)
{
	struct agent_observed view;
	uint8_t payload[1024];
	uint64_t id = 0;
	int32_t x = 0;
	int32_t y = 0;
	int rc;

	agent_ruleset_announce();
	fill_at(&view, 0, 0, 4);
	add_obj(&view, 100, 1, 1, 40, 0);
	view.objects[0].actor_id = 5;
	add_obj(&view, 10, 2, 1, 7, 0);
	add_obj(&view, 40, 1, 2, 20, 0);
	add_obj(&view, 41, 1, 4, 20, 0);
	expect(agent_view_publish(&view) == 0, "publish viewport");
	expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, 5, 100) == 0, "admit self");

	expect(agent_belief_forget_slot(0, 11) == 0, "forget with no cache");
	expect(agent_acquire_target(51, &id, &x, &y) == 1, "no deer in the 9x9");
	expect(agent_acquire_target(7, &id, &x, &y) == 0 && id == 10 && x == 2 && y == 1,
	       "near target from the viewport");
	expect(agent_find_nearest(51, 1, 1, 0, &id, &x, &y) == 1, "no deer from a cell");
	rc = agent_find_nearest(7, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 10 && x == 2 && y == 1, "near find from the viewport");
	expect(agent_find_nearest(8, 1, 1, 0, &id, &x, &y) == 1, "tie pair is not in the 9x9");
	rc = agent_find_nearest(20, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 40 && x == 1 && y == 2, "mask 0 keeps the nearer hall");
	rc = agent_find_open_slot(0, 20, 1, 1, &id, &x, &y);
	expect(rc == 1, "no cache means no open hall");

	expect(agent_belief_open(0) == 1, "open cache");
	expect(agent_belief_ready(0) == 0, "not ready before the first viewport");
	expect(agent_belief_admit(0) == 2, "empty roster admits think");
	expect(agent_belief_admit(0) == 0, "a second admit is quiet");
	expect(agent_belief_wait(0) == 0, "admitted slot does not wait");
	expect(agent_belief_ready(0) == 0, "admit does not ready the cache");
	view.cell_count = 80;
	expect(agent_belief_merge_observed(0, &view) == 1, "short window");
	expect(agent_belief_ready(0) == 0, "short window stays loading");

	{
		struct proto_map6_cell cell;
		struct proto_map_object obj;
		uint32_t n;

		memset(&cell, 0, sizeof cell);
		memset(&obj, 0, sizeof obj);
		cell.x = 10;
		cell.y = 10;
		cell.terrain_id = PROTO_TERRAIN_FOREST;
		cell.watermark = 3;
		obj.object_id = 70;
		obj.x = 10;
		obj.y = 10;
		obj.designation_id = 51;
		n = pack_delta(payload, (uint32_t)sizeof payload, 4, &cell, 1, &obj, 1);
		expect(n != 0, "early delta packed");
		{
			struct proto_view_map_delta hdr;
			struct proto_delta_op op;
			unsigned char raw[28];
			uint64_t account = 41;
			uint64_t object = 0;
			uint32_t kind = 0;
			int32_t qty = 0;

			expect(n + sizeof op + sizeof raw <= sizeof payload, "early cargo fits");
			memcpy(&hdr, payload, sizeof hdr);
			hdr.op_count++;
			memcpy(payload, &hdr, sizeof hdr);
			memset(&op, 0, sizeof op);
			memset(raw, 0, sizeof raw);
			op.code = (uint16_t)PROTO_DELTA_CARGO_REPLACE;
			op.nbytes = 28u;
			memcpy(raw, &account, sizeof account);
			memcpy(raw + 8, &object, sizeof object);
			memcpy(raw + 16, &kind, sizeof kind);
			memcpy(raw + 20, &qty, sizeof qty);
			memcpy(payload + n, &op, sizeof op);
			n += (uint32_t)sizeof op;
			memcpy(payload + n, raw, sizeof raw);
			n += (uint32_t)sizeof raw;
		}
		expect(agent_belief_delta(0, payload, n) == 0, "delta before the first viewport");
		expect(agent_belief_ready(0) == 0, "early delta stays loading");
		expect_at(70, 10, 10, "early deer is stored");
		expect(agent_find_nearest(51, 1, 1, 0, &id, &x, &y) == 1,
		       "loading still searches the 9x9");
		expect(agent_find_open_slot(0, 20, 1, 1, &id, &x, &y) == 1,
		       "loading does not offer an open hall");
	}

	fill_at(&view, 0, 0, 4);
	add_obj(&view, 100, 1, 1, 40, 0);
	view.objects[0].actor_id = 5;
	add_obj(&view, 10, 2, 1, 7, 0);
	add_obj(&view, 40, 1, 2, 20, 0);
	add_obj(&view, 41, 1, 4, 20, 0);
	add_obj(&view, 20, 1, 3, 8, 0);
	add_obj(&view, 21, 3, 1, 8, 0);
	expect(agent_belief_merge_observed(0, &view) == 2, "first viewport opens the cache");
	expect(agent_belief_ready(0) == 1, "cache ready");
	expect(agent_belief_wait(0) == 0, "wait sees ready");
	expect(agent_find_nearest(51, 1, 1, 0, &id, &x, &y) == 0 && id == 70 && x == 10 && y == 10,
	       "deer outside the 9x9");
	rc = agent_find_nearest(7, 4, 4, 0, &id, &x, &y);
	expect(rc == 0 && id == 10 && x == 2 && y == 1, "center returns the same cell");
	rc = agent_find_nearest(7, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 10 && x == 2 && y == 1, "near target still the viewport body");
	rc = agent_find_nearest(8, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 20 && x == 1 && y == 3, "tie keeps the lower id");
	rc = agent_find_nearest(20, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 40 && x == 1 && y == 2, "cache mask 0 keeps the nearer hall");
	rc = agent_find_open_slot(0, 20, 1, 1, &id, &x, &y);
	expect(rc == 0 && id == 41 && x == 1 && y == 4, "empty pack stored while loading is open");
	{
		uint64_t ids[8];
		uint32_t kinds[8];
		int32_t qtys[8];
		uint32_t i;
		struct proto_view_map_delta hdr;
		struct proto_view6_window win;
		struct proto_delta_op op;
		unsigned char raw[28];
		uint64_t account = 40;
		uint64_t object = 0;
		uint32_t n;

		memset(ids, 0, sizeof ids);
		memset(kinds, 0, sizeof kinds);
		memset(qtys, 0, sizeof qtys);
		for (i = 0; i < 8; i++)
			ids[i] = 1100u + i;
		expect(agent_belief_set_pack(40, 8, 8, ids, kinds, qtys) == 0, "full hall pack");
		expect(agent_belief_set_pack(41, 0, 8, NULL, NULL, NULL) == 0, "empty hall pack");
		rc = agent_find_open_slot(0, 20, 1, 1, &id, &x, &y);
		expect(rc == 0 && id == 41 && x == 1 && y == 4, "full nearer hall is skipped");
		memset(&hdr, 0, sizeof hdr);
		memset(&win, 0, sizeof win);
		memset(&op, 0, sizeof op);
		memset(raw, 0, sizeof raw);
		hdr.world_gen = 4;
		hdr.op_count = 1;
		hdr.ruleset_id = 6;
		win.world_gen = 4;
		op.code = (uint16_t)PROTO_DELTA_CARGO_REPLACE;
		op.nbytes = 28u;
		memcpy(raw, &account, sizeof account);
		memcpy(raw + 8, &object, sizeof object);
		n = 0;
		memcpy(payload + n, &hdr, sizeof hdr);
		n += (uint32_t)sizeof hdr;
		memcpy(payload + n, &win, sizeof win);
		n += (uint32_t)sizeof win;
		memcpy(payload + n, &op, sizeof op);
		n += (uint32_t)sizeof op;
		memcpy(payload + n, raw, sizeof raw);
		n += (uint32_t)sizeof raw;
		expect(agent_belief_delta(0, payload, n) == 0, "empty marker reopens the hall");
		rc = agent_find_open_slot(0, 20, 1, 1, &id, &x, &y);
		expect(rc == 0 && id == 40 && x == 1 && y == 2, "nearer open hall wins");
	}

	fill_at(&view, 0, 0, 4);
	add_obj(&view, 100, 1, 1, 40, 0);
	add_obj(&view, 10, 2, 1, 7, 0);
	add_obj(&view, 30, 8, 8, 12, 0);
	expect(agent_belief_merge_observed(0, &view) == 0, "later viewport stays ready");
	rc = agent_find_nearest(12, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 30 && x == 8 && y == 8, "merged body");
	expect_at(70, 10, 10, "outside deer survives the same generation");

	{
		struct proto_map_object obj;
		uint32_t n;

		memset(&obj, 0, sizeof obj);
		obj.object_id = 200;
		obj.x = 100;
		obj.y = 0;
		obj.designation_id = 51;
		n = pack_delta(payload, (uint32_t)sizeof payload, 4, NULL, 0, &obj, 1);
		expect(n != 0, "far deer packed");
		expect(agent_belief_delta(0, payload, n) == 0, "far deer applied");
	}

	fill_at(&view, -4, -4, 4);
	add_obj(&view, 199, -1, 0, 51, 0);
	add_obj(&view, 250, 0, -1, 51, 0);
	expect(agent_belief_merge_observed(0, &view) == 0, "seam window stored");
	expect_at(199, 799, 0, "west of 0 wraps to 799");
	expect_at(250, 0, 799, "south of 0 wraps to 799");
	rc = agent_find_nearest(51, 0, 0, 0, &id, &x, &y);
	expect(rc == 0 && id == 199 && x == 799 && y == 0, "seam neighbor is distance 1");

	fill_at(&view, 396, 196, 4);
	add_obj(&view, 300, 400, 200, 12, 0);
	expect(agent_belief_merge_observed(0, &view) == 0, "window at world (400, 200)");
	expect_at(300, 400, 200, "leaf 6 cell stays put");
	expect_at(199, 799, 0, "seam deer stays outside that window");

	{
		struct proto_map6_cell cell;
		uint32_t n;

		memset(&cell, 0, sizeof cell);
		cell.x = 10;
		cell.y = 10;
		cell.terrain_id = PROTO_TERRAIN_PLAINS;
		cell.watermark = 4;
		n = pack_delta(payload, (uint32_t)sizeof payload, 4, &cell, 1, NULL, 0);
		expect(n != 0, "cell replace packed");
		expect(agent_belief_delta(0, payload, n) == 0, "cell with no object");
		expect(agent_belief_locate(0, 70, &x, &y) == 1, "replaced cell drops the deer");
		expect_at(199, 799, 0, "seam deer stays");
		expect_at(200, 100, 0, "far deer stays");
	}

	{
		struct proto_map6_cell cell;
		struct proto_map_object obj;
		uint32_t n;

		memset(&cell, 0, sizeof cell);
		memset(&obj, 0, sizeof obj);
		cell.x = 1;
		cell.y = 1;
		cell.terrain_id = PROTO_TERRAIN_PLAINS;
		cell.watermark = 5;
		obj.object_id = 88;
		obj.x = 1;
		obj.y = 1;
		obj.designation_id = 51;
		n = pack_delta(payload, (uint32_t)sizeof payload, 99, &cell, 1, &obj, 1);
		expect(n != 0, "new generation packed");
		expect(agent_belief_delta(0, payload, n) == 0, "generation change applies");
		expect(agent_belief_ready(0) == 1, "generation change leaves the slot ready");
		expect_at(88, 1, 1, "new generation keeps its deer");
		expect(agent_belief_locate(0, 199, &x, &y) == 1, "generation change clears the square");
		expect(agent_belief_locate(0, 300, &x, &y) == 1, "leaf 6 object is cleared too");
		expect(agent_belief_forget_slot(0, 88) == 0, "forget the new deer");
		expect(agent_find_nearest(51, 1, 1, 0, &id, &x, &y) == 1, "forgotten deer is gone");
	}

	fill_at(&view, 0, 0, 99);
	add_obj(&view, 40, 1, 2, 20, 0);
	expect(agent_belief_merge_observed(0, &view) == 0, "hall returns after the generation");
	rc = agent_find_nearest(20, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 40 && x == 1 && y == 2, "the hall is back");
	expect(agent_find_open_slot(0, 20, 1, 1, &id, &x, &y) == 1,
	       "a generation change drops the pack");

	fill_at(&view, 0, 0, 0);
	add_obj(&view, 50, 8, 8, 12, 0);
	expect(agent_belief_open(2) == 1, "open a second cache");
	expect(agent_belief_merge_observed(2, &view) == 2, "generation 0 is a real stamp");
	expect(agent_belief_ready(2) == 1, "second cache ready");
	fill_at(&view, 100, 100, 0);
	expect(agent_belief_merge_observed(2, &view) == 0, "same generation 0 keeps the square");
	expect(agent_belief_locate(2, 50, &x, &y) == 0 && x == 8 && y == 8,
	       "object outside the new window stays");
	fill_at(&view, 0, 0, 1);
	expect(agent_belief_merge_observed(2, &view) == 0, "next generation clears");
	expect(agent_belief_locate(2, 50, &x, &y) == 1, "cleared object is gone");

	expect(agent_belief_open(3) == 1, "open a reset cache");
	expect(agent_belief_admit(3) == 2, "admit before reset");
	agent_belief_reset(3);
	expect(agent_belief_open(3) == 1, "open after reset");
	expect(agent_belief_admit(3) == 2, "reset clears the admit");
	agent_belief_fail(3);
	expect(agent_belief_wait(3) == -1, "fail closes the admit");
	agent_belief_reset(3);

	agent_alien_slot_set(0);
	fill_at(&view, 795, 795, 100);
	view.generation = 2;
	add_obj(&view, 800, 799, 799, 40, 0);
	add_obj(&view, 801, 800, 799, 51, 0);
	add_obj(&view, 802, 799, 800, 20, 0);
	expect(agent_view_publish(&view) == 0, "publish the corner window");
	expect(agent_belief_merge_observed(0, &view) == 0, "corner window stored");
	{
		struct agent_observed got;

		expect(agent_view_copy(&got) == 0 && got.origin_x == 795 && got.origin_y == 795,
		       "corner window is the acting view");
	}
	expect_at(801, 0, 799, "corner deer wraps to (0, 799)");
	expect_at(802, 799, 0, "corner hall wraps to (799, 0)");
	expect(agent_belief_set_pack(802, 0, 8, NULL, NULL, NULL) == 0, "corner hall is open");
	rc = agent_find_nearest(51, 799, 799, 0, &id, &x, &y);
	expect(rc == 0 && id == 801 && x == 800 && y == 799, "corner deer uses the window cell");
	rc = agent_find_open_slot(0, 20, 799, 799, &id, &x, &y);
	expect(rc == 0 && id == 802 && x == 799 && y == 800, "corner hall uses the window cell");
	expect_at(801, 0, 799, "corner deer stays wrapped in the cache");
	expect_at(802, 799, 0, "corner hall stays wrapped in the cache");

	{
		struct proto_map6_cell cell;
		struct proto_map_object obj;
		uint32_t n;

		memset(&obj, 0, sizeof obj);
		obj.object_id = 900;
		obj.x = 20;
		obj.y = 20;
		obj.designation_id = 51;
		n = pack_delta(payload, (uint32_t)sizeof payload, 0, NULL, 0, &obj, 1);
		expect(n != 0, "generation 0 delta packed");
		expect(agent_belief_delta(0, payload, n) == 0, "generation 0 delta is ignored");
		expect(agent_belief_locate(0, 900, &x, &y) == 1, "generation 0 writes no object");
		expect_at(801, 0, 799, "generation 0 leaves the corner deer");

		fill_at(&view, 0, 0, 0);
		add_obj(&view, 901, 4, 4, 51, 0);
		expect(agent_belief_merge_observed(0, &view) == 0, "generation 0 viewport is ignored");
		expect(agent_belief_locate(0, 901, &x, &y) == 1, "generation 0 viewport writes no object");
		expect_at(801, 0, 799, "generation 0 viewport leaves the corner deer");

		memset(&cell, 0, sizeof cell);
		memset(&obj, 0, sizeof obj);
		cell.x = 0;
		cell.y = 799;
		cell.terrain_id = 0;
		cell.watermark = 50;
		obj.object_id = 902;
		obj.x = 6;
		obj.y = 6;
		obj.designation_id = 51;
		n = pack_delta(payload, (uint32_t)sizeof payload, 100, &cell, 1, &obj, 1);
		expect(n != 0, "terrain 0 delta packed");
		expect(agent_belief_delta(0, payload, n) == 0, "terrain 0 cell keeps the deer");
		expect_at(801, 0, 799, "terrain 0 does not drop the deer");
		expect_at(902, 6, 6, "object op in the real generation applies");
	}

	stamp_rules();

	agent_belief_saw_other(1);
	expect(agent_belief_forget_slot(1, 11) == 0, "forget on a clear flag");
	expect(agent_belief_admit(1) == 0, "flag clear does not admit");
	expect(agent_belief_wait(1) == 0, "flag clear does not wait");
	expect(agent_belief_open(1) == -1, "flag clear allocates nothing");
	expect(agent_belief_take_map(1) == 0, "flag clear discards a map frame");
	expect(agent_belief_ready(1) == 0, "flag clear stays empty");

	if (fails) {
		fprintf(stderr, "%d failed\n", fails);
		return 1;
	}
	printf("belief_test ok\n");
	return 0;
}
