/* Per-connection phase and the two readout aliens.
 * Each caste keeps one leaf directory. Lisp calls the aliens and
 * does not see which set was searched.
 */
#include "agent.h"
#include "belief.h"
#include "layer.h"
#include "log_line.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PHASE_UNKNOWN 0
#define PHASE_CLEAR 1
#define PHASE_LOADING 2
#define PHASE_READY 3
#define PHASE_FAILED 4

struct belief_slot {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int init;
	struct belief_cache *map;
	int phase;
	int admitted;
	int accepted;
};

/* The worker links login.c, which replaces this. Tests do not. */
__attribute__((weak)) int agent_gate_names(int slot, char *agent, size_t agent_n, char *caste,
					   size_t caste_n)
{
	(void)slot;
	(void)agent;
	(void)agent_n;
	(void)caste;
	(void)caste_n;
	return -1;
}

/* log.c replaces this in the worker. A test binary queues nothing. */
static int agent_log_unusable_stub(const char *text)
{
	(void)text;
	return 0;
}

int agent_log_error(const char *text) __attribute__((weak, alias("agent_log_unusable_stub")));

static char cache_root[PATH_MAX];

static struct belief_slot slots[AGENT_SLOT_MAX];
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void init_slots(void)
{
	pthread_condattr_t attr;
	int i;

	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	for (i = 0; i < AGENT_SLOT_MAX; i++) {
		pthread_mutex_init(&slots[i].mu, NULL);
		pthread_cond_init(&slots[i].cv, &attr);
		slots[i].init = 1;
		slots[i].phase = PHASE_UNKNOWN;
		slots[i].admitted = 0;
	}
	pthread_condattr_destroy(&attr);
}

static struct belief_slot *slot_of(int slot)
{
	pthread_once(&once, init_slots);
	if (slot < 0 || slot >= AGENT_SLOT_MAX)
		return NULL;
	return &slots[slot];
}

void agent_belief_cache_root(const char *root)
{
	if (root == NULL || root[0] == '\0') {
		cache_root[0] = '\0';
		return;
	}
	snprintf(cache_root, sizeof cache_root, "%s", root);
}

static void release_square(struct belief_slot *s, int phase)
{
	struct belief_cache *map;
	int accepted;

	pthread_mutex_lock(&s->mu);
	map = s->map;
	accepted = s->accepted;
	s->map = NULL;
	s->accepted = 0;
	s->phase = phase;
	s->admitted = 0;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	if (map != NULL && accepted)
		(void)belief_cache_store(map);
	belief_cache_free(map);
}

static void log_unusable(const char *path)
{
	char line[240];

	worker_note("belief map load failed\n");
	if (path != NULL && path[0] != '\0')
		snprintf(line, sizeof line, "map-cache unusable %s", path);
	else
		snprintf(line, sizeof line, "map-cache unusable");
	(void)agent_log_error(line);
}

int agent_belief_open(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;
	char agent[64];
	char caste[64];

	if (s == NULL)
		return -1;
	pthread_mutex_lock(&s->mu);
	if (s->phase == PHASE_LOADING || s->phase == PHASE_READY) {
		pthread_mutex_unlock(&s->mu);
		return 0;
	}
	if (s->phase == PHASE_CLEAR || s->phase == PHASE_FAILED) {
		pthread_mutex_unlock(&s->mu);
		return -1;
	}
	map = belief_cache_new();
	if (map == NULL) {
		s->phase = PHASE_FAILED;
		pthread_cond_broadcast(&s->cv);
		pthread_mutex_unlock(&s->mu);
		return -1;
	}
	if (agent_gate_names(slot, agent, sizeof agent, caste, sizeof caste) != 0 ||
	    belief_cache_prepare(map, cache_root[0] != '\0' ? cache_root : NULL, agent, caste) !=
		    0)
		goto unusable;
	s->map = map;
	s->accepted = 1;
	s->phase = PHASE_LOADING;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	return 1;
unusable:
	belief_cache_free(map);
	s->map = NULL;
	s->accepted = 0;
	s->phase = PHASE_FAILED;
	s->admitted = 0;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	log_unusable(NULL);
	return -2;
}

int agent_belief_open_grid(int slot, uint16_t leaves_wide, uint16_t side, uint16_t leaf_count,
			   uint16_t reserved, uint64_t world_gen, const uint8_t *name,
			   uint8_t name_len)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;
	char bad[PATH_MAX];
	int phase;
	int rc;

	if (s == NULL)
		return -1;
	pthread_mutex_lock(&s->mu);
	phase = s->phase;
	map = s->map;
	if (map != NULL)
		belief_cache_retain(map);
	pthread_mutex_unlock(&s->mu);
	if (phase == PHASE_CLEAR) {
		belief_cache_free(map);
		if (belief_cache_open_grid(NULL, leaves_wide, side, leaf_count, reserved, world_gen,
					   name, name_len, NULL, 0) != 0)
			return -1;
		return 0;
	}
	if (map == NULL || (phase != PHASE_LOADING && phase != PHASE_READY)) {
		belief_cache_free(map);
		return -1;
	}
	bad[0] = '\0';
	rc = belief_cache_open_grid(map, leaves_wide, side, leaf_count, reserved, world_gen, name,
				    name_len, bad, sizeof bad);
	belief_cache_free(map);
	if (rc == -2)
		log_unusable(bad[0] != '\0' ? bad : NULL);
	return rc;
}

void agent_belief_reset(int slot)
{
	struct belief_slot *s = slot_of(slot);

	if (s == NULL)
		return;
	release_square(s, PHASE_UNKNOWN);
}

void agent_belief_fail(int slot)
{
	struct belief_slot *s = slot_of(slot);

	if (s == NULL)
		return;
	release_square(s, PHASE_FAILED);
}

int agent_belief_flush(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;
	int rc;

	if (s == NULL)
		return 1;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	if (map == NULL || !s->accepted) {
		pthread_mutex_unlock(&s->mu);
		return 1;
	}
	belief_cache_retain(map);
	pthread_mutex_unlock(&s->mu);
	rc = belief_cache_store(map);
	belief_cache_free(map);
	return rc;
}

void agent_belief_saw_other(int slot)
{
	struct belief_slot *s = slot_of(slot);

	if (s == NULL)
		return;
	pthread_mutex_lock(&s->mu);
	if (s->phase == PHASE_UNKNOWN) {
		s->phase = PHASE_CLEAR;
		pthread_cond_broadcast(&s->cv);
	}
	pthread_mutex_unlock(&s->mu);
}

/* An empty roster has no 9×9. Think may start. The phase stays
 * loading until a real viewport is stored.
 */
int agent_belief_admit(int slot)
{
	struct belief_slot *s = slot_of(slot);
	int rc = 0;

	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->mu);
	if (s->phase == PHASE_LOADING && !s->admitted) {
		s->admitted = 1;
		pthread_cond_broadcast(&s->cv);
		rc = 2;
	}
	pthread_mutex_unlock(&s->mu);
	return rc;
}

int agent_belief_active(int slot)
{
	struct belief_slot *s = slot_of(slot);
	int active;

	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->mu);
	active = s->phase == PHASE_LOADING || s->phase == PHASE_READY;
	pthread_mutex_unlock(&s->mu);
	return active;
}

int agent_belief_take_map(int slot)
{
	struct belief_slot *s = slot_of(slot);
	int phase;

	if (s == NULL)
		return -1;
	pthread_mutex_lock(&s->mu);
	phase = s->phase;
	pthread_mutex_unlock(&s->mu);
	if (phase == PHASE_LOADING || phase == PHASE_READY)
		return 1;
	if (phase == PHASE_CLEAR)
		return 0;
	return -1;
}

int agent_belief_delta(int slot, const void *payload, uint32_t nbytes)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;
	int rc;

	if (s == NULL)
		return -1;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	pthread_mutex_unlock(&s->mu);
	if (map == NULL)
		return -1;
	rc = belief_cache_delta(map, payload, nbytes);
	if (rc < 0)
		agent_belief_fail(slot);
	return rc;
}

int agent_belief_ready(int slot)
{
	struct belief_slot *s = slot_of(slot);
	int ready;

	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->mu);
	ready = s->phase == PHASE_READY && s->map != NULL && belief_cache_ready(s->map);
	pthread_mutex_unlock(&s->mu);
	return ready;
}

int agent_belief_merge_observed(int slot, const struct agent_observed *view)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;
	struct proto_map6_cell cells[PROTO_VIEW6_CELLS];
	uint32_t i;
	uint32_t n;
	int rc;

	if (s == NULL || view == NULL)
		return 1;
	if (view->ruleset_id != 6u || !view->have_window ||
	    view->cell_count != (uint32_t)PROTO_VIEW6_CELLS)
		return 1;
	pthread_mutex_lock(&s->mu);
	if (s->phase != PHASE_LOADING && s->phase != PHASE_READY)
		map = NULL;
	else
		map = s->map;
	pthread_mutex_unlock(&s->mu);
	if (map == NULL || !belief_cache_ready(map))
		return 1;
	for (i = 0; i < (uint32_t)PROTO_VIEW6_CELLS; i++) {
		memset(&cells[i], 0, sizeof cells[i]);
		cells[i].x = view->cells[i].x;
		cells[i].y = view->cells[i].y;
		cells[i].terrain_id = view->cells[i].material_id;
		cells[i].flags = view->cells[i].flags;
		cells[i].watermark = view->cell_watermark[i];
	}
	n = view->object_count;
	if (n > PROTO_VIEW_MAX_OBJECTS)
		n = PROTO_VIEW_MAX_OBJECTS;
	rc = belief_cache_merge(map, view->origin_x, view->origin_y, view->world_gen, cells,
				(uint32_t)PROTO_VIEW6_CELLS, view->objects, n, NULL);
	if (rc < 0)
		return -1;
	pthread_mutex_lock(&s->mu);
	if (s->map != map) {
		pthread_mutex_unlock(&s->mu);
		return rc > 0 ? 1 : 0;
	}
	if (rc > 0) {
		int ready = s->phase == PHASE_READY;

		pthread_mutex_unlock(&s->mu);
		return ready ? 0 : 1;
	}
	if (s->phase == PHASE_LOADING) {
		s->phase = PHASE_READY;
		pthread_cond_broadcast(&s->cv);
		pthread_mutex_unlock(&s->mu);
		return 2;
	}
	pthread_mutex_unlock(&s->mu);
	return 0;
}

int agent_belief_wait(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct timespec ts;
	int phase;
	int admitted;

	if (s == NULL)
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += 30;
	pthread_mutex_lock(&s->mu);
	while ((s->phase == PHASE_UNKNOWN || s->phase == PHASE_LOADING) && !s->admitted) {
		int rc = pthread_cond_timedwait(&s->cv, &s->mu, &ts);

		if (rc != 0)
			break;
	}
	phase = s->phase;
	admitted = s->admitted;
	pthread_mutex_unlock(&s->mu);
	if (phase == PHASE_CLEAR || phase == PHASE_READY || admitted)
		return 0;
	return -1;
}

int agent_belief_locate(int slot, uint64_t object_id, int32_t *x, int32_t *y)
{
	struct belief_slot *s;
	struct belief_cache *map;
	int rc = 1;

	if (x == NULL || y == NULL)
		return 1;
	s = slot_of(slot);
	if (s == NULL)
		return 1;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	if (map != NULL)
		rc = belief_cache_locate(map, object_id, x, y);
	pthread_mutex_unlock(&s->mu);
	return rc;
}

int agent_belief_first_step(int slot, int32_t from_x, int32_t from_y, int32_t to_x, int32_t to_y,
			    uint64_t goal_id, uint64_t self_id, uint16_t *cardinal)
{
	struct belief_slot *s;
	struct belief_cache *map;
	int rc = 1;

	if (cardinal == NULL)
		return 1;
	s = slot_of(slot);
	if (s == NULL)
		return 1;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	if (map != NULL)
		rc = belief_cache_first_step(map, from_x, from_y, to_x, to_y, goal_id, self_id,
					     cardinal);
	pthread_mutex_unlock(&s->mu);
	return rc;
}

static int window_centered(const struct agent_observed *view, int32_t from_x, int32_t from_y)
{
	if (view->have_window == 0)
		return 0;
	return view->origin_x + (int32_t)PROTO_VIEW6_CENTER == from_x &&
	       view->origin_y + (int32_t)PROTO_VIEW6_CENTER == from_y;
}

static int object_xy(const struct agent_observed *view, uint64_t id, int32_t *x, int32_t *y)
{
	uint32_t i;
	uint32_t n = view->object_count;

	if (n > PROTO_VIEW_MAX_OBJECTS)
		n = PROTO_VIEW_MAX_OBJECTS;
	for (i = 0; i < n; i++) {
		if (view->objects[i].object_id != id)
			continue;
		*x = view->objects[i].x;
		*y = view->objects[i].y;
		return 1;
	}
	return 0;
}

/* Caller has released the belief mutex. View copy takes a different lock.
 * The cache chose id. Hand back that id's cell on the window centered on
 * from. A front wins over the published view. A centered window that
 * lacks id keeps the cache cell. */
static void reframe_window(int32_t from_x, int32_t from_y, uint64_t id, int32_t *x, int32_t *y)
{
	struct agent_observed view;
	int i;
	int saw = 0;

	for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
		if (agent_view_front_at(i, &view) != 0)
			continue;
		if (!window_centered(&view, from_x, from_y))
			continue;
		saw = 1;
		if (object_xy(&view, id, x, y))
			return;
	}
	if (saw)
		return;
	if (agent_view_copy(&view) != 0)
		return;
	if (!window_centered(&view, from_x, from_y))
		return;
	object_xy(&view, id, x, y);
}

static int search_view(uint32_t designation, int32_t from_x, int32_t from_y, uint32_t required,
		       uint64_t *object_id, int32_t *x, int32_t *y)
{
	struct agent_observed view;
	uint32_t i;
	int have = 0;
	uint64_t best_id = 0;
	int32_t best_x = 0;
	int32_t best_y = 0;
	int64_t best_d = 0;

	if (agent_view_copy(&view) != 0)
		return 1;
	for (i = 0; i < view.object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
		const struct proto_map_object *obj = &view.objects[i];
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
	if (!have)
		return 1;
	*object_id = best_id;
	*x = best_x;
	*y = best_y;
	return 0;
}

int agent_find_nearest(uint32_t designation, int32_t from_x, int32_t from_y, uint32_t required,
		       uint64_t *object_id, int32_t *x, int32_t *y)
{
	struct belief_slot *s;
	struct belief_cache *map = NULL;
	int slot;

	if (object_id == NULL || x == NULL || y == NULL)
		return 1;
	slot = agent_current_slot();
	s = slot_of(slot);
	if (s != NULL) {
		pthread_mutex_lock(&s->mu);
		if (s->phase == PHASE_READY && s->map != NULL)
			map = s->map;
		if (map != NULL) {
			int rc = belief_cache_nearest(map, designation, from_x, from_y, required,
						      object_id, x, y);

			pthread_mutex_unlock(&s->mu);
			if (rc == 0)
				reframe_window(from_x, from_y, *object_id, x, y);
			return rc == 0 ? 0 : 1;
		}
		pthread_mutex_unlock(&s->mu);
	}
	return search_view(designation, from_x, from_y, required, object_id, x, y);
}

int agent_acquire_target(uint32_t designation, uint64_t *object_id, int32_t *x, int32_t *y)
{
	int32_t sx = 0;
	int32_t sy = 0;
	int32_t carrying = 0;
	uint64_t actor = 0;
	uint32_t generation = 0;

	if (object_id == NULL || x == NULL || y == NULL)
		return 1;
	if (agent_self(&sx, &sy, &actor, &carrying, &generation) != 0)
		return 1;
	return agent_find_nearest(designation, sx, sy, 0, object_id, x, y);
}

int agent_find_nearest_slot(int slot, uint32_t designation, int32_t from_x, int32_t from_y,
			    uint32_t required, uint64_t *object_id, int32_t *x, int32_t *y)
{
	agent_alien_slot_set(slot);
	return agent_find_nearest(designation, from_x, from_y, required, object_id, x, y);
}

int agent_belief_set_pack(uint64_t object_id, uint32_t count, uint32_t cap,
			  const uint64_t *item_id, const uint32_t *item_kind,
			  const int32_t *item_qty)
{
	struct belief_slot *s;
	int rc = 1;

	s = slot_of(agent_current_slot());
	if (s == NULL)
		return 1;
	pthread_mutex_lock(&s->mu);
	if (s->map != NULL)
		rc = belief_cache_set_pack(s->map, object_id, count, cap, item_id, item_kind,
					   item_qty);
	pthread_mutex_unlock(&s->mu);
	return rc;
}

int agent_find_open_slot(int slot, uint32_t designation, int32_t from_x, int32_t from_y,
			 uint64_t *object_id, int32_t *x, int32_t *y)
{
	struct belief_slot *s;
	struct belief_cache *map = NULL;
	int rc;

	agent_alien_slot_set(slot);
	if (object_id == NULL || x == NULL || y == NULL)
		return 1;
	s = slot_of(agent_current_slot());
	if (s == NULL)
		return 1;
	pthread_mutex_lock(&s->mu);
	if (s->phase == PHASE_READY && s->map != NULL)
		map = s->map;
	if (map == NULL) {
		pthread_mutex_unlock(&s->mu);
		return 1;
	}
	rc = belief_cache_find_open(map, designation, from_x, from_y, object_id, x, y);
	pthread_mutex_unlock(&s->mu);
	if (rc == 0)
		reframe_window(from_x, from_y, *object_id, x, y);
	return rc == 0 ? 0 : 1;
}

int agent_belief_forget_slot(int slot, uint64_t object_id)
{
	struct belief_slot *s;

	agent_alien_slot_set(slot);
	s = slot_of(slot);
	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->mu);
	if (s->map != NULL)
		belief_cache_forget(s->map, object_id);
	pthread_mutex_unlock(&s->mu);
	return 0;
}

void agent_belief_axes(uint16_t *side, uint16_t *wide)
{
	struct belief_slot *s;
	struct belief_cache *map = NULL;

	s = slot_of(agent_current_slot());
	if (s != NULL) {
		pthread_mutex_lock(&s->mu);
		map = s->map;
		if (map != NULL)
			belief_cache_retain(map);
		pthread_mutex_unlock(&s->mu);
	}
	belief_cache_axes(map, side, wide);
	belief_cache_free(map);
}
