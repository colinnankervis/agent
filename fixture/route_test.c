/* A sealed 9x9 still queues move-to. The server searches that leaf.
   Already adjacent returns 1 and sends nothing. A missing actor cell
   returns 2 and sends nothing. A goal on another leaf sends one
   cardinal step from the live window. */
#include "agent.h"
#include "layer.h"
#include "ruleset6.h"

#include "map/map.h"
#include "queue/queue.h"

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

/* command.c calls this from agent_command_init. The test never inits. */
int agent_layer_connections(void)
{
	return 1;
}

static const uint64_t actor = 9001;
static const uint64_t unit_object = 10;
static const uint64_t hall = 40;
static const uint64_t goal = 77;

static void fill_window(struct agent_observed *view, uint64_t generation)
{
	int y;
	int x;
	uint32_t n = 0;

	memset(view, 0, sizeof *view);
	view->have_window = 1;
	view->origin_x = 0;
	view->origin_y = 0;
	view->ruleset_id = 6;
	view->generation = generation;
	view->sim_tick = generation;
	view->world_version = 1;
	view->agent_version = 1;
	for (y = 0; y < 9; y++) {
		for (x = 0; x < 9; x++) {
			view->cells[n].x = x;
			view->cells[n].y = y;
			view->cells[n].material_id = PROTO_TERRAIN_PLAINS;
			n++;
		}
	}
	view->cell_count = n;
}

static void fill_origin(struct agent_observed *view, int ox, int oy, uint64_t generation)
{
	int y;
	int x;
	uint32_t n = 0;

	memset(view, 0, sizeof *view);
	view->have_window = 1;
	view->origin_x = ox;
	view->origin_y = oy;
	view->ruleset_id = 6;
	view->generation = generation;
	view->sim_tick = generation;
	view->world_version = 1;
	view->agent_version = 1;
	for (y = 0; y < 9; y++) {
		for (x = 0; x < 9; x++) {
			view->cells[n].x = ox + x;
			view->cells[n].y = oy + y;
			view->cells[n].material_id = PROTO_TERRAIN_PLAINS;
			n++;
		}
	}
	view->cell_count = n;
}

static void set_terrain(struct agent_observed *view, int x, int y, uint32_t terrain)
{
	uint32_t i;

	for (i = 0; i < view->cell_count; i++) {
		if (view->cells[i].x == x && view->cells[i].y == y)
			view->cells[i].material_id = terrain;
	}
}

static void put_object(struct agent_observed *view, uint64_t id, int x, int y, uint64_t who)
{
	struct proto_map_object *obj;

	obj = &view->objects[view->object_count++];
	memset(obj, 0, sizeof *obj);
	obj->object_id = id;
	obj->x = x;
	obj->y = y;
	obj->actor_id = who;
}

static int publish(const struct agent_observed *view, uint64_t generation)
{
	if (agent_view_bundle_begin(generation, 1) != 0)
		return -1;
	if (agent_view_bundle_snapshot(actor, view) != 0)
		return -1;
	return agent_view_bundle_commit();
}

static void expect_idle(const char *msg)
{
	struct agent_outbound item;
	const uint8_t *bytes = NULL;
	uint32_t nbytes = 0;
	const struct proto_action *acts = NULL;
	uint32_t nact = 1;

	expect(agent_command_flush() == 0, msg);
	expect(agent_command_pop(&item) == 0, msg);
	expect(agent_command_bundle(&bytes, &nbytes, &acts, &nact) == 0, msg);
}

static int ask(uint64_t target)
{
	return agent_command_capability_actor(actor, "move-to", "move-to", target, "tok");
}

int main(void)
{
	struct agent_observed view;
	struct agent_observed copied;
	struct proto_action step;
	struct agent_outbound item;
	const struct agent_ruleset *rules;
	const uint8_t *bytes = NULL;
	uint32_t nbytes = 0;
	const struct proto_action *acts = NULL;
	uint32_t nact = 0;
	int y;
	int rc;

	rules = agent_ruleset6_export();
	expect(rules != NULL && rules->next_step != NULL, "ruleset6 export");
	agent_ruleset_announce();
	agent_roster_reset(0);
	agent_command_reset_slot(0);
	expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, actor, unit_object) == 0, "admit");

	fill_window(&view, 1);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, hall, 8, 4, 0);
	view.objects[1].designation_id = 20;
	for (y = 0; y < 9; y++)
		put_object(&view, 100u + (uint64_t)y, 4, y, 0);
	expect(publish(&view, 1) == 0, "publish sealed");
	expect(agent_view_copy_actor(actor, &copied) == 0, "copy sealed");
	memset(&step, 0, sizeof step);
	expect(rules->next_step(&copied, 0, 4, 8, 4, &step) == 2, "window has no step");
	rc = ask(hall);
	expect(rc == 0, "sealed window queues");
	expect(agent_command_flush() == 0, "flush sealed");
	expect(agent_command_pop(&item) == 1 && item.commands == 1, "pop sealed");
	expect(agent_command_bundle(&bytes, &nbytes, &acts, &nact) == 1, "bundle sealed");
	expect(nact == 1 && acts != NULL && acts[0].actor_id == actor &&
	               acts[0].action_id == (uint16_t)PROTO_ACTION_CAPABILITY,
	       "bundle actor");

	agent_command_reset_slot(0);
	fill_window(&view, 2);
	put_object(&view, unit_object, 4, 4, actor);
	put_object(&view, hall, 5, 4, 0);
	expect(publish(&view, 2) == 0, "publish adjacent");
	expect(agent_view_copy_actor(actor, &copied) == 0, "copy adjacent");
	memset(&step, 0, sizeof step);
	expect(rules->next_step(&copied, 4, 4, 5, 4, &step) == 1, "already adjacent");
	expect(ask(hall) == 1, "adjacent sends nothing");
	expect_idle("adjacent bundle empty");

	agent_command_reset_slot(0);
	fill_window(&view, 3);
	put_object(&view, hall, 5, 4, 0);
	expect(publish(&view, 3) == 0, "publish no cell");
	expect(ask(hall) == 2, "missing actor cell");
	expect_idle("missing cell bundle empty");

	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 4);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	expect(publish(&view, 4) == 0, "publish other leaf");
	rc = agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok");
	expect(rc == 0, "other leaf queues a step");
	expect(agent_command_pop(&item) == 1, "pop other leaf");
	expect(item.commands == 0, "cardinal is not a bundle");
	expect(item.action.action_id == (uint16_t)PROTO_ACTION_A, "west across the seam");
	expect(item.action.actor_id == actor, "cardinal keeps the actor");
	expect(item.action.token_len == 3, "cardinal token");

	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 5);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	set_terrain(&view, -1, 4, PROTO_TERRAIN_WATER);
	expect(publish(&view, 5) == 0, "publish blocked west");
	rc = agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok");
	expect(rc == 0, "blocked west still steps");
	expect(agent_command_pop(&item) == 1, "pop blocked west");
	expect(item.commands == 0 && item.action.action_id == (uint16_t)PROTO_ACTION_W,
	       "north wins the tie");

	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 6);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	set_terrain(&view, 0, 5, PROTO_TERRAIN_WATER);
	set_terrain(&view, -1, 4, PROTO_TERRAIN_WATER);
	set_terrain(&view, 0, 3, PROTO_TERRAIN_WATER);
	set_terrain(&view, 1, 4, PROTO_TERRAIN_WATER);
	expect(publish(&view, 6) == 0, "publish no step");
	expect(agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok") == 2,
	       "no live step");
	expect_idle("no step bundle empty");

	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 7);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	put_object(&view, 88, -1, 4, 50);
	expect(publish(&view, 7) == 0, "publish occupied west");
	rc = agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok");
	expect(rc == 0, "occupied west sidesteps");
	expect(agent_command_pop(&item) == 1, "pop sidestep");
	expect(item.commands == 0 && item.action.action_id == (uint16_t)PROTO_ACTION_W,
	       "north sidestep");
	expect(item.action.actor_id == actor, "sidestep keeps the actor");

	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 8);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	put_object(&view, 88, -1, 4, 50);
	put_object(&view, 89, 0, 5, 51);
	put_object(&view, 90, 0, 3, 52);
	expect(publish(&view, 8) == 0, "publish packed edge");
	expect(agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok") == 2,
	       "packed edge sends nothing");
	expect_idle("packed edge bundle empty");

	if (fails != 0) {
		fprintf(stderr, "%d failed\n", fails);
		return 1;
	}
	printf("route_test ok\n");
	return 0;
}
