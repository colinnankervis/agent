/* Per-connection phase and the two readout aliens.
 * The cache is not a file. Lisp calls the aliens and does not
 * see which set was searched.
 */
#include "agent.h"
#include "belief.h"
#include "layer.h"

#include <pthread.h>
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
	int refresh;
};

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

int agent_belief_open(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;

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
	s->map = map;
	s->phase = PHASE_LOADING;
	s->refresh = 0;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	return 1;
}

void agent_belief_reset(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;

	if (s == NULL)
		return;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	s->map = NULL;
	s->phase = PHASE_UNKNOWN;
	s->refresh = 0;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	belief_cache_free(map);
}

void agent_belief_fail(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;

	if (s == NULL)
		return;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	s->map = NULL;
	s->phase = PHASE_FAILED;
	s->refresh = 0;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	belief_cache_free(map);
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

int agent_belief_image(int slot, const void *payload, uint32_t nbytes, int *first_ready)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;
	int rc;
	int first = 0;

	if (first_ready != NULL)
		*first_ready = 0;
	if (s == NULL)
		return -1;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	if (map == NULL || (s->phase != PHASE_LOADING && s->phase != PHASE_READY)) {
		pthread_mutex_unlock(&s->mu);
		return -1;
	}
	pthread_mutex_unlock(&s->mu);
	rc = belief_cache_image(map, payload, nbytes);
	if (rc < 0) {
		agent_belief_fail(slot);
		return -1;
	}
	if (rc == 1) {
		pthread_mutex_lock(&s->mu);
		if (s->map == map && s->phase == PHASE_LOADING) {
			s->phase = PHASE_READY;
			first = 1;
			pthread_cond_broadcast(&s->cv);
		}
		pthread_mutex_unlock(&s->mu);
		if (first_ready != NULL)
			*first_ready = first;
	}
	return rc;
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
	/* A different world_gen is rejected before any op is stored.
	 * Leave the cache so the caller can ask for a new image.
	 */
	if (payload != NULL && belief_cache_ready(map) &&
	    nbytes >= sizeof(struct proto_view_map_delta) + sizeof(struct proto_view6_window)) {
		struct proto_view_map_delta hdr;
		struct proto_view6_window win;

		memcpy(&hdr, payload, sizeof hdr);
		memcpy(&win, (const uint8_t *)payload + sizeof hdr, sizeof win);
		if (hdr.reserved == 0 && hdr.ruleset_id == 6u &&
		    (hdr.flags & (uint32_t)PROTO_VIEW_MORE) == 0 &&
		    win.reserved0 == 0 && win.reserved1 == 0 &&
		    win.world_gen == hdr.world_gen &&
		    hdr.world_gen != belief_cache_world_gen(map))
			return 2;
	}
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
	map = s->phase == PHASE_READY ? s->map : NULL;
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
	return rc == 0 ? 0 : -1;
}

int agent_belief_note_refresh(int slot)
{
	struct belief_slot *s = slot_of(slot);
	int armed;

	if (s == NULL)
		return 1;
	pthread_mutex_lock(&s->mu);
	armed = s->refresh == 0;
	if (armed)
		s->refresh = 1;
	pthread_mutex_unlock(&s->mu);
	return armed ? 0 : 1;
}

void agent_belief_clear_refresh(int slot)
{
	struct belief_slot *s = slot_of(slot);

	if (s == NULL)
		return;
	pthread_mutex_lock(&s->mu);
	s->refresh = 0;
	pthread_mutex_unlock(&s->mu);
}

int agent_belief_request(int slot, struct proto_view_map_request *req)
{
	struct belief_slot *s = slot_of(slot);
	struct belief_cache *map;

	if (s == NULL || req == NULL)
		return -1;
	pthread_mutex_lock(&s->mu);
	map = s->map;
	pthread_mutex_unlock(&s->mu);
	if (map == NULL || !belief_cache_ready(map))
		return -1;
	memset(req, 0, sizeof *req);
	req->world_gen = belief_cache_world_gen(map);
	req->watermark = belief_cache_watermark(map);
	req->have_base = 1;
	return 0;
}

int agent_belief_wait(int slot)
{
	struct belief_slot *s = slot_of(slot);
	struct timespec ts;
	int phase;

	if (s == NULL)
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += 30;
	pthread_mutex_lock(&s->mu);
	while (s->phase == PHASE_UNKNOWN || s->phase == PHASE_LOADING) {
		int rc = pthread_cond_timedwait(&s->cv, &s->mu, &ts);

		if (rc != 0)
			break;
	}
	phase = s->phase;
	pthread_mutex_unlock(&s->mu);
	if (phase == PHASE_CLEAR || phase == PHASE_READY)
		return 0;
	return -1;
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

int agent_belief_forget_slot(int slot, uint64_t object_id)
{
	struct belief_slot *s;

	agent_alien_slot_set(slot);
	s = slot_of(slot);
	if (s == NULL)
		return 0;
	pthread_mutex_lock(&s->mu);
	if (s->phase == PHASE_READY && s->map != NULL)
		belief_cache_forget(s->map, object_id);
	pthread_mutex_unlock(&s->mu);
	return 0;
}
