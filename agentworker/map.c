/* Double-buffered view. The socket thread fills a private observed
   record and calls agent_view_publish. The pool copies under map_mu.
   The ruleset offer lives here. The host does not link it. */
#include "agent.h"
#include "layer.h"
#include "log_line.h"
#include "ruleset6.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct agent_object) == 32, "agent object is 32 bytes");
_Static_assert(offsetof(struct agent_object, actor_id) == 24, "actor_id at 24");

static const struct agent_ruleset *offer[1];

struct body_buf {
    uint64_t actor_id;
    struct agent_observed front;
    struct agent_observed back;
    int have_front;
    int back_on;
};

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
    struct body_buf body[PROTO_ACTOR_CAP];
    int bundle_open;
    int bundle_fail;
    uint32_t bundle_count;
    uint32_t bundle_got;
    uint64_t bundle_gen;
};

static struct view_slot views[AGENT_SLOT_MAX];
static pthread_once_t views_once = PTHREAD_ONCE_INIT;

/* Per-actor affordances. The flat view list stays the earliest body.
   live is what think and the probe read. The socket thread fills stage
   and publish commits it with the generation. */
/* cargo_count is this actor's pack. The flat list stays the earliest
   body. A snapshot fills only that row. Other rows learn from later
   deltas and are cleared by the next full snapshot. */
struct actor_affords {
    uint64_t actor_id;
    uint32_t count;
    struct agent_afford acts[PROTO_MAP6_AFFORD_ACTIONS];
    uint32_t cargo_count;
    uint64_t cargo_id[PROTO_MAP6_CARGO_CAP];
    uint32_t cargo_kind[PROTO_MAP6_CARGO_CAP];
};

struct afford_tab {
    int n;
    uint64_t cargo_account;
    struct actor_affords row[PROTO_MAP6_AFFORD_ACTORS];
};

static struct afford_tab afford_live[AGENT_SLOT_MAX];
static struct afford_tab afford_stage[AGENT_SLOT_MAX];
static int afford_stage_ready[AGENT_SLOT_MAX];

static void init_views(void);
static void refresh_actions(struct agent_observed *view);
static void body_clear_actor(int slot, uint64_t actor_id);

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
    if (tab->n >= (int)PROTO_MAP6_AFFORD_ACTORS) {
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
    if (row->count >= PROTO_MAP6_AFFORD_ACTIONS) {
        return;
    }
    row->acts[row->count++] = *act;
}

static void afford_cargo(uint64_t account) {
    int slot = agent_current_slot();
    afford_stage[slot].cargo_account = account;
}

static void note_container(uint64_t object_id, uint32_t count, uint32_t cap,
                           const uint64_t *item_id, const uint32_t *item_kind,
                           const int32_t *item_qty) {
    (void)agent_belief_set_pack(object_id, count, cap, item_id, item_kind, item_qty);
}

/* The snapshot's one frame is on the view. Copy it onto that actor's
   row without clearing the other rows. */
static void stage_cargo_from_view(int slot, const struct agent_observed *view) {
    struct afford_tab *tab = &afford_stage[slot];
    struct actor_affords *row;
    uint32_t n;
    int idx;
    if (tab->cargo_account == 0 || view == NULL) {
        return;
    }
    idx = tab_create(tab, tab->cargo_account);
    if (idx < 0) {
        return;
    }
    row = &tab->row[idx];
    n = view->cargo_count;
    if (n > PROTO_MAP6_CARGO_CAP) {
        n = PROTO_MAP6_CARGO_CAP;
    }
    memset(row->cargo_id, 0, sizeof row->cargo_id);
    memset(row->cargo_kind, 0, sizeof row->cargo_kind);
    if (n != 0) {
        memcpy(row->cargo_id, view->cargo_id, (size_t)n * sizeof row->cargo_id[0]);
        memcpy(row->cargo_kind, view->cargo_kind, (size_t)n * sizeof row->cargo_kind[0]);
    }
    row->cargo_count = n;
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
    body_clear_actor(slot, actor_id);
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
            if (c > PROTO_MAP6_AFFORD_ACTIONS) {
                c = PROTO_MAP6_AFFORD_ACTIONS;
            }
            memcpy(view->pub.affords, tab->row[row].acts, (size_t)c * sizeof view->pub.affords[0]);
            view->pub.afford_count = c;
        }
        refresh_actions(&view->pub);
        memset(view->pub.cargo_id, 0, sizeof view->pub.cargo_id);
        memset(view->pub.cargo_kind, 0, sizeof view->pub.cargo_kind);
        view->pub.cargo_count = 0;
        tab->cargo_account = 0;
        if (found) {
            uint32_t n;
            tab->cargo_account = early;
            if (row >= 0) {
                n = tab->row[row].cargo_count;
                if (n > PROTO_MAP6_CARGO_CAP) {
                    n = PROTO_MAP6_CARGO_CAP;
                }
                if (n != 0) {
                    memcpy(view->pub.cargo_id, tab->row[row].cargo_id,
                           (size_t)n * sizeof view->pub.cargo_id[0]);
                    memcpy(view->pub.cargo_kind, tab->row[row].cargo_kind,
                           (size_t)n * sizeof view->pub.cargo_kind[0]);
                }
                view->pub.cargo_count = n;
            }
        }
    }
    pthread_mutex_unlock(&view->mu);
}

struct agent_roster {
    int n;
    uint64_t actor[PROTO_ACTOR_CAP];
    uint64_t object[PROTO_ACTOR_CAP];
};

static struct agent_roster rosters[AGENT_SLOT_MAX];
static pthread_mutex_t roster_mu = PTHREAD_MUTEX_INITIALIZER;

static void body_bind(int slot, int index, uint64_t actor_id) {
    struct body_buf *body;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || index < 0 || index >= (int)PROTO_ACTOR_CAP) {
        return;
    }
    pthread_once(&views_once, init_views);
    pthread_mutex_lock(&views[slot].mu);
    body = &views[slot].body[index];
    if (body->actor_id != actor_id) {
        memset(body, 0, sizeof *body);
        body->actor_id = actor_id;
    }
    pthread_mutex_unlock(&views[slot].mu);
}

static void body_clear_actor(int slot, uint64_t actor_id) {
    int i;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return;
    }
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        struct body_buf *body = &views[slot].body[i];
        if (body->actor_id != actor_id) {
            continue;
        }
        memset(body, 0, sizeof *body);
    }
}

void agent_roster_reset(int slot) {
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    pthread_mutex_lock(&roster_mu);
    memset(&rosters[slot], 0, sizeof rosters[slot]);
    pthread_mutex_unlock(&roster_mu);
    afford_reset_slot(slot);
}

int agent_roster_apply(int slot, uint32_t op, uint64_t actor_id, uint64_t object_id) {
    struct agent_roster *r;
    int i;
    int found = -1;
    int lowest = -1;
    int free_i = -1;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || object_id == 0 || actor_id == 0) {
        return -1;
    }
    if (op != PROTO_ROSTER_BIRTH && op != PROTO_ROSTER_DEATH) {
        return -1;
    }
    pthread_mutex_lock(&roster_mu);
    r = &rosters[slot];
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (r->actor[i] == 0 && r->object[i] == 0) {
            if (free_i < 0) {
                free_i = i;
            }
            continue;
        }
        if (lowest < 0) {
            lowest = i;
        }
        if (r->object[i] == object_id || r->actor[i] == actor_id) {
            found = i;
        }
    }
    if (op == PROTO_ROSTER_DEATH) {
        int dropped = 0;
        int was_earliest = 0;
        uint64_t dropped_actor = 0;
        if (found >= 0) {
            was_earliest = found == lowest;
            dropped_actor = r->actor[found];
            dropped = 1;
            r->actor[found] = 0;
            r->object[found] = 0;
            if (r->n > 0) {
                r->n--;
            }
        }
        pthread_mutex_unlock(&roster_mu);
        if (dropped) {
            afford_on_death(slot, dropped_actor, was_earliest);
            agent_steer_forget(slot, dropped_actor);
        }
        return 0;
    }
    if (found >= 0) {
        r->actor[found] = actor_id;
        r->object[found] = object_id;
        pthread_mutex_unlock(&roster_mu);
        body_bind(slot, found, actor_id);
        return 0;
    }
    if (free_i < 0) {
        pthread_mutex_unlock(&roster_mu);
        return 0;
    }
    r->actor[free_i] = actor_id;
    r->object[free_i] = object_id;
    r->n++;
    pthread_mutex_unlock(&roster_mu);
    body_bind(slot, free_i, actor_id);
    return 0;
}

int agent_roster_object(int slot, uint64_t actor_id, uint64_t *object_id) {
    int i;
    if (object_id == NULL || slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return 0;
    }
    pthread_mutex_lock(&roster_mu);
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (rosters[slot].actor[i] != actor_id) {
            continue;
        }
        if (rosters[slot].object[i] == 0) {
            pthread_mutex_unlock(&roster_mu);
            return 0;
        }
        *object_id = rosters[slot].object[i];
        pthread_mutex_unlock(&roster_mu);
        return 1;
    }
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
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (rosters[slot].actor[i] == actor_id) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&roster_mu);
    return found;
}

int agent_roster_earliest(int slot, uint64_t *actor_id) {
    int i;
    int found = 0;
    if (slot < 0 || slot >= AGENT_SLOT_MAX || !actor_id) {
        return 0;
    }
    pthread_mutex_lock(&roster_mu);
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (rosters[slot].actor[i] == 0) {
            continue;
        }
        *actor_id = rosters[slot].actor[i];
        found = 1;
        break;
    }
    pthread_mutex_unlock(&roster_mu);
    return found;
}

int agent_roster_self(const struct agent_observed *view, int32_t *x, int32_t *y,
                      uint64_t *actor_id) {
    uint64_t actors[PROTO_ACTOR_CAP];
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
    memcpy(actors, rosters[slot].actor, sizeof actors);
    pthread_mutex_unlock(&roster_mu);
    for (k = 0; k < (int)PROTO_ACTOR_CAP; k++) {
        if (actors[k] == 0) {
            continue;
        }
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

static int rules_ok(const struct agent_ruleset *rules) {
    return rules && rules->version == AGENT_RULESET_VERSION && rules->name &&
           rules->fits && rules->read_tail && rules->project && rules->next_step &&
           rules->fill_harvest && rules->fill_deposit;
}

void agent_ruleset_announce(void) {
    const struct agent_ruleset *rules6 = agent_ruleset6_export();
    if (!rules_ok(rules6)) {
        worker_note("ruleset export refused\n");
        exit(1);
    }
    offer[0] = rules6;
    agent_ruleset6_on_afford_begin(afford_begin);
    agent_ruleset6_on_afford(afford_note);
    agent_ruleset6_on_cargo(afford_cargo);
    agent_ruleset6_on_container(note_container);
    worker_note("ruleset: %s abi %u\n", rules6->name, rules6->version);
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

/* Each admitted body's front keeps that body's afford row and cargo.
   The published record stays the lowest body's flat lists. */
static void mirror_bodies_unlocked(int slot) {
    int i;
    int early = -1;

    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (views[slot].body[i].actor_id != 0) {
            early = i;
            break;
        }
    }
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        struct body_buf *body = &views[slot].body[i];
        int idx;
        if (body->actor_id == 0) {
            continue;
        }
        body->front = views[slot].pub;
        body->have_front = 1;
        idx = tab_index(&afford_live[slot], body->actor_id);
        if (idx >= 0) {
            struct actor_affords *row = &afford_live[slot].row[idx];
            uint32_t c = row->count;
            uint32_t n = row->cargo_count;
            if (c > PROTO_MAP6_AFFORD_ACTIONS) {
                c = PROTO_MAP6_AFFORD_ACTIONS;
            }
            if (n > PROTO_MAP6_CARGO_CAP) {
                n = PROTO_MAP6_CARGO_CAP;
            }
            memset(body->front.affords, 0, sizeof body->front.affords);
            memset(body->front.cargo_id, 0, sizeof body->front.cargo_id);
            memset(body->front.cargo_kind, 0, sizeof body->front.cargo_kind);
            if (c != 0) {
                memcpy(body->front.affords, row->acts, (size_t)c * sizeof row->acts[0]);
            }
            body->front.afford_count = c;
            if (n != 0) {
                memcpy(body->front.cargo_id, row->cargo_id, (size_t)n * sizeof row->cargo_id[0]);
                memcpy(body->front.cargo_kind, row->cargo_kind, (size_t)n * sizeof row->cargo_kind[0]);
            }
            body->front.cargo_count = n;
        } else if (i != early) {
            memset(body->front.affords, 0, sizeof body->front.affords);
            body->front.afford_count = 0;
            memset(body->front.cargo_id, 0, sizeof body->front.cargo_id);
            memset(body->front.cargo_kind, 0, sizeof body->front.cargo_kind);
            body->front.cargo_count = 0;
        }
        refresh_actions(&body->front);
    }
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
        stage_cargo_from_view(slot, view);
        afford_live[slot] = afford_stage[slot];
        afford_stage_ready[slot] = 0;
    }
    mirror_bodies_unlocked(slot);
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
    if (n > PROTO_MAP6_CARGO_CAP) {
        n = PROTO_MAP6_CARGO_CAP;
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
    if (n > PROTO_MAP6_CARGO_CAP) {
        n = PROTO_MAP6_CARGO_CAP;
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
    return afford_mutate(tab->row[idx].acts, &tab->row[idx].count, PROTO_MAP6_AFFORD_ACTIONS, code,
                         action_id, target_count, target_bytes);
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
    if (reserved != 0 || name_len > PROTO_MAP6_NAME_MAX) {
        return -1;
    }
    if (n != (uint32_t)sizeof *obj + 4u + name_len + delta_name_pad(name_len)) {
        return -1;
    }
    return 0;
}

static int cargo_apply_lists(uint64_t *ids, uint32_t *kinds, uint32_t *count, uint16_t code,
                            uint64_t object_id, uint32_t designation) {
    uint32_t n = *count;
    uint32_t i;
    int slot = -1;

    if (n > PROTO_MAP6_CARGO_CAP) {
        n = PROTO_MAP6_CARGO_CAP;
    }
    for (i = 0; i < n; i++) {
        if (ids[i] == object_id) {
            slot = (int)i;
            break;
        }
    }
    if (code == PROTO_DELTA_CARGO_REMOVE) {
        if (slot < 0 || *count == 0) {
            return -1;
        }
        drop_slot(ids, sizeof ids[0], (uint32_t)slot, *count);
        drop_slot(kinds, sizeof kinds[0], (uint32_t)slot, *count);
        (*count)--;
        return 0;
    }
    if (code == PROTO_DELTA_CARGO_REPLACE) {
        if (slot < 0) {
            return -1;
        }
        kinds[slot] = designation;
        return 0;
    }
    if (slot >= 0 || *count >= PROTO_MAP6_CARGO_CAP) {
        return -1;
    }
    ids[*count] = object_id;
    kinds[*count] = designation;
    (*count)++;
    return 0;
}

static int apply_one(struct agent_observed *view, struct afford_tab *tab, uint64_t account,
                     uint16_t code, const uint8_t *body, uint32_t n, uint64_t only_actor) {
    if (code == PROTO_DELTA_CELL_REPLACE || code == PROTO_DELTA_CELL_ADD) {
        struct proto_map_cell cell;
        uint64_t wm = 0;
        int slot;
        int map6 = view->ruleset_id == 6u;

        memset(&cell, 0, sizeof cell);
        if (map6) {
            struct proto_map6_cell raw;

            if (n != sizeof raw) {
                return -1;
            }
            memcpy(&raw, body, sizeof raw);
            cell.x = raw.x;
            cell.y = raw.y;
            cell.material_id = raw.terrain_id;
            cell.flags = raw.flags;
            wm = raw.watermark;
        } else if (n != sizeof cell) {
            return -1;
        } else {
            memcpy(&cell, body, sizeof cell);
        }
        slot = find_cell(view, cell.x, cell.y);
        if (code == PROTO_DELTA_CELL_REPLACE) {
            if (slot < 0) {
                return -1;
            }
            view->cells[slot] = cell;
            if (map6) {
                view->cell_watermark[slot] = wm;
            }
            return 0;
        }
        if (slot >= 0 || view->cell_count >= PROTO_VIEW_MAX_CELLS) {
            return -1;
        }
        view->cell_watermark[view->cell_count] = wm;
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
        if (view->ruleset_id == 6u) {
            drop_slot(view->cell_watermark, sizeof view->cell_watermark[0], (uint32_t)slot,
                      view->cell_count);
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
        if (code == PROTO_DELTA_OBJECT_REPLACE && slot >= 0) {
            view->objects[slot] = obj;
            return 0;
        }
        if (code == PROTO_DELTA_OBJECT_REPLACE && view->ruleset_id != 6u) {
            return -1;
        }
        /* Ruleset 6 replace of an id this window does not have is
           the body stepping back into view. */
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
        if (slot < 0) {
            if (view->ruleset_id == 6u) {
                return 0;
            }
            return -1;
        }
        if (view->object_count == 0) {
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
            if (reserved != 0 || target_count > PROTO_MAP6_AFFORD_TARGETS) {
                return -1;
            }
            if (n != 16u + (uint32_t)target_count * (uint32_t)sizeof(struct proto_afford_target)) {
                return -1;
            }
        }
        if (only_actor != 0) {
            if (actor_id != only_actor) {
                return 0;
            }
            if (afford_mutate(view->affords, &view->afford_count, PROTO_MAP6_AFFORD_ACTIONS, code,
                              action_id, target_count, code == PROTO_DELTA_AFFORD_REMOVE ? NULL : body + 16) !=
                0) {
                return -1;
            }
            return 0;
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
                afford_mutate(view->affords, &view->afford_count, PROTO_MAP6_AFFORD_ACTIONS, code,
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
            if (reserved != 0 || name_len > PROTO_MAP6_NAME_MAX) {
                return -1;
            }
            if (n != 28u + name_len + delta_name_pad(name_len)) {
                return -1;
            }
            (void)quantity;
        }
        /* The flat list belongs to cargo_account. With none stored yet,
           the session account is that owner, so a direct publish can be
           tested. A roster actor who is not the owner updates only its
           row. Anyone else is skipped. A remove the row does not hold
           fails the delta, including a missing row.
           only_actor writes this body's own lists and no other row.
         */
        if (only_actor != 0) {
            if (account_id != only_actor) {
                return 0;
            }
            if (cargo_apply_lists(view->cargo_id, view->cargo_kind, &view->cargo_count, code,
                                  object_id, designation) != 0) {
                return -1;
            }
            return 0;
        }
        {
            int owns_flat = 0;
            int idx;
            struct actor_affords *row;

            if (tab->cargo_account != 0 && account_id == tab->cargo_account) {
                owns_flat = 1;
            } else if (tab->cargo_account == 0 && account != 0 && account_id == account) {
                owns_flat = 1;
            } else if (!agent_roster_has(agent_current_slot(), account_id)) {
                return 0;
            }
            if (code == PROTO_DELTA_CARGO_ADD) {
                idx = tab_create(tab, account_id);
                if (idx < 0) {
                    return -1;
                }
            } else {
                idx = tab_index(tab, account_id);
                if (idx < 0) {
                    return -1;
                }
            }
            row = &tab->row[idx];
            if (cargo_apply_lists(row->cargo_id, row->cargo_kind, &row->cargo_count, code,
                                  object_id, designation) != 0) {
                return -1;
            }
            if (owns_flat &&
                cargo_apply_lists(view->cargo_id, view->cargo_kind, &view->cargo_count, code,
                                  object_id, designation) != 0) {
                return -1;
            }
        }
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

    if (afford_n > PROTO_MAP6_AFFORD_ACTIONS) {
        afford_n = PROTO_MAP6_AFFORD_ACTIONS;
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

static uint32_t delta_op_limit(uint32_t ruleset_id) {
    if (ruleset_id == 6u) {
        return PROTO_DELTA_MAX + (uint32_t)sizeof(struct proto_view6_window);
    }
    return PROTO_DELTA_MAX;
}

/* 0 the ops now start at the first op. 1 the window does not match. */
static int strip_view6(const struct agent_observed *view, const struct proto_view_delta *delta,
                       const uint8_t **ops, uint32_t *op_bytes) {
    struct proto_view6_window win;
    if (delta->ruleset_id != 6u) {
        return 0;
    }
    if (*ops == NULL || *op_bytes < sizeof win) {
        return 1;
    }
    memcpy(&win, *ops, sizeof win);
    if (win.reserved0 != 0 || win.reserved1 != 0 || !view->have_window ||
        win.origin_x != view->origin_x || win.origin_y != view->origin_y ||
        win.world_gen != view->world_gen || delta->ruleset_id != view->ruleset_id) {
        return 1;
    }
    *ops += sizeof win;
    *op_bytes -= (uint32_t)sizeof win;
    return 0;
}

/* A cargo op whose account is not this body's pack is a container.
 * The first REPLACE clears that pack. Later object_id 0 rows add nothing.
 */
static int container_account(const struct afford_tab *tab, uint64_t session, uint64_t account_id) {
    if (tab->cargo_account != 0 && account_id == tab->cargo_account) {
        return 0;
    }
    if (tab->cargo_account == 0 && session != 0 && account_id == session) {
        return 0;
    }
    if (agent_roster_has(agent_current_slot(), account_id)) {
        return 0;
    }
    return 1;
}

static void remember_container_cargo(const uint8_t *ops, uint32_t op_bytes, uint32_t op_count,
                                     uint64_t session, const struct afford_tab *tab) {
    struct cargo_row {
        uint64_t account;
        uint32_t count;
        uint64_t item_id[PROTO_MAP6_CARGO_CAP];
        uint32_t item_kind[PROTO_MAP6_CARGO_CAP];
        int32_t item_qty[PROTO_MAP6_CARGO_CAP];
    } rows[32];
    uint32_t nrows = 0;
    uint32_t off = 0;
    uint32_t i;

    memset(rows, 0, sizeof rows);
    for (i = 0; i < op_count; i++) {
        struct proto_delta_op op;
        uint64_t account_id;
        uint64_t object_id;
        uint32_t kind = 0;
        int32_t qty = 0;
        uint16_t reserved;
        uint32_t r;
        struct cargo_row *row = NULL;

        if (off > op_bytes || sizeof op > op_bytes - off) {
            return;
        }
        memcpy(&op, ops + off, sizeof op);
        off += (uint32_t)sizeof op;
        if (op.nbytes > op_bytes - off) {
            return;
        }
        if (op.code != (uint16_t)PROTO_DELTA_CARGO_REPLACE) {
            off += op.nbytes;
            continue;
        }
        if (op.nbytes < 28u) {
            return;
        }
        memcpy(&account_id, ops + off, sizeof account_id);
        memcpy(&object_id, ops + off + 8, sizeof object_id);
        memcpy(&kind, ops + off + 16, sizeof kind);
        memcpy(&qty, ops + off + 20, sizeof qty);
        memcpy(&reserved, ops + off + 26, sizeof reserved);
        off += op.nbytes;
        if (reserved != 0 || !container_account(tab, session, account_id)) {
            continue;
        }
        for (r = 0; r < nrows; r++) {
            if (rows[r].account == account_id) {
                row = &rows[r];
                break;
            }
        }
        if (row == NULL) {
            if (nrows >= (uint32_t)(sizeof rows / sizeof rows[0])) {
                continue;
            }
            row = &rows[nrows++];
            row->account = account_id;
        }
        if (object_id == 0 || row->count >= PROTO_MAP6_CARGO_CAP) {
            continue;
        }
        row->item_id[row->count] = object_id;
        row->item_kind[row->count] = kind;
        row->item_qty[row->count] = qty;
        row->count++;
    }
    for (i = 0; i < nrows; i++) {
        (void)agent_belief_set_pack(rows[i].account, rows[i].count, PROTO_MAP6_CARGO_CAP,
                                    rows[i].count == 0 ? NULL : rows[i].item_id,
                                    rows[i].count == 0 ? NULL : rows[i].item_kind,
                                    rows[i].count == 0 ? NULL : rows[i].item_qty);
    }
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
    if (op_bytes > delta_op_limit(delta->ruleset_id)) {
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
    if (strip_view6(&scratch, delta, &ops, &op_bytes) != 0) {
        return 1;
    }
    {
        const uint8_t *cargo_ops = ops;
        uint32_t cargo_bytes = op_bytes;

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
        if (apply_one(&scratch, &tab, account, op.code, ops + off, op.nbytes, 0) != 0) {
            return 1;
        }
        off += op.nbytes;
    }
        if (off != op_bytes) {
            return 1;
        }
        remember_container_cargo(cargo_ops, cargo_bytes, delta->op_count, account, &tab);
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
    memset(view->body, 0, sizeof view->body);
    view->bundle_open = 0;
    view->bundle_fail = 0;
    view->bundle_count = 0;
    view->bundle_got = 0;
    view->bundle_gen = 0;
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
    if (index >= (int)PROTO_ACTOR_CAP || rosters[slot].actor[index] == 0) {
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
    for (i = 0; i < PROTO_ACTOR_CAP; i++) {
        struct body_buf *body = &view->body[i];
        uint32_t o;
        if (body->actor_id != actor_id || !body->have_front) {
            continue;
        }
        for (o = 0; o < body->front.object_count && o < PROTO_VIEW_MAX_OBJECTS; o++) {
            if (body->front.objects[o].actor_id != actor_id) {
                continue;
            }
            *x = body->front.objects[o].x;
            *y = body->front.objects[o].y;
            *carrying = body->front.cargo_count > 0x7fffffffU ? 0x7fffffff
                                                              : (int32_t)body->front.cargo_count;
            *generation = (uint32_t)body->front.generation;
            pthread_mutex_unlock(&view->mu);
            return 0;
        }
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
    {
        int idx = tab_index(&afford_live[slot], actor_id);
        uint32_t n = 0;

        if (idx >= 0) {
            n = afford_live[slot].row[idx].cargo_count;
        }
        *carrying = n > 0x7fffffffU ? 0x7fffffff : (int32_t)n;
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
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        struct body_buf *body = &views[slot].body[i];
        uint32_t a;
        if (body->actor_id != actor || !body->have_front) {
            continue;
        }
        for (a = 0; a < body->front.afford_count && a < PROTO_MAP6_AFFORD_ACTIONS; a++) {
            uint16_t t;
            if (body->front.affords[a].action_id != action) {
                continue;
            }
            for (t = 0; t < body->front.affords[a].target_count && t < PROTO_MAP6_AFFORD_TARGETS; t++) {
                if (body->front.affords[a].targets[t].entity_id == target) {
                    found = 1;
                }
            }
        }
        pthread_mutex_unlock(&views[slot].mu);
        return found;
    }
    tab = &afford_live[slot];
    for (i = 0; i < tab->n; i++) {
        uint32_t a;
        if (tab->row[i].actor_id != actor) {
            continue;
        }
        for (a = 0; a < tab->row[i].count && a < PROTO_MAP6_AFFORD_ACTIONS; a++) {
            uint16_t t;
            if (tab->row[i].acts[a].action_id != action) {
                continue;
            }
            for (t = 0; t < tab->row[i].acts[a].target_count && t < PROTO_MAP6_AFFORD_TARGETS; t++) {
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
    int idx;
    int yes = 0;

    if (actor_id == 0) {
        return 0;
    }
    pthread_once(&views_once, init_views);
    slot = agent_current_slot();
    pthread_mutex_lock(&views[slot].mu);
    for (idx = 0; idx < (int)PROTO_ACTOR_CAP; idx++) {
        struct body_buf *body = &views[slot].body[idx];
        if (body->actor_id != actor_id || !body->have_front) {
            continue;
        }
        yes = body->front.cargo_count > 0;
        pthread_mutex_unlock(&views[slot].mu);
        return yes;
    }
    idx = tab_index(&afford_live[slot], actor_id);
    yes = idx >= 0 && afford_live[slot].row[idx].cargo_count > 0;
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

static int body_index_unlocked(const struct view_slot *view, uint64_t actor_id) {
    int i;
    if (actor_id == 0) {
        return -1;
    }
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (view->body[i].actor_id == actor_id) {
            return i;
        }
    }
    return -1;
}

static void bundle_clear_backs(struct view_slot *view) {
    int i;
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        view->body[i].back_on = 0;
    }
    view->bundle_open = 0;
    view->bundle_fail = 0;
    view->bundle_got = 0;
}

static int project_into(struct view_slot *view, const struct agent_observed *src) {
    const struct agent_ruleset *rules;
    uint8_t next[4096];
    int32_t width = 0;
    int32_t height = 0;

    rules = agent_ruleset_for(src->ruleset_id);
    if (!rules || rules->project(src, next, (int)sizeof next, &width, &height) != 0) {
        return -1;
    }
    if (width < 1 || height < 1 || (int64_t)width * (int64_t)height > 4096) {
        return -1;
    }
    memcpy(view->cells, next, (size_t)width * (size_t)height);
    view->w = width;
    view->h = height;
    return 0;
}

int agent_view_bundle_begin(uint64_t generation, uint32_t count) {
    struct view_slot *view;
    int slot = agent_current_slot();

    if (count > PROTO_ACTOR_CAP) {
        return -1;
    }
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    if (view->bundle_open) {
        bundle_clear_backs(view);
    }
    view->bundle_open = 1;
    view->bundle_fail = 0;
    view->bundle_count = count;
    view->bundle_got = 0;
    view->bundle_gen = generation;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_view_bundle_snapshot(uint64_t actor_id, const struct agent_observed *src) {
    struct view_slot *view;
    struct body_buf *body;
    int slot = agent_current_slot();
    int idx;

    if (src == NULL || actor_id == 0) {
        return -1;
    }
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    if (!view->bundle_open) {
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    idx = body_index_unlocked(view, actor_id);
    if (idx < 0) {
        pthread_mutex_unlock(&view->mu);
        return -2;
    }
    if (src->generation != view->bundle_gen) {
        view->bundle_fail = 1;
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    body = &view->body[idx];
    if (!body->back_on) {
        view->bundle_got++;
    }
    body->back = *src;
    body->back_on = 1;
    if (view->bundle_got > view->bundle_count) {
        view->bundle_fail = 1;
    }
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_view_bundle_delta(uint64_t actor_id, const struct proto_view_delta *delta,
                            const uint8_t *ops, uint32_t op_bytes) {
    struct view_slot *view;
    struct body_buf *body;
    struct agent_observed scratch;
    struct afford_tab tab;
    int slot = agent_current_slot();
    int idx;
    uint32_t off = 0;
    uint32_t i;

    if (delta == NULL || actor_id == 0 || (op_bytes != 0 && ops == NULL) ||
        op_bytes > delta_op_limit(delta->ruleset_id)) {
        return -1;
    }
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    if (!view->bundle_open) {
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    idx = body_index_unlocked(view, actor_id);
    if (idx < 0) {
        pthread_mutex_unlock(&view->mu);
        return -2;
    }
    body = &view->body[idx];
    if (!body->have_front || delta->generation != view->bundle_gen ||
        delta->base_world_version != body->front.world_version ||
        delta->generation <= body->front.generation || (delta->flags & PROTO_VIEW_MORE) != 0 ||
        delta->reserved != 0) {
        view->bundle_fail = 1;
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    scratch = body->front;
    pthread_mutex_unlock(&view->mu);
    if (strip_view6(&scratch, delta, &ops, &op_bytes) != 0) {
        pthread_mutex_lock(&view->mu);
        view->bundle_fail = 1;
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    memset(&tab, 0, sizeof tab);
    for (i = 0; i < delta->op_count; i++) {
        struct proto_delta_op op;

        if (off > op_bytes || sizeof op > op_bytes - off) {
            pthread_mutex_lock(&view->mu);
            view->bundle_fail = 1;
            pthread_mutex_unlock(&view->mu);
            return -1;
        }
        memcpy(&op, ops + off, sizeof op);
        off += (uint32_t)sizeof op;
        if (op.reserved != 0 || op.nbytes > op_bytes - off ||
            apply_one(&scratch, &tab, actor_id, op.code, ops + off, op.nbytes, actor_id) != 0) {
            pthread_mutex_lock(&view->mu);
            view->bundle_fail = 1;
            pthread_mutex_unlock(&view->mu);
            return -1;
        }
        off += op.nbytes;
    }
    if (off != op_bytes) {
        pthread_mutex_lock(&view->mu);
        view->bundle_fail = 1;
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    refresh_actions(&scratch);
    scratch.generation = delta->generation;
    scratch.sim_tick = delta->sim_tick;
    scratch.flags = delta->flags & ((uint32_t)PROTO_VIEW_PAUSED | (uint32_t)PROTO_VIEW_PAUSE_GM);
    scratch.world_version = delta->world_version;
    scratch.agent_version = delta->agent_version;
    pthread_mutex_lock(&view->mu);
    if (!view->bundle_open || view->body[idx].actor_id != actor_id) {
        view->bundle_fail = 1;
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    if (!view->body[idx].back_on) {
        view->bundle_got++;
    }
    view->body[idx].back = scratch;
    view->body[idx].back_on = 1;
    if (view->bundle_got > view->bundle_count) {
        view->bundle_fail = 1;
    }
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_view_bundle_commit(void) {
    struct view_slot *view;
    int slot = agent_current_slot();
    int i;
    int lowest = -1;

    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    if (!view->bundle_open) {
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    if (view->bundle_fail || view->bundle_got != view->bundle_count) {
        bundle_clear_backs(view);
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (view->body[i].back_on) {
            lowest = i;
            break;
        }
    }
    if (view->bundle_count > 0 && lowest < 0) {
        bundle_clear_backs(view);
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    if (lowest >= 0 && project_into(view, &view->body[lowest].back) != 0) {
        bundle_clear_backs(view);
        pthread_mutex_unlock(&view->mu);
        return -1;
    }
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (!view->body[i].back_on) {
            continue;
        }
        view->body[i].front = view->body[i].back;
        view->body[i].have_front = 1;
        view->body[i].back_on = 0;
    }
    if (lowest >= 0) {
        view->pub = view->body[lowest].front;
    }
    view->gen = view->bundle_gen;
    view->have = 1;
    view->bundle_open = 0;
    view->bundle_fail = 0;
    view->bundle_got = 0;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

void agent_view_bundle_abort(void) {
    struct view_slot *view;
    int slot = agent_current_slot();

    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    bundle_clear_backs(view);
    pthread_mutex_unlock(&view->mu);
}

int agent_view_copy_actor(uint64_t actor_id, struct agent_observed *dst) {
    struct view_slot *view;
    int slot = agent_current_slot();
    int idx;

    if (dst == NULL || actor_id == 0) {
        return 1;
    }
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    idx = body_index_unlocked(view, actor_id);
    if (idx < 0 || !view->body[idx].have_front) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    *dst = view->body[idx].front;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_view_front_at(int index, struct agent_observed *dst) {
    struct view_slot *view;
    int slot = agent_current_slot();

    if (dst == NULL || index < 0 || index >= (int)PROTO_ACTOR_CAP) {
        return 1;
    }
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    if (!view->body[index].have_front) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    *dst = view->body[index].front;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

static const struct agent_observed *actor_front_unlocked(struct view_slot *view, uint64_t actor_id) {
    int idx = body_index_unlocked(view, actor_id);
    if (idx < 0 || !view->body[idx].have_front) {
        return NULL;
    }
    return &view->body[idx].front;
}

int agent_map_copy_actor_slot(int slot, uint64_t actor_id, uint8_t *dst, int dst_len,
                              int32_t *width, int32_t *height, uint32_t *generation) {
    struct view_slot *view;
    const struct agent_observed *front;
    const struct agent_ruleset *rules;
    uint8_t next[4096];
    int32_t w = 0;
    int32_t h = 0;
    int n;

    if (dst == NULL || width == NULL || height == NULL || generation == NULL || dst_len < 0 ||
        slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return 1;
    }
    agent_alien_slot_set(slot);
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    front = actor_front_unlocked(view, actor_id);
    if (front == NULL || (uint32_t)front->generation == *generation) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    rules = agent_ruleset_for(front->ruleset_id);
    if (!rules || rules->project(front, next, (int)sizeof next, &w, &h) != 0) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    n = w * h;
    if (w < 1 || h < 1 || n > dst_len || n > 4096) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    memcpy(dst, next, (size_t)n);
    *width = w;
    *height = h;
    *generation = (uint32_t)front->generation;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_view_objects_actor_slot(int slot, uint64_t actor_id, struct agent_object *dst, int cap,
                                  int32_t *count, uint32_t *generation) {
    struct view_slot *view;
    const struct agent_observed *front;
    uint32_t i;
    uint32_t n;
    uint8_t *raw;

    if (dst == NULL || count == NULL || generation == NULL || cap < 0 || slot < 0 ||
        slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return 1;
    }
    agent_alien_slot_set(slot);
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    front = actor_front_unlocked(view, actor_id);
    if (front == NULL) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    n = front->object_count;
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
        obj.object_id = front->objects[i].object_id;
        obj.x = front->objects[i].x;
        obj.y = front->objects[i].y;
        obj.designation_id = front->objects[i].designation_id;
        obj.actor_id = front->objects[i].actor_id;
        memcpy(raw + (size_t)i * sizeof obj, &obj, sizeof obj);
    }
    *count = (int32_t)n;
    *generation = (uint32_t)front->generation;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

int agent_view_cargo_actor_slot(int slot, uint64_t actor_id, uint64_t *object_ids, int cap,
                                int32_t *count, uint32_t *generation) {
    struct view_slot *view;
    const struct agent_observed *front;
    uint32_t n;

    if (object_ids == NULL || count == NULL || generation == NULL || cap < 0 || slot < 0 ||
        slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return 1;
    }
    agent_alien_slot_set(slot);
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    front = actor_front_unlocked(view, actor_id);
    if (front == NULL) {
        pthread_mutex_unlock(&view->mu);
        return 1;
    }
    n = front->cargo_count;
    if (n > (uint32_t)cap) {
        n = (uint32_t)cap;
    }
    if (n > PROTO_MAP6_CARGO_CAP) {
        n = PROTO_MAP6_CARGO_CAP;
    }
    if (n > 0) {
        memcpy(object_ids, front->cargo_id, (size_t)n * sizeof *object_ids);
    }
    *count = (int32_t)n;
    *generation = (uint32_t)front->generation;
    pthread_mutex_unlock(&view->mu);
    return 0;
}

void agent_view_versions_actor_slot(int slot, uint64_t actor_id, uint64_t *world_version,
                                    uint64_t *agent_version) {
    struct view_slot *view;
    const struct agent_observed *front;
    uint64_t world = 0;
    uint64_t agent = 0;

    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    agent_alien_slot_set(slot);
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    front = actor_front_unlocked(view, actor_id);
    if (front != NULL) {
        world = front->world_version;
        agent = front->agent_version;
    }
    pthread_mutex_unlock(&view->mu);
    if (world_version) {
        *world_version = world;
    }
    if (agent_version) {
        *agent_version = agent;
    }
}

void agent_view_clock_actor_slot(int slot, uint64_t actor_id, uint64_t *sim_tick,
                                 uint64_t *generation) {
    struct view_slot *view;
    const struct agent_observed *front;
    uint64_t tick = 0;
    uint64_t gen = 0;

    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    agent_alien_slot_set(slot);
    pthread_once(&views_once, init_views);
    view = &views[slot];
    pthread_mutex_lock(&view->mu);
    front = actor_front_unlocked(view, actor_id);
    if (front != NULL) {
        tick = front->sim_tick;
        gen = front->generation;
    }
    pthread_mutex_unlock(&view->mu);
    if (sim_tick) {
        *sim_tick = tick;
    }
    if (generation) {
        *generation = gen;
    }
}
