/* Flag clear searches the published 9x9. A ready cache is searched
 * instead, including an object that viewport never contained.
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

static void fill_window(struct agent_observed *view, uint64_t generation)
{
	uint32_t i = 0;
	int y;
	int x;

	memset(view, 0, sizeof *view);
	view->have_window = 1;
	view->origin_x = 0;
	view->origin_y = 0;
	view->world_gen = 4;
	view->ruleset_id = 6;
	view->generation = generation;
	for (y = 0; y < (int)PROTO_VIEW6_SIDE; y++) {
		for (x = 0; x < (int)PROTO_VIEW6_SIDE; x++) {
			view->cells[i].x = x;
			view->cells[i].y = y;
			view->cells[i].material_id = PROTO_TERRAIN_PLAINS;
			view->cell_watermark[i] = 3;
			i++;
		}
	}
	view->cell_count = i;
	view->object_count = 4;
	view->objects[0].object_id = 100;
	view->objects[0].actor_id = 5;
	view->objects[0].x = 1;
	view->objects[0].y = 1;
	view->objects[0].designation_id = 40;
	view->objects[1].object_id = 10;
	view->objects[1].x = 2;
	view->objects[1].y = 1;
	view->objects[1].designation_id = 7;
	view->objects[2].object_id = 40;
	view->objects[2].x = 1;
	view->objects[2].y = 2;
	view->objects[2].designation_id = 20;
	view->objects[3].object_id = 41;
	view->objects[3].x = 1;
	view->objects[3].y = 4;
	view->objects[3].designation_id = 20;
	view->objects[3].flags = (uint32_t)PROTO_OBJECT_TAKES_ONE;
}

static uint32_t build_image(uint8_t *buf, uint32_t cap)
{
	struct proto_view_snapshot snap;
	struct proto_view6_window win;
	struct proto_view_names names;
	struct proto_map_object objs[7];
	uint32_t n = 0;
	uint32_t y;
	uint32_t x;
	uint32_t need;

	memset(&snap, 0, sizeof snap);
	memset(&win, 0, sizeof win);
	memset(&names, 0, sizeof names);
	memset(objs, 0, sizeof objs);
	snap.cell_count = 16u * 12u;
	snap.object_count = 7;
	snap.ruleset_id = 6;
	win.world_gen = 4;
	objs[0].object_id = 100;
	objs[0].actor_id = 5;
	objs[0].x = 1;
	objs[0].y = 1;
	objs[0].designation_id = 40;
	objs[1].object_id = 10;
	objs[1].x = 2;
	objs[1].y = 1;
	objs[1].designation_id = 7;
	objs[2].object_id = 11;
	objs[2].x = 15;
	objs[2].y = 10;
	objs[2].designation_id = 51;
	objs[3].object_id = 20;
	objs[3].x = 1;
	objs[3].y = 3;
	objs[3].designation_id = 8;
	objs[4].object_id = 21;
	objs[4].x = 3;
	objs[4].y = 1;
	objs[4].designation_id = 8;
	objs[5].object_id = 40;
	objs[5].x = 1;
	objs[5].y = 2;
	objs[5].designation_id = 20;
	objs[6].object_id = 41;
	objs[6].x = 1;
	objs[6].y = 4;
	objs[6].designation_id = 20;
	objs[6].flags = (uint32_t)PROTO_OBJECT_TAKES_ONE;
	need = (uint32_t)sizeof snap + (uint32_t)sizeof win +
	       snap.cell_count * (uint32_t)sizeof(struct proto_map6_cell) +
	       (uint32_t)sizeof objs + (uint32_t)sizeof names;
	if (cap < need)
		return 0;
	memcpy(buf + n, &snap, sizeof snap);
	n += (uint32_t)sizeof snap;
	memcpy(buf + n, &win, sizeof win);
	n += (uint32_t)sizeof win;
	for (y = 0; y < 12; y++) {
		for (x = 0; x < 16; x++) {
			struct proto_map6_cell cell;

			memset(&cell, 0, sizeof cell);
			cell.x = (int32_t)x;
			cell.y = (int32_t)y;
			cell.terrain_id = PROTO_TERRAIN_PLAINS;
			cell.watermark = 3;
			memcpy(buf + n, &cell, sizeof cell);
			n += (uint32_t)sizeof cell;
		}
	}
	memcpy(buf + n, objs, sizeof objs);
	n += (uint32_t)sizeof objs;
	memcpy(buf + n, &names, sizeof names);
	n += (uint32_t)sizeof names;
	return n;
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

static void expect_hit(int (*fn)(uint32_t, uint64_t *, int32_t *, int32_t *),
		       uint32_t designation, uint64_t want_id, int32_t want_x, int32_t want_y,
		       const char *msg)
{
	uint64_t id = 0;
	int32_t x = 0;
	int32_t y = 0;
	int rc = fn(designation, &id, &x, &y);

	expect(rc == 0, msg);
	expect(id == want_id && x == want_x && y == want_y, msg);
}

int main(void)
{
	struct agent_observed view;
	struct proto_view_map_request req;
	uint8_t image[8192];
	uint32_t image_n;
	uint64_t id = 0;
	int32_t x = 0;
	int32_t y = 0;
	int first = 0;
	int rc;

	agent_ruleset_announce();
	fill_window(&view, 1);
	expect(agent_view_publish(&view) == 0, "publish viewport");
	expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, 5, 100) == 0, "admit self");

	expect(agent_belief_forget_slot(0, 11) == 0, "forget with no cache");
	expect(agent_acquire_target(51, &id, &x, &y) == 1, "no deer in the 9x9");
	expect_hit(agent_acquire_target, 7, 10, 2, 1, "near target from the viewport");
	expect(agent_find_nearest(51, 1, 1, 0, &id, &x, &y) == 1, "no deer from a cell");
	rc = agent_find_nearest(7, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 10 && x == 2 && y == 1, "near find from the viewport");
	expect(agent_find_nearest(8, 1, 1, 0, &id, &x, &y) == 1, "tie pair is not in the 9x9");
	rc = agent_find_nearest(20, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 40 && x == 1 && y == 2, "mask 0 keeps the nearer hall");
	rc = agent_find_nearest(20, 1, 1, (uint32_t)PROTO_OBJECT_TAKES_ONE, &id, &x, &y);
	expect(rc == 0 && id == 41 && x == 1 && y == 4, "viewport mask skips the nearer hall");

	expect(agent_belief_open(0) == 1, "open cache");
	expect(agent_belief_ready(0) == 0, "not ready before the image");
	image_n = build_image(image, (uint32_t)sizeof image);
	expect(image_n != 0, "image fits");
	expect(agent_belief_image(0, image, image_n, &first) == 1, "one complete image");
	expect(first == 1, "first ready");
	expect(agent_belief_ready(0) == 1, "cache ready");
	expect(agent_belief_wait(0) == 0, "wait sees ready");

	expect_hit(agent_acquire_target, 51, 11, 15, 10, "deer outside the 9x9");
	expect_hit(agent_acquire_target, 7, 10, 2, 1, "near target still the viewport body");
	rc = agent_find_nearest(8, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 20 && x == 1 && y == 3, "tie keeps the lower id");
	rc = agent_find_nearest(20, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 40 && x == 1 && y == 2, "cache mask 0 keeps the nearer hall");
	rc = agent_find_nearest(20, 1, 1, (uint32_t)PROTO_OBJECT_TAKES_ONE, &id, &x, &y);
	expect(rc == 0 && id == 41 && x == 1 && y == 4, "cache mask skips the nearer hall");

	view.world_gen = 99;
	expect(agent_belief_merge_observed(0, &view) == -1, "world_gen mismatch");
	expect_hit(agent_acquire_target, 51, 11, 15, 10, "mismatch leaves the cache");
	memset(&req, 0, sizeof req);
	expect(agent_belief_note_refresh(0) == 0, "arm one refresh");
	expect(agent_belief_note_refresh(0) == 1, "refresh already waiting");
	expect(agent_belief_request(0, &req) == 0, "refresh names the base");
	expect(req.world_gen == 4 && req.have_base == 1 && req.watermark == 3, "base watermark");

	fill_window(&view, 2);
	view.object_count = 3;
	view.objects[2].object_id = 30;
	view.objects[2].x = 8;
	view.objects[2].y = 8;
	view.objects[2].designation_id = 12;
	expect(agent_find_nearest(12, 1, 1, 0, &id, &x, &y) == 1, "new body is not in the cache yet");
	expect(agent_view_publish(&view) == 0, "publish the new body");
	expect(agent_find_nearest(12, 1, 1, 0, &id, &x, &y) == 1, "cache ignores the live 9x9");
	expect(agent_belief_merge_observed(0, &view) == 0, "merge the viewport");
	rc = agent_find_nearest(12, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 30 && x == 8 && y == 8, "merged body");
	expect_hit(agent_acquire_target, 51, 11, 15, 10, "outside body survives the merge");
	expect(agent_belief_forget_slot(0, 11) == 0, "forget the outside deer");
	expect(agent_acquire_target(51, &id, &x, &y) == 1, "forgotten deer is gone");
	rc = agent_find_nearest_slot(0, 7, 1, 1, 0, &id, &x, &y);
	expect(rc == 0 && id == 10 && x == 2 && y == 1, "slot search still sees the near body");

	{
		struct proto_map6_cell cells[3];
		struct proto_map_object objs[3];
		struct proto_view_map_request req;
		uint8_t payload[1024];
		uint32_t n;

		memset(cells, 0, sizeof cells);
		memset(objs, 0, sizeof objs);
		cells[0].x = 10;
		cells[0].y = 10;
		cells[0].terrain_id = PROTO_TERRAIN_FOREST;
		cells[0].watermark = 3;
		cells[1].x = 11;
		cells[1].y = 10;
		cells[1].terrain_id = PROTO_TERRAIN_PLAINS;
		cells[1].watermark = 3;
		cells[2].x = 14;
		cells[2].y = 10;
		cells[2].terrain_id = PROTO_TERRAIN_PLAINS;
		cells[2].watermark = 3;
		objs[0].object_id = 70;
		objs[0].x = 10;
		objs[0].y = 10;
		objs[0].designation_id = 51;
		objs[1].object_id = 81;
		objs[1].x = 11;
		objs[1].y = 10;
		objs[1].designation_id = 20;
		objs[2].object_id = 80;
		objs[2].x = 14;
		objs[2].y = 10;
		objs[2].designation_id = 20;
		objs[2].flags = (uint32_t)PROTO_OBJECT_TAKES_ONE;
		n = pack_delta(payload, (uint32_t)sizeof payload, 4, cells, 3, objs, 3);
		expect(n != 0, "team window packed");
		expect(agent_belief_delta(0, payload, n) == 0, "team window applied");
		rc = agent_find_nearest(51, 1, 1, 0, &id, &x, &y);
		expect(rc == 0 && id == 70 && x == 10 && y == 10, "team deer outside the 9x9");
		rc = agent_find_nearest(20, 11, 10, 0, &id, &x, &y);
		expect(rc == 0 && id == 81 && x == 11 && y == 10, "nearer team hall has no bit");
		rc = agent_find_nearest(20, 11, 10, (uint32_t)PROTO_OBJECT_TAKES_ONE, &id, &x, &y);
		expect(rc == 0 && id == 80 && x == 14 && y == 10, "team hall keeps the bit");
		rc = agent_find_nearest(40, 1, 1, 0, &id, &x, &y);
		expect(rc == 0 && id == 100 && x == 1 && y == 1, "own body stays");
		n = pack_delta(payload, (uint32_t)sizeof payload, 9, cells, 1, NULL, 0);
		expect(n != 0, "mismatched window packed");
		agent_belief_clear_refresh(0);
		expect(agent_belief_delta(0, payload, n) == 2, "wrong world_gen");
		rc = agent_find_nearest(51, 1, 1, 0, &id, &x, &y);
		expect(rc == 0 && id == 70 && x == 10 && y == 10, "mismatch leaves the deer");
		expect(agent_belief_ready(0) == 1, "mismatch leaves the cache");
		memset(&req, 0, sizeof req);
		expect(agent_belief_note_refresh(0) == 0, "mismatch can arm one refresh");
		expect(agent_belief_request(0, &req) == 0, "mismatch names the base");
		expect(req.world_gen == 4 && req.have_base == 1, "mismatch keeps world_gen");
		n = pack_delta(payload, (uint32_t)sizeof payload, 4, cells, 1, NULL, 0);
		expect(n != 0, "cell window packed");
		expect(agent_belief_delta(0, payload, n) == 0, "cell with no object");
		expect(agent_find_nearest(51, 1, 1, 0, &id, &x, &y) == 1, "team deer left");
		rc = agent_find_nearest(20, 11, 10, (uint32_t)PROTO_OBJECT_TAKES_ONE, &id, &x, &y);
		expect(rc == 0 && id == 80 && x == 14 && y == 10, "hall outside that cell stays");
		rc = agent_find_nearest(7, 1, 1, 0, &id, &x, &y);
		expect(rc == 0 && id == 10 && x == 2 && y == 1, "untouched body stays");
		rc = agent_find_nearest(40, 1, 1, 0, &id, &x, &y);
		expect(rc == 0 && id == 100 && x == 1 && y == 1, "own body still stays");
	}

	agent_belief_saw_other(1);
	expect(agent_belief_forget_slot(1, 11) == 0, "forget on a clear flag");
	expect(agent_belief_wait(1) == 0, "flag clear does not wait");
	expect(agent_belief_open(1) == -1, "flag clear allocates nothing");
	expect(agent_belief_take_map(1) == 0, "flag clear discards a map frame");
	expect(agent_belief_ready(1) == 0, "flag clear stays empty");

	if (fails)
		return 1;
	return 0;
}
