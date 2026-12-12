/* Already adjacent on the torus returns 1 and sends nothing. A missing
   actor cell returns 2 and sends nothing. Any farther goal queues one
   cardinal from the cache search. It is sent only when it lands on
   live coast, plains, or forest with no body. A blocked window sends
   nothing. Fog in that window uses remembered terrain. */
#include "agent.h"
#include "belief.h"
#include "layer.h"
#include "ruleset6.h"

#include "map/map.h"
#include "queue/queue.h"

#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
static char route_agent[32];
static char route_caste[64];
static char route_root[] = "/tmp/routecacheXXXXXX";
static int route_case;

int agent_gate_names(int slot, char *agent, size_t agent_n, char *caste, size_t caste_n)
{
	if (slot != 0 || agent == NULL || caste == NULL || agent_n == 0 || caste_n == 0)
		return -1;
	if (route_agent[0] == '\0' || route_caste[0] == '\0')
		return -1;
	snprintf(agent, agent_n, "%s", route_agent);
	snprintf(caste, caste_n, "%s", route_caste);
	return 0;
}

static int rm_tree_cb(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)st;
	(void)ftw;
	if (type == FTW_DP)
		rmdir(path);
	else if (type != FTW_D)
		unlink(path);
	return 0;
}

static void rm_tree(const char *path)
{
	if (path == NULL || path[0] == '\0')
		return;
	nftw(path, rm_tree_cb, 8, FTW_DEPTH | FTW_PHYS);
}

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

/* Production stamps the published 9x9 before the think. Each case
 * opens a fresh cache so an earlier window cannot wall this one.
 */
static void fresh_cache(void)
{
	static const uint8_t store[] = {'r', 'o', 'o', 't'};
	char caste[32];

	route_case++;
	snprintf(caste, sizeof caste, "c%d", route_case);
	snprintf(route_agent, sizeof route_agent, "route");
	snprintf(route_caste, sizeof route_caste, "%s", caste);
	agent_belief_reset(0);
	agent_belief_cache_root(route_root);
	expect(agent_belief_open(0) == 1, "open route cache");
	expect(agent_belief_open_grid(0, 4, 200, 16, 0, 1, store, 4) == 0, "route grid");
}

static void stamp(struct agent_observed *view)
{
	int rc;

	view->world_gen = 1;
	rc = agent_belief_merge_observed(0, view);
	expect(rc == 0 || rc == 2, "stamp window");
}

static void expect_step_sent(uint16_t action, const char *msg)
{
	struct agent_outbound item;

	expect(agent_command_pop(&item) == 1 && item.commands == 0, msg);
	expect(item.action.action_id == action, msg);
	expect_idle(msg);
}

int main(void)
{
	struct agent_observed view;
	struct agent_observed copied;
	struct proto_action step;
	struct agent_outbound item;
	const struct agent_ruleset *rules;
	char cache_dir[] = "/tmp/routemapXXXXXX";
	int y;
	int rc;

	rules = agent_ruleset6_export();
	expect(rules != NULL && rules->next_step != NULL, "ruleset6 export");
	agent_ruleset_announce();
	agent_roster_reset(0);
	agent_command_reset_slot(0);
	expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, actor, unit_object) == 0, "admit");
	if (mkdtemp(route_root) == NULL)
		expect(0, "route cache root");

	fill_window(&view, 1);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, hall, 8, 4, 0);
	view.objects[1].designation_id = 20;
	for (y = 0; y < 9; y++)
		put_object(&view, 100u + (uint64_t)y, 4, y, 0);
	fresh_cache();
	expect(publish(&view, 1) == 0, "publish sealed");
	stamp(&view);
	expect(agent_view_copy_actor(actor, &copied) == 0, "copy sealed");
	memset(&step, 0, sizeof step);
	expect(rules->next_step(&copied, 0, 4, 8, 4, &step) == 2, "window has no step");
	rc = ask(hall);
	expect(rc == 0, "sealed window queues");
	expect_step_sent((uint16_t)PROTO_ACTION_S, "sealed steps south");

	agent_command_reset_slot(0);
	fill_window(&view, 2);
	put_object(&view, unit_object, 4, 4, actor);
	put_object(&view, hall, 5, 4, 0);
	fresh_cache();
	expect(publish(&view, 2) == 0, "publish adjacent");
	stamp(&view);
	expect(agent_view_copy_actor(actor, &copied) == 0, "copy adjacent");
	memset(&step, 0, sizeof step);
	expect(rules->next_step(&copied, 4, 4, 5, 4, &step) == 1, "already adjacent");
	expect(ask(hall) == 1, "adjacent sends nothing");
	expect_idle("adjacent bundle empty");

	agent_command_reset_slot(0);
	fill_window(&view, 3);
	put_object(&view, hall, 5, 4, 0);
	fresh_cache();
	expect(publish(&view, 3) == 0, "publish no cell");
	stamp(&view);
	expect(ask(hall) == 2, "missing actor cell");
	expect_idle("missing cell bundle empty");

	/* Torus chebyshev is 4. Plain distance is not what the worker uses. */
	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 4);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	fresh_cache();
	expect(publish(&view, 4) == 0, "publish far goal");
	stamp(&view);
	rc = agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok");
	expect(rc == 0, "far goal queues");
	expect(agent_command_pop(&item) == 1 && item.commands == 0, "pop far");
	expect(item.action.action_id == (uint16_t)PROTO_ACTION_A, "far goal steps west");
	expect(item.action.actor_id == actor, "far goal actor");
	expect(item.action.target_id == 0, "far goal names no entity");
	expect(item.action.token_len == 3 && memcmp(item.action.resume_token, "tok", 3) == 0,
	       "far goal token");
	expect_idle("far goal has no second command");

	/* Plain Chebyshev of these cells is 795. Torus dx is 1. */
	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 5);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 799, 4, 0);
	fresh_cache();
	expect(publish(&view, 5) == 0, "publish torus neighbor");
	stamp(&view);
	expect(agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok") == 1,
	       "torus neighbor sends nothing");
	expect_idle("torus neighbor bundle empty");

	/* Every neighbor is water. Nothing is sent and the id stays. */
	agent_command_reset_slot(0);
	fill_origin(&view, -4, 0, 6);
	put_object(&view, unit_object, 0, 4, actor);
	put_object(&view, goal, 796, 4, 0);
	set_terrain(&view, 0, 5, PROTO_TERRAIN_WATER);
	set_terrain(&view, -1, 4, PROTO_TERRAIN_WATER);
	set_terrain(&view, 0, 3, PROTO_TERRAIN_WATER);
	set_terrain(&view, 1, 4, PROTO_TERRAIN_WATER);
	fresh_cache();
	expect(publish(&view, 6) == 0, "publish blocked window");
	stamp(&view);
	rc = agent_command_capability_actor(actor, "move-to", "move-to", goal, "tok");
	expect(rc == 2, "blocked window sends nothing");
	expect_idle("blocked bundle empty");

	/* The published window does not hold the deer. The cache does. */
	agent_command_reset_slot(0);
	snprintf(route_agent, sizeof route_agent, "route");
	snprintf(route_caste, sizeof route_caste, "walk-1");
	if (mkdtemp(cache_dir) == NULL) {
		expect(0, "cache root");
	} else {
		const uint64_t remembered = 88;
		static const uint8_t store[] = {'r', 'o', 'o', 't'};

		agent_belief_reset(0);
		agent_belief_cache_root(cache_dir);
		expect(agent_belief_open(0) == 1, "open cache");
		expect(agent_belief_open_grid(0, 4, 200, 16, 0, 1, store, 4) == 0, "route grid");
		fill_origin(&view, 792, 0, 7);
		view.world_gen = 1;
		/* 794 sits in the remembered window and outside the actor
		 * window, including after the edge wrap. Stamping the
		 * actor window keeps her.
		 */
		put_object(&view, remembered, 794, 4, 0);
		expect(agent_belief_merge_observed(0, &view) == 2, "remember the deer");
		fill_origin(&view, -4, 0, 8);
		put_object(&view, unit_object, 0, 4, actor);
		expect(publish(&view, 8) == 0, "publish without the deer");
		stamp(&view);
		rc = agent_command_capability_actor(actor, "move-to", "move-to", remembered, "tok");
		expect(rc == 0, "remembered deer queues");
		expect(agent_command_pop(&item) == 1 && item.commands == 0, "pop remembered");
		expect(item.action.action_id == (uint16_t)PROTO_ACTION_A, "remembered deer steps west");
		expect(item.action.actor_id == actor, "remembered deer actor");
		expect(item.action.target_id == 0, "remembered deer names no entity");
		expect(item.action.token_len == 3 && memcmp(item.action.resume_token, "tok", 3) == 0,
		       "remembered deer token");
		agent_belief_reset(0);
		agent_command_reset_slot(0);
		snprintf(route_caste, sizeof route_caste, "walk-2");
		{
			static const uint8_t wide_name[] = {'w', 'i', 'd', 'e'};
			const uint64_t far = 910;

			expect(agent_belief_open(0) == 1, "open wide cache");
			expect(agent_belief_open_grid(0, 8, 200, 64, 0, 1, wide_name, 4) == 0,
			       "wide grid");
			fill_origin(&view, 896, 0, 9);
			view.world_gen = 1;
			put_object(&view, far, 900, 4, 0);
			expect(agent_belief_merge_observed(0, &view) == 2, "remember the far goal");
			fill_origin(&view, -4, 0, 10);
			put_object(&view, unit_object, 0, 4, actor);
			expect(publish(&view, 10) == 0, "publish short arc");
			stamp(&view);
			rc = agent_command_capability_actor(actor, "move-to", "move-to", far, "tok");
			expect(rc == 0, "short arc queues");
			expect(agent_command_pop(&item) == 1 && item.commands == 0, "pop short arc");
			expect(item.action.action_id == (uint16_t)PROTO_ACTION_A, "short arc steps west");
		}
		agent_belief_reset(0);
		rm_tree(cache_dir);
	}

	/* East is blocked by a body. Right of an east heading is south. */
	agent_command_reset_slot(0);
	fill_window(&view, 11);
	put_object(&view, unit_object, 4, 4, actor);
	put_object(&view, 50, 5, 4, 0);
	put_object(&view, hall, 8, 4, 0);
	fresh_cache();
	expect(publish(&view, 11) == 0, "publish facing");
	stamp(&view);
	expect(ask(hall) == 0, "facing queues");
	expect_step_sent((uint16_t)PROTO_ACTION_S, "facing keeps right");

	/* East is open, banned for the next think, then free again. */
	agent_command_reset_slot(0);
	fill_window(&view, 12);
	put_object(&view, unit_object, 4, 4, actor);
	put_object(&view, hall, 7, 4, 0);
	fresh_cache();
	expect(publish(&view, 12) == 0, "publish open east");
	stamp(&view);
	expect(ask(hall) == 0, "open east queues");
	expect_step_sent((uint16_t)PROTO_ACTION_D, "open east steps east");
	agent_steer_reject(0, actor, (uint16_t)PROTO_ACTION_D);
	expect(ask(hall) == 0, "banned east queues");
	expect_step_sent((uint16_t)PROTO_ACTION_S, "banned east steps south");
	expect(ask(hall) == 0, "ban lifts queues");
	expect_step_sent((uint16_t)PROTO_ACTION_D, "next think steps east");

	/* The window has no route. The eighth think steps into the one open cell. */
	agent_command_reset_slot(0);
	fill_window(&view, 14);
	for (y = 0; y < 9; y++) {
		int x;

		for (x = 0; x < 9; x++)
			set_terrain(&view, x, y, PROTO_TERRAIN_WATER);
	}
	set_terrain(&view, 4, 4, PROTO_TERRAIN_PLAINS);
	set_terrain(&view, 3, 4, PROTO_TERRAIN_PLAINS);
	set_terrain(&view, 6, 4, PROTO_TERRAIN_PLAINS);
	put_object(&view, unit_object, 4, 4, actor);
	put_object(&view, hall, 6, 4, 0);
	fresh_cache();
	expect(publish(&view, 14) == 0, "publish stall box");
	stamp(&view);
	for (y = 1; y <= 7; y++) {
		char msg[32];

		snprintf(msg, sizeof msg, "stall %d", y);
		expect(ask(hall) == 2, msg);
	}
	expect(ask(hall) == 0, "stall escape");
	expect_step_sent((uint16_t)PROTO_ACTION_A, "escape steps west");
	expect(ask(hall) == 2, "stall restarts");

	/* Stamped water sits ahead of the greedy east step. The cache steps south. */
	{
		char lake_dir[] = "/tmp/routelakeXXXXXX";

		if (mkdtemp(lake_dir) == NULL) {
			expect(0, "lake cache root");
		} else {
			static const uint8_t lake_name[] = {'l', 'a', 'k', 'e'};
			const uint64_t lake_goal = 940;
			int x;

			agent_command_reset_slot(0);
			agent_belief_reset(0);
			snprintf(route_agent, sizeof route_agent, "route");
			snprintf(route_caste, sizeof route_caste, "walk-3");
			agent_belief_cache_root(lake_dir);
			expect(agent_belief_open(0) == 1, "open lake cache");
			expect(agent_belief_open_grid(0, 4, 200, 16, 0, 1, lake_name, 4) == 0, "lake grid");
			fill_origin(&view, 12, 10, 15);
			view.world_gen = 1;
			for (y = 10; y <= 16; y++) {
				for (x = 12; x <= 16; x++)
					set_terrain(&view, x, y, PROTO_TERRAIN_WATER);
			}
			put_object(&view, lake_goal, 18, 14, 0);
			expect(agent_belief_merge_observed(0, &view) == 2, "remember the lake");
			fill_origin(&view, 6, 6, 20);
			put_object(&view, unit_object, 10, 10, actor);
			expect(publish(&view, 20) == 0, "publish lake shore");
			stamp(&view);
			expect(ask(lake_goal) == 0, "lake queues");
			expect_step_sent((uint16_t)PROTO_ACTION_S, "lake steps south");
			agent_belief_reset(0);
			rm_tree(lake_dir);
		}
	}

	/* The goal sits behind fog. Unseen cells are open, so the step
	 * lands on the last live plains toward her.
	 */
	agent_command_reset_slot(0);
	fill_window(&view, 21);
	put_object(&view, unit_object, 4, 4, actor);
	put_object(&view, hall, 4, 8, 0);
	for (y = 6; y <= 8; y++) {
		int x;

		for (x = 0; x < 9; x++)
			set_terrain(&view, x, y, 0);
	}
	fresh_cache();
	expect(publish(&view, 21) == 0, "publish unseen fog");
	stamp(&view);
	expect(ask(hall) == 0, "unseen fog queues");
	expect_step_sent((uint16_t)PROTO_ACTION_W, "unseen fog steps north");

	/* The same fog covers plains the cache already stored. Step onto
	 * the live forest. Do not step onto a fog cell.
	 */
	{
		char fog_dir[] = "/tmp/routefogXXXXXX";

		if (mkdtemp(fog_dir) == NULL) {
			expect(0, "fog cache root");
		} else {
			static const uint8_t fog_name[] = {'f', 'o', 'g', '1'};
			const uint64_t fog_goal = 960;
			int x;

			agent_command_reset_slot(0);
			agent_belief_reset(0);
			snprintf(route_agent, sizeof route_agent, "route");
			snprintf(route_caste, sizeof route_caste, "walk-4");
			agent_belief_cache_root(fog_dir);
			expect(agent_belief_open(0) == 1, "open fog cache");
			expect(agent_belief_open_grid(0, 4, 200, 16, 0, 1, fog_name, 4) == 0,
			       "fog grid");
			fill_window(&view, 22);
			view.world_gen = 1;
			put_object(&view, fog_goal, 4, 8, 0);
			expect(agent_belief_merge_observed(0, &view) == 2, "remember the fog goal");
			fill_window(&view, 23);
			put_object(&view, unit_object, 4, 4, actor);
			set_terrain(&view, 4, 5, PROTO_TERRAIN_FOREST);
			for (y = 6; y <= 8; y++) {
				for (x = 0; x < 9; x++)
					set_terrain(&view, x, y, 0);
			}
			expect(publish(&view, 23) == 0, "publish fog over plains");
			stamp(&view);
			expect(ask(fog_goal) == 0, "fogged goal queues");
			expect_step_sent((uint16_t)PROTO_ACTION_W, "fogged goal steps north");
			agent_belief_reset(0);
			rm_tree(fog_dir);
		}
	}

	rm_tree(route_root);
	if (fails != 0) {
		fprintf(stderr, "%d failed\n", fails);
		return 1;
	}
	printf("route_test ok\n");
	return 0;
}
