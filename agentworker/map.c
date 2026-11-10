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

struct view_slot {
    pthread_mutex_t mu;
    pthread_mutex_t acc_mu;
    struct agent_observed pub;
    uint8_t cells[4096];
    int32_t w;
    int32_t h;
    uint64_t gen;
    int have;
    uint64_t account;
};

static struct view_slot views[AGENT_SLOT_MAX];
static pthread_once_t views_once = PTHREAD_ONCE_INIT;

/* Per-actor affordances. The flat view list stays the earliest body.
   live is what think and the probe read. The socket thread fills stage
   and publish commits it with the generation. */
struct actor_affords {
    uint64_t actor_id;
    uint32_t count;
    struct agent_afford acts[PROTO_MAP5_AFFORD_ACTIONS];
};

struct afford_tab {
    int n;
    uint64_t cargo_account;
    struct actor_affords row[PROTO_MAP5_AFFORD_ACTORS];
};

static struct afford_tab afford_live[AGENT_SLOT_MAX];
static struct afford_tab afford_stage[AGENT_SLOT_MAX];
static int afford_stage_ready[AGENT_SLOT_MAX];

static void init_views(void);
static void refresh_actions(struct agent_observed *view);

static void afford_zero_unlocked(int slot) {
    memset(&afford_live[slot], 0, sizeof afford_live[slot]);
    memset(&afford_stage[slot], 0, sizeof afford_stage[slot]);
    afford_stage_ready[slot] = 0;
}

static void afford_reset_slot(int slot) {
    pthread_once(&views_once, init_views);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    pthread_mutex_lock(&views[slot].mu);
    afford_zero_unlocked(slot);
    pthread_mutex_unlock(&views[slot].mu);
}

static int tab_index(const struct afford_tab *tab, uint64_t actor_id) {
    int i;
    for (i = 0; i < tab->n; i++) {
        if (tab->row[i].actor_id == actor_id) {
            return i;
        }
    }
    return -1;
}

static int tab_create(struct afford_tab *tab, uint64_t actor_id) {
    int idx = tab_index(tab, actor_id);
    if (idx >= 0) {
        return idx;
    }
    if (tab->n >= (int)PROTO_MAP5_AFFORD_ACTORS) {
        return -1;
    }
    idx = tab->n++;
    memset(&tab->row[idx], 0, sizeof tab->row[idx]);
    tab->row[idx].actor_id = actor_id;
    return idx;
}

static void afford_begin(void) {
    int slot = agent_current_slot();
    memset(&afford_stage[slot], 0, sizeof afford_stage[slot]);
    afford_stage_ready[slot] = 0;
}

static void afford_note(uint64_t actor_id, const struct agent_afford *act) {
    int slot;
    int idx;
    struct actor_affords *row;
    if (actor_id == 0 || act == NULL) {
        return;
    }
    slot = agent_current_slot();
    idx = tab_create(&afford_stage[slot], actor_id);
    if (idx < 0) {
        return;
    }
    row = &afford_stage[slot].row[idx];
    if (row->count >= PROTO_MAP5_AFFORD_ACTIONS) {
        return;
    }
    row->acts[row->count++] = *act;
}

static void afford_cargo(uint64_t account) {
    int slot = agent_current_slot();
    afford_stage[slot].cargo_account = account;
}

void agent_afford_stage_ready(void) {
    afford_stage_ready[agent_current_slot()] = 1;
}

static void afford_on_death(int slot, uint64_t actor_id, int was_earliest) {
    struct afford_tab *tab;
    struct view_slot *view;
    int idx;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return;
    }
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    tab = &afford_live[slot];
    idx = tab_index(tab, actor_id);
    if (idx >= 0) {
        int tail = tab->n - idx - 1;
        if (tail > 0) {
            memmove(&tab->row[idx], &tab->row[idx + 1], (size_t)tail * sizeof tab->row[0]);
        }
        tab->n--;
        memset(&tab->row[tab->n], 0, sizeof tab->row[0]);
    }
    if (was_earliest && view->have) {
        uint64_t early = 0;
        int found = agent_roster_earliest(slot, &early);
        int row = -1;
        memset(view->pub.affords, 0, sizeof view->pub.affords);
        view->pub.afford_count = 0;
        if (found) {
            row = tab_index(tab, early);
        }
        if (row >= 0 && tab->row[row].count > 0) {
            uint32_t c = tab->row[row].count;
            if (c > PROTO_MAP5_AFFORD_ACTIONS) {
                c = PROTO_MAP5_AFFORD_ACTIONS;
            }
            memcpy(view->pub.affords, tab->row[row].acts, (size_t)c * sizeof view->pub.affords[0]);
            view->pub.afford_count = c;
        }
        refresh_actions(&view->pub);
    }
    pthread_mutex_unlock(&view->mu);
}

struct agent_roster {
    int n;
    uint64_t actor[AGENT_ROSTER_CAP];
    uint64_t object[AGENT_ROSTER_CAP];
};

static struct agent_roster rosters[AGENT_SLOT_MAX];
static pthread_mutex_t roster_mu = PTHREAD_MUTEX_INITIALIZER;

void agent_roster_reset(int slot) {
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    pthread_mutex_lock(&roster_mu);
    rosters[slot].n = 0;
    pthread_mutex_unlock(&roster_mu);
    afford_reset_slot(slot);
}

int agent_roster_apply(int slot, uint32_t op, uint64_t actor_id, uint64_t object_id) {
    struct agent_roster *r;
    int i;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || object_id == 0 || actor_id == 0) {
        return -1;
    }
    if (op != PROTO_ROSTER_BIRTH && op != PROTO_ROSTER_DEATH) {
        return -1;
    }
    pthread_mutex_lock(&roster_mu);
    r = &rosters[slot];
    for (i = 0; i < r->n; i++) {
        if (r->object[i] == object_id) {
            break;
        }
    }
    if (op == PROTO_ROSTER_DEATH) {
        int dropped = 0;
        int was_earliest = 0;
        uint64_t dropped_actor = 0;
        if (i < r->n) {
            int tail = r->n - i - 1;
            was_earliest = i == 0;
            dropped_actor = r->actor[i];
            dropped = 1;
            if (tail > 0) {
                memmove(&r->object[i], &r->object[i + 1], (size_t)tail * sizeof r->object[0]);
                memmove(&r->actor[i], &r->actor[i + 1], (size_t)tail * sizeof r->actor[0]);
            }
            r->n--;
        }
        pthread_mutex_unlock(&roster_mu);
        if (dropped) {
            afford_on_death(slot, dropped_actor, was_earliest);
        }
        return 0;
    }
    if (i < r->n) {
        r->actor[i] = actor_id;
        pthread_mutex_unlock(&roster_mu);
        return 0;
    }
    if (r->n >= AGENT_ROSTER_CAP) {
        pthread_mutex_unlock(&roster_mu);
        return 0;
    }
    r->object[r->n] = object_id;
    r->actor[r->n] = actor_id;
    r->n++;
    pthread_mutex_unlock(&roster_mu);
    return 0;
}

int agent_roster_has(int slot, uint64_t actor_id) {
    int i;
    int found = 0;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return 0;
    }
    pthread_mutex_lock(&roster_mu);
    for (i = 0; i < rosters[slot].n; i++) {
        if (rosters[slot].actor[i] == actor_id) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&roster_mu);
    return found;
}

int agent_roster_earliest(int slot, uint64_t *actor_id) {
    int found = 0;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || !actor_id) {
        return 0;
    }
    pthread_mutex_lock(&roster_mu);
    if (rosters[slot].n > 0) {
        *actor_id = rosters[slot].actor[0];
        found = 1;
    }
    pthread_mutex_unlock(&roster_mu);
    return found;
}

int agent_roster_self(const struct agent_observed *view, int32_t *x, int32_t *y,
                      uint64_t *actor_id) {
    uint64_t actors[AGENT_ROSTER_CAP];
    int n = 0;
    int slot;
    int k;
    uint32_t i;
    if (!view) {
        return 0;
    }
    slot = agent_current_slot();
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return 0;
    }
    pthread_mutex_lock(&roster_mu);
    n = rosters[slot].n;
    if (n > AGENT_ROSTER_CAP) {
        n = AGENT_ROSTER_CAP;
    }
    if (n > 0) {
        memcpy(actors, rosters[slot].actor, (size_t)n * sizeof actors[0]);
    }
    pthread_mutex_unlock(&roster_mu);
    for (k = 0; k < n; k++) {
        for (i = 0; i < view->object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
            if (view->objects[i].actor_id != actors[k]) {
                continue;
            }
            if (x) {
                *x = view->objects[i].x;
            }
            if (y) {
                *y = view->objects[i].y;
            }
            if (actor_id) {
                *actor_id = actors[k];
            }
            return 1;
        }
    }
    return 0;
}

static void init_views(void) {
    int i;
    for (i = 0; i < AGENT_SLOT_MAX; i++) {
        pthread_mutex_init(&views[i].mu, NULL);
        pthread_mutex_init(&views[i].acc_mu, NULL);
    }
}

static struct view_slot *view_now(void) {
    int slot = agent_current_slot();
    pthread_once(&views_once, init_views);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    return &views[slot];
}

#define map_mu (view_now()->mu)
#define account_mu (view_now()->acc_mu)
#define published (view_now()->pub)
#define grid (view_now()->cells)
#define grid_w (view_now()->w)
#define grid_h (view_now()->h)
#define published_gen (view_now()->gen)
#define have_view (view_now()->have)
#define session_account (view_now()->account)

void agent_ruleset_announce(void) {
    const struct agent_ruleset *rules = agent_ruleset5_export();
    if (!rules || rules->version != AGENT_RULESET_VERSION || !rules->name ||
        !rules->fits || !rules->read_tail || !rules->project || !rules->next_step ||
        !rules->fill_harvest || !rules->fill_deposit) {
        worker_note("ruleset export refused\n");
        exit(1);
    }
    offer[0] = rules;
    agent_ruleset5_on_afford_begin(afford_begin);
    agent_ruleset5_on_afford(afford_note);
    agent_ruleset5_on_cargo(afford_cargo);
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
    int slot = agent_current_slot();
    if (!view) {
        afford_stage_ready[slot] = 0;
        return -1;
    }
    rules = agent_ruleset_for(view->ruleset_id);
    if (!rules || rules->project(view, next, (int)sizeof next, &width, &height) != 0) {
        afford_stage_ready[slot] = 0;
        return -1;
    }
    if (width < 1 || height < 1 || (int64_t)width * (int64_t)height > 4096) {
        afford_stage_ready[slot] = 0;
        return -1;
    }
    pthread_mutex_lock(&map_mu);
    if (have_view && view->generation <= published_gen) {
        afford_stage_ready[slot] = 0;
        pthread_mutex_unlock(&map_mu);
        return 0;
    }
    published = *view;
    memcpy(grid, next, (size_t)width * (size_t)height);
    grid_w = width;
    grid_h = height;
    published_gen = view->generation;
    have_view = 1;
    if (afford_stage_ready[slot]) {
        afford_live[slot] = afford_stage[slot];
        afford_stage_ready[slot] = 0;
    }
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
    int found = 0;
    if (!x || !y || !actor_id || !carrying || !generation) {
        return 1;
    }
    pthread_mutex_lock(&map_mu);
    if (!have_view) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    found = agent_roster_self(&published, x, y, actor_id);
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

static uint32_t delta_name_pad(uint16_t len) {
    return (4u - ((uint32_t)len % 4u)) % 4u;
}

static int find_cell(const struct agent_observed *view, int32_t x, int32_t y) {
    uint32_t i;
    uint32_t n = view->cell_count;

    if (n > PROTO_VIEW_MAX_CELLS) {
        n = PROTO_VIEW_MAX_CELLS;
    }
    for (i = 0; i < n; i++) {
        if (view->cells[i].x == x && view->cells[i].y == y) {
            return (int)i;
        }
    }
    return -1;
}

static int find_object(const struct agent_observed *view, uint64_t object_id) {
    uint32_t i;
    uint32_t n = view->object_count;

    if (n > PROTO_VIEW_MAX_OBJECTS) {
        n = PROTO_VIEW_MAX_OBJECTS;
    }
    for (i = 0; i < n; i++) {
        if (view->objects[i].object_id == object_id) {
            return (int)i;
        }
    }
    return -1;
}

static void drop_slot(void *base, size_t stride, uint32_t index, uint32_t count);

static int afford_mutate(struct agent_afford *acts, uint32_t *count, uint32_t cap, uint16_t code,
                         uint16_t action_id, uint16_t target_count, const uint8_t *target_bytes) {
    int slot = -1;
    uint32_t n = *count;
    uint32_t i;

    if (n > cap) {
        n = cap;
    }
    for (i = 0; i < n; i++) {
        if (acts[i].action_id == action_id) {
            slot = (int)i;
            break;
        }
    }
    if (code == PROTO_DELTA_AFFORD_REMOVE) {
        if (slot < 0 || *count == 0) {
            return -1;
        }
        drop_slot(acts, sizeof acts[0], (uint32_t)slot, *count);
        (*count)--;
        return 0;
    }
    if (code == PROTO_DELTA_AFFORD_REPLACE) {
        if (slot < 0) {
            return -1;
        }
    } else if (slot >= 0 || *count >= cap) {
        return -1;
    } else {
        slot = (int)*count;
        (*count)++;
    }
    memset(&acts[slot], 0, sizeof acts[slot]);
    acts[slot].action_id = action_id;
    acts[slot].target_count = target_count;
    if (target_count != 0 && target_bytes != NULL) {
        memcpy(acts[slot].targets, target_bytes,
               (size_t)target_count * sizeof(struct proto_afford_target));
    }
    return 0;
}

static int afford_mutate_actor(struct afford_tab *tab, uint64_t actor_id, uint16_t code,
                               uint16_t action_id, uint16_t target_count,
                               const uint8_t *target_bytes) {
    int idx = tab_index(tab, actor_id);

    if (idx < 0) {
        if (code != PROTO_DELTA_AFFORD_ADD) {
            return -1;
        }
        idx = tab_create(tab, actor_id);
        if (idx < 0) {
            return -1;
        }
    }
    return afford_mutate(tab->row[idx].acts, &tab->row[idx].count, PROTO_MAP5_AFFORD_ACTIONS, code,
                         action_id, target_count, target_bytes);
}

static int find_cargo(const struct agent_observed *view, uint64_t object_id) {
    uint32_t i;
    uint32_t n = view->cargo_count;

    if (n > PROTO_MAP5_CARGO_CAP) {
        n = PROTO_MAP5_CARGO_CAP;
    }
    for (i = 0; i < n; i++) {
        if (view->cargo_id[i] == object_id) {
            return (int)i;
        }
    }
    return -1;
}

static void drop_slot(void *base, size_t stride, uint32_t index, uint32_t count) {
    uint8_t *bytes = base;

    if (index + 1u < count) {
        memmove(bytes + (size_t)index * stride, bytes + ((size_t)index + 1u) * stride,
                ((size_t)count - (size_t)index - 1u) * stride);
    }
    memset(bytes + ((size_t)count - 1u) * stride, 0, stride);
}

static int take_object_body(const uint8_t *body, uint32_t n, struct proto_map_object *obj) {
    uint16_t name_len;
    uint16_t reserved;

    if (n < sizeof *obj + 4u) {
        return -1;
    }
    memcpy(obj, body, sizeof *obj);
    memcpy(&name_len, body + sizeof *obj, sizeof name_len);
    memcpy(&reserved, body + sizeof *obj + sizeof name_len, sizeof reserved);
    if (reserved != 0 || name_len > PROTO_MAP5_NAME_MAX) {
        return -1;
    }
    if (n != (uint32_t)sizeof *obj + 4u + name_len + delta_name_pad(name_len)) {
        return -1;
    }
    return 0;
}

static int apply_one(struct agent_observed *view, struct afford_tab *tab, uint64_t account,
                     uint16_t code, const uint8_t *body, uint32_t n) {
    if (code == PROTO_DELTA_CELL_REPLACE || code == PROTO_DELTA_CELL_ADD) {
        struct proto_map_cell cell;
        int slot;

        if (n != sizeof cell) {
            return -1;
        }
        memcpy(&cell, body, sizeof cell);
        slot = find_cell(view, cell.x, cell.y);
        if (code == PROTO_DELTA_CELL_REPLACE) {
            if (slot < 0) {
                return -1;
            }
            view->cells[slot] = cell;
            return 0;
        }
        if (slot >= 0 || view->cell_count >= PROTO_VIEW_MAX_CELLS) {
            return -1;
        }
        view->cells[view->cell_count++] = cell;
        return 0;
    }
    if (code == PROTO_DELTA_CELL_REMOVE) {
        int32_t x;
        int32_t y;
        int slot;

        if (n != 8u) {
            return -1;
        }
        memcpy(&x, body, sizeof x);
        memcpy(&y, body + sizeof x, sizeof y);
        slot = find_cell(view, x, y);
        if (slot < 0 || view->cell_count == 0) {
            return -1;
        }
        drop_slot(view->cells, sizeof view->cells[0], (uint32_t)slot, view->cell_count);
        view->cell_count--;
        return 0;
    }
    if (code == PROTO_DELTA_OBJECT_REPLACE || code == PROTO_DELTA_OBJECT_ADD) {
        struct proto_map_object obj;
        int slot;

        if (take_object_body(body, n, &obj) != 0) {
            return -1;
        }
        slot = find_object(view, obj.object_id);
        if (code == PROTO_DELTA_OBJECT_REPLACE) {
            if (slot < 0) {
                return -1;
            }
            view->objects[slot] = obj;
            return 0;
        }
        if (slot >= 0 || view->object_count >= PROTO_VIEW_MAX_OBJECTS) {
            return -1;
        }
        view->objects[view->object_count++] = obj;
        return 0;
    }
    if (code == PROTO_DELTA_OBJECT_REMOVE) {
        uint64_t object_id;
        int slot;

        if (n != sizeof object_id) {
            return -1;
        }
        memcpy(&object_id, body, sizeof object_id);
        slot = find_object(view, object_id);
        if (slot < 0 || view->object_count == 0) {
            return -1;
        }
        drop_slot(view->objects, sizeof view->objects[0], (uint32_t)slot, view->object_count);
        view->object_count--;
        return 0;
    }
    if (code == PROTO_DELTA_AFFORD_REPLACE || code == PROTO_DELTA_AFFORD_ADD ||
        code == PROTO_DELTA_AFFORD_REMOVE) {
        uint64_t actor_id;
        uint16_t action_id;
        uint16_t target_count = 0;
        uint16_t reserved0 = 0;
        uint32_t reserved = 0;

        if (code == PROTO_DELTA_AFFORD_REMOVE) {
            if (n != 16u) {
                return -1;
            }
            memcpy(&actor_id, body, sizeof actor_id);
            memcpy(&action_id, body + 8, sizeof action_id);
            memcpy(&reserved0, body + 10, sizeof reserved0);
            memcpy(&reserved, body + 12, sizeof reserved);
            if (reserved0 != 0 || reserved != 0) {
                return -1;
            }
        } else {
            if (n < 16u) {
                return -1;
            }
            memcpy(&actor_id, body, sizeof actor_id);
            memcpy(&action_id, body + 8, sizeof action_id);
            memcpy(&target_count, body + 10, sizeof target_count);
            memcpy(&reserved, body + 12, sizeof reserved);
            if (reserved != 0 || target_count > PROTO_MAP5_AFFORD_TARGETS) {
                return -1;
            }
            if (n != 16u + (uint32_t)target_count * (uint32_t)sizeof(struct proto_afford_target)) {
                return -1;
            }
        }
        if (!agent_roster_has(agent_current_slot(), actor_id)) {
            return 0;
        }
        {
            int is_early = 0;
            uint64_t early = 0;
            const uint8_t *targets = NULL;

            if (code != PROTO_DELTA_AFFORD_REMOVE) {
                targets = body + 16;
            }
            if (agent_roster_earliest(agent_current_slot(), &early) && early == actor_id) {
                is_early = 1;
            }
            if (is_early &&
                afford_mutate(view->affords, &view->afford_count, PROTO_MAP5_AFFORD_ACTIONS, code,
                              action_id, target_count, targets) != 0) {
                return -1;
            }
            if (afford_mutate_actor(tab, actor_id, code, action_id, target_count, targets) != 0) {
                return -1;
            }
        }
        return 0;
    }
    if (code == PROTO_DELTA_CARGO_REPLACE || code == PROTO_DELTA_CARGO_ADD ||
        code == PROTO_DELTA_CARGO_REMOVE) {
        uint64_t account_id;
        uint64_t object_id;
        uint32_t designation = 0;
        int32_t quantity = 0;
        uint16_t name_len = 0;
        uint16_t reserved = 0;
        int slot;

        if (code == PROTO_DELTA_CARGO_REMOVE) {
            if (n != 16u) {
                return -1;
            }
            memcpy(&account_id, body, sizeof account_id);
            memcpy(&object_id, body + 8, sizeof object_id);
        } else {
            if (n < 28u) {
                return -1;
            }
            memcpy(&account_id, body, sizeof account_id);
            memcpy(&object_id, body + 8, sizeof object_id);
            memcpy(&designation, body + 16, sizeof designation);
            memcpy(&quantity, body + 20, sizeof quantity);
            memcpy(&name_len, body + 24, sizeof name_len);
            memcpy(&reserved, body + 26, sizeof reserved);
            if (reserved != 0 || name_len > PROTO_MAP5_NAME_MAX) {
                return -1;
            }
            if (n != 28u + name_len + delta_name_pad(name_len)) {
                return -1;
            }
            (void)quantity;
        }
        if (account_id != account && !agent_roster_has(agent_current_slot(), account_id)) {
            return 0;
        }
        slot = find_cargo(view, object_id);
        if (code == PROTO_DELTA_CARGO_REMOVE) {
            uint32_t cargo_n = view->cargo_count;

            if (slot < 0 || cargo_n == 0) {
                return -1;
            }
            drop_slot(view->cargo_id, sizeof view->cargo_id[0], (uint32_t)slot, cargo_n);
            drop_slot(view->cargo_kind, sizeof view->cargo_kind[0], (uint32_t)slot, cargo_n);
            view->cargo_count--;
            return 0;
        }
        if (code == PROTO_DELTA_CARGO_REPLACE) {
            if (slot < 0) {
                return -1;
            }
            view->cargo_kind[slot] = designation;
            return 0;
        }
        if (slot >= 0 || view->cargo_count >= PROTO_MAP5_CARGO_CAP) {
            return -1;
        }
        view->cargo_id[view->cargo_count] = object_id;
        view->cargo_kind[view->cargo_count] = designation;
        view->cargo_count++;
        return 0;
    }
    return -1;
}

/* The ACTIONS frame is sent only with a full snapshot. A delta
 * leaves that list stale unless it is rebuilt from the affordances
 * this apply just stored.
 */
static void refresh_actions(struct agent_observed *view) {
    uint16_t ids[PROTO_VIEW_MAX_ACTIONS];
    uint32_t n = 0;
    uint32_t i;
    uint32_t afford_n = view->afford_count;

    if (afford_n > PROTO_MAP5_AFFORD_ACTIONS) {
        afford_n = PROTO_MAP5_AFFORD_ACTIONS;
    }
    for (i = 0; i < afford_n; i++) {
        uint32_t j;
        uint16_t id = view->affords[i].action_id;
        int seen = 0;

        if (view->affords[i].target_count == 0) {
            continue;
        }
        for (j = 0; j < n; j++) {
            if (ids[j] == id) {
                seen = 1;
                break;
            }
        }
        if (seen || n >= PROTO_VIEW_MAX_ACTIONS) {
            continue;
        }
        ids[n++] = id;
    }
    memset(view->actions, 0, sizeof view->actions);
    if (n != 0) {
        memcpy(view->actions, ids, (size_t)n * sizeof ids[0]);
    }
    view->action_count = n;
}

int agent_view_apply_delta(const struct proto_view_delta *delta, const uint8_t *ops,
                           uint32_t op_bytes) {
    struct agent_observed scratch;
    struct afford_tab tab;
    uint64_t account;
    uint32_t off = 0;
    uint32_t i;
    int slot = agent_current_slot();

    if (!delta || (op_bytes != 0 && !ops)) {
        return 1;
    }
    if (op_bytes > PROTO_DELTA_MAX) {
        return 1;
    }
    account = agent_session_account();
    pthread_mutex_lock(&map_mu);
    if (!have_view || delta->base_world_version != published.world_version ||
        delta->generation <= published_gen || (delta->flags & PROTO_VIEW_MORE) != 0 ||
        delta->reserved != 0) {
        pthread_mutex_unlock(&map_mu);
        return 1;
    }
    scratch = published;
    tab = afford_live[slot];
    pthread_mutex_unlock(&map_mu);
    for (i = 0; i < delta->op_count; i++) {
        struct proto_delta_op op;

        if (off > op_bytes || sizeof op > op_bytes - off) {
            return 1;
        }
        memcpy(&op, ops + off, sizeof op);
        off += (uint32_t)sizeof op;
        if (op.reserved != 0 || op.nbytes > op_bytes - off) {
            return 1;
        }
        if (apply_one(&scratch, &tab, account, op.code, ops + off, op.nbytes) != 0) {
            return 1;
        }
        off += op.nbytes;
    }
    if (off != op_bytes) {
        return 1;
    }
    refresh_actions(&scratch);
    scratch.generation = delta->generation;
    scratch.sim_tick = delta->sim_tick;
    scratch.flags = delta->flags & ((uint32_t)PROTO_VIEW_PAUSED | (uint32_t)PROTO_VIEW_PAUSE_GM);
    scratch.world_version = delta->world_version;
    scratch.agent_version = delta->agent_version;
    afford_stage[slot] = tab;
    afford_stage_ready[slot] = 1;
    if (agent_view_publish(&scratch) != 0) {
        afford_stage_ready[slot] = 0;
        return 1;
    }
    return 0;
}

void agent_view_reset_slot(int slot) {
    struct view_slot *view;
    pthread_once(&views_once, init_views);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    memset(&view->pub, 0, sizeof view->pub);
    memset(view->cells, 0, sizeof view->cells);
    view->w = 0;
    view->h = 0;
    view->gen = 0;
    view->have = 0;
    afford_zero_unlocked(slot);
    pthread_mutex_unlock(&view->mu);
    pthread_mutex_lock(&view->acc_mu);
    view->account = 0;
    pthread_mutex_unlock(&view->acc_mu);
}

int agent_map_copy_slot(int slot, uint8_t *dst, int dst_len,
                        int32_t *width, int32_t *height,
                        uint32_t *generation) {
    agent_alien_slot_set(slot);
    return agent_map_copy(dst, dst_len, width, height, generation);
}

int agent_view_objects_slot(int slot, struct agent_object *dst, int cap,
                            int32_t *count, uint32_t *generation) {
    agent_alien_slot_set(slot);
    return agent_view_objects(dst, cap, count, generation);
}

int agent_roster_count_slot(int slot, int32_t *count) {
    if (count == NULL || slot < 0 || slot >= AGENT_SLOT_MAX) {
        return 1;
    }
    agent_alien_slot_set(slot);
    pthread_mutex_lock(&roster_mu);
    *count = rosters[slot].n;
    pthread_mutex_unlock(&roster_mu);
    return 0;
}

int agent_roster_at_slot(int slot, int32_t index, uint64_t *actor_id, uint64_t *object_id) {
    if (actor_id == NULL || object_id == NULL || slot < 0 || slot >= AGENT_SLOT_MAX || index < 0) {
        return 1;
    }
    agent_alien_slot_set(slot);
    pthread_mutex_lock(&roster_mu);
    if (index >= rosters[slot].n) {
        pthread_mutex_unlock(&roster_mu);
        return 1;
    }
    *actor_id = rosters[slot].actor[index];
    *object_id = rosters[slot].object[index];
    pthread_mutex_unlock(&roster_mu);
    return 0;
}

int agent_self_actor_slot(int slot, uint64_t actor_id, int32_t *x, int32_t *y, int32_t *carrying,
                          uint32_t *generation) {
    struct view_slot *view;
    uint32_t i;
    int found = 0;

    if (x == NULL || y == NULL || carrying == NULL || generation == NULL || slot < 0 ||
        slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return 1;
    }
    agent_alien_slot_set(slot);
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    if (!view->have) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    for (i = 0; i < view->pub.object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (view->pub.objects[i].actor_id != actor_id) {
            continue;
        }
        *x = view->pub.objects[i].x;
        *y = view->pub.objects[i].y;
        found = 1;
        break;
    }
    if (!found) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    if (actor_id == afford_live[slot].cargo_account && afford_live[slot].cargo_account != 0) {
        *carrying = view->pub.cargo_count > 0x7fffffffU ? 0x7fffffff : (int32_t)view->pub.cargo_count;
    } else {
        *carrying = 0;
    }
    *generation = (uint32_t)view->gen;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_afford_has(uint64_t actor, uint16_t action, uint64_t target) {
    struct afford_tab *tab;
    int slot;
    int i;
    int found = 0;

    pthread_once(&views_once, init_views);
    slot = agent_current_slot();
    pthread_mutex_lock(&views[slot].mu);
    tab = &afford_live[slot];
    for (i = 0; i < tab->n; i++) {
        uint32_t a;
        if (tab->row[i].actor_id != actor) {
            continue;
        }
        for (a = 0; a < tab->row[i].count && a < PROTO_MAP5_AFFORD_ACTIONS; a++) {
            uint16_t t;
            if (tab->row[i].acts[a].action_id != action) {
                continue;
            }
            for (t = 0; t < tab->row[i].acts[a].target_count && t < PROTO_MAP5_AFFORD_TARGETS; t++) {
                if (tab->row[i].acts[a].targets[t].entity_id == target) {
                    found = 1;
                }
            }
        }
    }
    pthread_mutex_unlock(&views[slot].mu);
    return found;
}

int agent_cargo_is(uint64_t actor_id) {
    int slot;
    int yes = 0;

    if (actor_id == 0) {
        return 0;
    }
    pthread_once(&views_once, init_views);
    slot = agent_current_slot();
    pthread_mutex_lock(&views[slot].mu);
    yes = afford_live[slot].cargo_account != 0 && afford_live[slot].cargo_account == actor_id;
    pthread_mutex_unlock(&views[slot].mu);
    return yes;
}

int agent_view_cargo_slot(int slot, uint64_t *object_ids, int cap,
                          int32_t *count, uint32_t *generation) {
    agent_alien_slot_set(slot);
    return agent_view_cargo(object_ids, cap, count, generation);
}

void agent_view_versions_slot(int slot, uint64_t *world_version, uint64_t *agent_version) {
    agent_alien_slot_set(slot);
    agent_view_versions(world_version, agent_version);
}

void agent_view_clock_slot(int slot, uint64_t *sim_tick, uint64_t *generation) {
    agent_alien_slot_set(slot);
    agent_view_clock(sim_tick, generation);
}
