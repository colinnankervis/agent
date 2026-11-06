/* Double-buffered view. The socket thread fills a private observed
   record and calls agent_view_publish. The pool copies under map_mu.
   The ruleset offer lives here. The host does not link it. */
#include "agent.h"
#include "layer.h"
#include "log_line.h"
#include "ruleset5.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct agent_object) == 32, "agent object is 32 bytes");
_Static_assert(offsetof(struct agent_object, actor_id) == 24, "actor_id at 24");

static const struct agent_ruleset *offer[1];

static pthread_mutex_t map_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t account_mu = PTHREAD_MUTEX_INITIALIZER;
static struct agent_observed published;
static uint8_t grid[4096];
static int32_t grid_w;
static int32_t grid_h;
static uint64_t published_gen;
static int have_view;
static uint64_t session_account;

void agent_ruleset_announce(void) {
    const struct agent_ruleset *rules = agent_ruleset5_export();
    if (!rules || rules->version != AGENT_RULESET_VERSION || !rules->name ||
        !rules->fits || !rules->read_tail || !rules->project || !rules->next_step ||
        !rules->fill_harvest || !rules->fill_deposit) {
        worker_note("ruleset export refused\n");
        exit(1);
    }
    offer[0] = rules;
    worker_note("ruleset: %s abi %u\n", rules->name, rules->version);
}

const struct agent_ruleset *agent_ruleset_for(uint32_t id) {
    size_t i;
    for (i = 0; i < sizeof offer / sizeof offer[0]; i++) {
        const struct agent_ruleset *rules = offer[i];
        if (!rules || rules->id != id || rules->version != AGENT_RULESET_VERSION) {
            continue;
        }
        if (!rules->fits || !rules->read_tail || !rules->project || !rules->next_step ||
            !rules->fill_harvest || !rules->fill_deposit) {
            continue;
        }
        return rules;
    }
    return NULL;
}

void agent_session_set_account(uint64_t account) {
    pthread_mutex_lock(&account_mu);
    session_account = account;
    pthread_mutex_unlock(&account_mu);
}

uint64_t agent_session_account(void) {
    uint64_t account;
    pthread_mutex_lock(&account_mu);
    account = session_account;
    pthread_mutex_unlock(&account_mu);
    return account;
}

int agent_view_publish(const struct agent_observed *view) {
    const struct agent_ruleset *rules;
    uint8_t next[4096];
    int32_t width = 0;
    int32_t height = 0;
    if (!view) {
        return -1;
    }
    rules = agent_ruleset_for(view->ruleset_id);
    if (!rules || rules->project(view, next, (int)sizeof next, &width, &height) != 0) {
        return -1;
    }
    if (width < 1 || height < 1 || (int64_t)width * (int64_t)height > 4096) {
        return -1;
    }
    pthread_mutex_lock(&map_mu);
    if (have_view && view->generation <= published_gen) {
        pthread_mutex_unlock(&map_mu);
        return 0;
    }
    published = *view;
    memcpy(grid, next, (size_t)width * (size_t)height);
    grid_w = width;
    grid_h = height;
    published_gen = view->generation;
    have_view = 1;
    pthread_mutex_unlock(&map_mu);
    return 0;
}

int agent_view_copy(struct agent_observed *dst) {
    if (!dst) {
        return 1;
    }
    pthread_mutex_lock(&map_mu);
    if (!have_view) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    *dst = published;
    pthread_mutex_unlock(&map_mu);
    return 0;
}

/* Called under map_mu with a published view. Objects win over cargo. */
static int designation_of(uint64_t object_id, uint32_t *kind) {
    uint32_t i;
    uint32_t n;

    n = published.object_count;
    if (n > PROTO_VIEW_MAX_OBJECTS) {
        n = PROTO_VIEW_MAX_OBJECTS;
    }
    for (i = 0; i < n; i++) {
        if (published.objects[i].object_id != object_id) {
            continue;
        }
        if (published.objects[i].designation_id == 0) {
            return 0;
        }
        *kind = published.objects[i].designation_id;
        return 1;
    }
    n = published.cargo_count;
    if (n > PROTO_MAP5_CARGO_CAP) {
        n = PROTO_MAP5_CARGO_CAP;
    }
    for (i = 0; i < n; i++) {
        if (published.cargo_id[i] != object_id) {
            continue;
        }
        if (published.cargo_kind[i] == 0) {
            return 0;
        }
        *kind = published.cargo_kind[i];
        return 1;
    }
    return 0;
}

void agent_view_log_stamp(uint64_t *sim_tick, uint64_t *generation,
                          uint64_t object_id, int seek,
                          uint32_t *kind, int *have_kind,
                          uint64_t *world_version, uint64_t *agent_version,
                          int *have_versions) {
    uint64_t tick = 0;
    uint64_t gen = 0;
    uint64_t world = 0;
    uint64_t agent = 0;
    uint32_t found = 0;
    int have = 0;
    int have_ver = 0;

    pthread_mutex_lock(&map_mu);
    if (have_view) {
        tick = published.sim_tick;
        gen = published.generation;
        world = published.world_version;
        agent = published.agent_version;
        have_ver = 1;
        if (seek) {
            have = designation_of(object_id, &found);
        }
    }
    pthread_mutex_unlock(&map_mu);
    if (sim_tick) {
        *sim_tick = tick;
    }
    if (generation) {
        *generation = gen;
    }
    if (kind) {
        *kind = have ? found : 0;
    }
    if (have_kind) {
        *have_kind = have;
    }
    if (world_version) {
        *world_version = world;
    }
    if (agent_version) {
        *agent_version = agent;
    }
    if (have_versions) {
        *have_versions = have_ver;
    }
}

void agent_view_clock(uint64_t *sim_tick, uint64_t *generation) {
    agent_view_log_stamp(sim_tick, generation, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

void agent_view_versions(uint64_t *world_version, uint64_t *agent_version) {
    uint64_t world = 0;
    uint64_t agent = 0;

    pthread_mutex_lock(&map_mu);
    if (have_view) {
        world = published.world_version;
        agent = published.agent_version;
    }
    pthread_mutex_unlock(&map_mu);
    if (world_version) {
        *world_version = world;
    }
    if (agent_version) {
        *agent_version = agent;
    }
}

int agent_map_copy(uint8_t *dst, int dst_len, int32_t *width, int32_t *height,
                   uint32_t *generation) {
    int n;
    if (!dst || !width || !height || !generation || dst_len < 0) {
        return 1;
    }
    pthread_mutex_lock(&map_mu);
    if (!have_view || (uint32_t)published_gen == *generation) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    n = grid_w * grid_h;
    if (n < 1 || n > dst_len || n > 4096) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    memcpy(dst, grid, (size_t)n);
    *width = grid_w;
    *height = grid_h;
    *generation = (uint32_t)published_gen;
    pthread_mutex_unlock(&map_mu);
    return 0;
}

int agent_view_objects(struct agent_object *dst, int cap, int32_t *count,
                       uint32_t *generation) {
    uint32_t i;
    uint32_t n;
    uint8_t *raw;
    if (!dst || !count || !generation || cap < 0) {
        return 1;
    }
    pthread_mutex_lock(&map_mu);
    if (!have_view) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    n = published.object_count;
    if (n > (uint32_t)cap) {
        n = (uint32_t)cap;
    }
    if (n > PROTO_VIEW_MAX_OBJECTS) {
        n = PROTO_VIEW_MAX_OBJECTS;
    }
    raw = (uint8_t *)dst;
    for (i = 0; i < n; i++) {
        struct agent_object obj;
        memset(&obj, 0, sizeof obj);
        obj.object_id = published.objects[i].object_id;
        obj.x = published.objects[i].x;
        obj.y = published.objects[i].y;
        obj.designation_id = published.objects[i].designation_id;
        obj.actor_id = published.objects[i].actor_id;
        memcpy(raw + (size_t)i * sizeof obj, &obj, sizeof obj);
    }
    *count = (int32_t)n;
    *generation = (uint32_t)published_gen;
    pthread_mutex_unlock(&map_mu);
    return 0;
}

int agent_self(int32_t *x, int32_t *y, uint64_t *actor_id, int32_t *carrying,
               uint32_t *generation) {
    uint64_t account;
    uint32_t i;
    int found = 0;
    if (!x || !y || !actor_id || !carrying || !generation) {
        return 1;
    }
    account = agent_session_account();
    pthread_mutex_lock(&map_mu);
    if (!have_view) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    for (i = 0; i < published.object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (published.objects[i].actor_id != account) {
            continue;
        }
        *x = published.objects[i].x;
        *y = published.objects[i].y;
        *actor_id = published.objects[i].actor_id;
        found = 1;
        break;
    }
    if (!found) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    *carrying = published.cargo_count > 0x7fffffffU ? 0x7fffffff : (int32_t)published.cargo_count;
    *generation = (uint32_t)published_gen;
    pthread_mutex_unlock(&map_mu);
    return 0;
}

int agent_view_cargo(uint64_t *object_ids, int cap, int32_t *count, uint32_t *generation) {
    uint32_t n;
    if (!object_ids || !count || !generation || cap < 0) {
        return 1;
    }
    pthread_mutex_lock(&map_mu);
    if (!have_view) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    n = published.cargo_count;
    if (n > (uint32_t)cap) {
        n = (uint32_t)cap;
    }
    if (n > PROTO_MAP5_CARGO_CAP) {
        n = PROTO_MAP5_CARGO_CAP;
    }
    if (n > 0) {
        memcpy(object_ids, published.cargo_id, (size_t)n * sizeof *object_ids);
    }
    *count = (int32_t)n;
    *generation = (uint32_t)published_gen;
    pthread_mutex_unlock(&map_mu);
    return 0;
}
