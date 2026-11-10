/* ruleset5 policy for the agent worker.
   Geometry, walkability, designations, and the one-step search live
   here. The framework does not name them. Helpers are static.
   agent_ruleset5_export and the note hooks are the globals. */
#include "ruleset5.h"
#include "rulesets/ruleset5.h"

#include <string.h>

static void (*afford_begin_fn)(void);
static void (*afford_note_fn)(uint64_t actor_id, const struct agent_afford *act);
static void (*cargo_note_fn)(uint64_t account);

void agent_ruleset5_on_afford_begin(void (*fn)(void)) {
    afford_begin_fn = fn;
}

void agent_ruleset5_on_afford(void (*fn)(uint64_t actor_id, const struct agent_afford *act)) {
    afford_note_fn = fn;
}

void agent_ruleset5_on_cargo(void (*fn)(uint64_t account)) {
    cargo_note_fn = fn;
}

#define GRID 10

static int take(struct agent_cursor *in, void *dst, size_t n) {
    if ((size_t)(in->end - in->p) < n) {
        return 1;
    }
    if (n != 0) {
        memcpy(dst, in->p, n);
    }
    in->p += n;
    return 0;
}

static int skip_pad(struct agent_cursor *in, size_t len) {
    size_t pad = (4u - (len % 4u)) % 4u;
    uint8_t buf[4];
    if (pad == 0) {
        return 0;
    }
    return take(in, buf, pad);
}

static int ruleset5_fits(const struct agent_observed *view) {
    unsigned char seen[GRID * GRID];
    uint32_t i;

    if (view->cell_count != 100) {
        return 0;
    }
    memset(seen, 0, sizeof seen);
    for (i = 0; i < view->cell_count; i++) {
        int32_t x = view->cells[i].x;
        int32_t y = view->cells[i].y;
        uint32_t terrain = view->cells[i].material_id;
        unsigned slot;
        if (x < 0 || y < 0 || x >= GRID || y >= GRID) {
            return 0;
        }
        if (terrain < PROTO_TERRAIN_WATER || terrain > PROTO_TERRAIN_MOUNTAIN) {
            return 0;
        }
        slot = (unsigned)y * GRID + (unsigned)x;
        if (seen[slot]) {
            return 0;
        }
        seen[slot] = 1;
    }
    for (i = 0; i < view->object_count; i++) {
        int32_t x = view->objects[i].x;
        int32_t y = view->objects[i].y;
        if (x < 0 || y < 0 || x >= GRID || y >= GRID) {
            return 0;
        }
    }
    return 1;
}

static int ruleset5_read_tail(struct agent_cursor *in, struct agent_observed *view,
                              uint64_t account) {
    struct proto_view_names names;
    struct proto_view_affords affords;
    struct proto_view_cargo cargo;
    uint32_t i;

    view->afford_count = 0;
    view->cargo_count = 0;
    memset(&names, 0, sizeof names);
    if (take(in, &names, sizeof names) != 0) {
        return 1;
    }
    if (names.reserved != 0 || names.count > PROTO_VIEW_MAX_OBJECTS) {
        return -1;
    }
    for (i = 0; i < names.count; i++) {
        struct proto_view_name name;
        uint8_t text[PROTO_VIEW_NAME_MAX];
        memset(&name, 0, sizeof name);
        if (take(in, &name, sizeof name) != 0) {
            return 1;
        }
        if (name.reserved != 0 || name.len > PROTO_VIEW_NAME_MAX) {
            return -1;
        }
        if (name.len != 0 && take(in, text, name.len) != 0) {
            return 1;
        }
        if (skip_pad(in, name.len) != 0) {
            return 1;
        }
    }
    memset(&affords, 0, sizeof affords);
    if (take(in, &affords, sizeof affords) != 0) {
        return 1;
    }
    if (affords.reserved != 0 || affords.actor_count > PROTO_MAP5_AFFORD_ACTORS) {
        return -1;
    }
    if (afford_begin_fn != NULL) {
        afford_begin_fn();
    }
    for (i = 0; i < affords.actor_count; i++) {
        struct proto_view_afford_actor actor;
        uint32_t a;
        int mine;
        memset(&actor, 0, sizeof actor);
        if (take(in, &actor, sizeof actor) != 0) {
            return 1;
        }
        if (actor.reserved0 != 0 || actor.reserved1 != 0 ||
            actor.action_count > PROTO_MAP5_AFFORD_ACTIONS) {
            return -1;
        }
        mine = account != 0 && actor.actor_id == account;
        for (a = 0; a < actor.action_count; a++) {
            struct proto_view_afford_action act;
            struct proto_afford_target targets[PROTO_MAP5_AFFORD_TARGETS];
            memset(&act, 0, sizeof act);
            memset(targets, 0, sizeof targets);
            if (take(in, &act, sizeof act) != 0) {
                return 1;
            }
            if (act.reserved != 0 || act.target_count > PROTO_MAP5_AFFORD_TARGETS) {
                return -1;
            }
            if (act.target_count != 0 &&
                take(in, targets, (size_t)act.target_count * sizeof targets[0]) != 0) {
                return 1;
            }
            {
                struct agent_afford noted;
                memset(&noted, 0, sizeof noted);
                noted.action_id = act.action_id;
                noted.target_count = act.target_count;
                if (act.target_count != 0) {
                    memcpy(noted.targets, targets,
                           (size_t)act.target_count * sizeof targets[0]);
                }
                if (afford_note_fn != NULL) {
                    afford_note_fn(actor.actor_id, &noted);
                }
                if (!mine) {
                    continue;
                }
                if (view->afford_count >= PROTO_MAP5_AFFORD_ACTIONS) {
                    return -1;
                }
                view->affords[view->afford_count] = noted;
                view->afford_count++;
            }
        }
    }
    memset(&cargo, 0, sizeof cargo);
    if (take(in, &cargo, sizeof cargo) != 0) {
        return 1;
    }
    if (cargo.account_id == 0 || cargo.account_id != account) {
        return -1;
    }
    if (cargo_note_fn != NULL) {
        cargo_note_fn(cargo.account_id);
    }
    if (cargo.cap != PROTO_MAP5_CARGO_CAP || cargo.count > PROTO_MAP5_CARGO_CAP) {
        return -1;
    }
    for (i = 0; i < cargo.count; i++) {
        struct proto_view_cargo_item item;
        uint8_t text[PROTO_VIEW_NAME_MAX];
        memset(&item, 0, sizeof item);
        if (take(in, &item, sizeof item) != 0) {
            return 1;
        }
        if (item.reserved0 != 0 || item.reserved1 != 0 || item.name_len > PROTO_VIEW_NAME_MAX) {
            return -1;
        }
        if (item.name_len != 0 && take(in, text, item.name_len) != 0) {
            return 1;
        }
        if (skip_pad(in, item.name_len) != 0) {
            return 1;
        }
        if (view->cargo_count < PROTO_MAP5_CARGO_CAP) {
            view->cargo_kind[view->cargo_count] = item.designation_id;
            view->cargo_id[view->cargo_count++] = item.object_id;
        }
    }
    return 0;
}

static int ruleset5_project(const struct agent_observed *view, uint8_t *cells, int cap,
                            int32_t *width, int32_t *height) {
    uint32_t i;
    if (!cells || !width || !height || cap < GRID * GRID) {
        return -1;
    }
    memset(cells, 0, (size_t)GRID * GRID);
    for (i = 0; i < view->cell_count && i < PROTO_VIEW_MAX_CELLS; i++) {
        int32_t x = view->cells[i].x;
        int32_t y = view->cells[i].y;
        if (x < 0 || y < 0 || x >= GRID || y >= GRID) {
            continue;
        }
        cells[y * GRID + x] = (uint8_t)view->cells[i].material_id;
    }
    *width = GRID;
    *height = GRID;
    return 0;
}

static int chebyshev(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t dx = x0 > x1 ? x0 - x1 : x1 - x0;
    int32_t dy = y0 > y1 ? y0 - y1 : y1 - y0;
    return dx > dy ? dx : dy;
}

static int occupied(const struct agent_observed *view, int32_t x, int32_t y,
                    int32_t sx, int32_t sy, int32_t tx, int32_t ty) {
    uint32_t i;
    if (x == sx && y == sy) {
        return 0;
    }
    if (x == tx && y == ty) {
        return 0;
    }
    for (i = 0; i < view->object_count; i++) {
        if (view->objects[i].x == x && view->objects[i].y == y) {
            return 1;
        }
    }
    return 0;
}

static void fill_step(struct proto_action *out, uint16_t action) {
    memset(out, 0, sizeof *out);
    out->action_id = action;
    out->x = 0;
    out->y = 0;
    out->target_id = 1;
}

static int ruleset5_next_step(const struct agent_observed *view,
                              int32_t from_x, int32_t from_y,
                              int32_t to_x, int32_t to_y,
                              struct proto_action *out) {
    uint8_t grid[GRID * GRID];
    int32_t width = 0;
    int32_t height = 0;
    int parent[GRID * GRID];
    int queue[GRID * GRID];
    int qh = 0;
    int qt = 0;
    int start;
    int found = -1;
    static const int dxs[4] = {0, -1, 0, 1};
    static const int dys[4] = {1, 0, -1, 0};
    static const uint16_t acts[4] = {
        PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
    };

    if (!out) {
        return 2;
    }
    if (chebyshev(from_x, from_y, to_x, to_y) <= 1) {
        return 1;
    }
    if (ruleset5_project(view, grid, (int)sizeof grid, &width, &height) != 0) {
        return 2;
    }
    if (from_x < 0 || from_y < 0 || from_x >= width || from_y >= height) {
        return 2;
    }
    start = from_y * width + from_x;
    memset(parent, 0xff, sizeof parent);
    parent[start] = start;
    queue[qt++] = start;
    while (qh < qt) {
        int cur = queue[qh++];
        int cx = cur % width;
        int cy = cur / width;
        int d;
        if (cur != start && chebyshev(cx, cy, to_x, to_y) <= 1) {
            found = cur;
            break;
        }
        for (d = 0; d < 4; d++) {
            int nx = cx + dxs[d];
            int ny = cy + dys[d];
            int ni;
            uint8_t terrain;
            if (nx < 0 || ny < 0 || nx >= width || ny >= height) {
                continue;
            }
            ni = ny * width + nx;
            if (parent[ni] != -1) {
                continue;
            }
            terrain = grid[ni];
            if (terrain == PROTO_TERRAIN_WATER || terrain == PROTO_TERRAIN_MOUNTAIN) {
                continue;
            }
            if (occupied(view, nx, ny, from_x, from_y, to_x, to_y)) {
                continue;
            }
            parent[ni] = cur;
            queue[qt++] = ni;
        }
    }
    if (found < 0) {
        return 2;
    }
    {
        int cur = found;
        int prev = parent[cur];
        int guard = 0;
        while (prev != start && guard++ < GRID * GRID) {
            cur = prev;
            prev = parent[cur];
        }
        if (prev != start) {
            return 2;
        }
        {
            int dx = (cur % width) - from_x;
            int dy = (cur / width) - from_y;
            int d;
            for (d = 0; d < 4; d++) {
                if (dxs[d] == dx && dys[d] == dy) {
                    fill_step(out, acts[d]);
                    return 0;
                }
            }
        }
    }
    return 2;
}

static int action_listed(const struct agent_observed *view, uint16_t id) {
    uint32_t i;
    for (i = 0; i < view->action_count; i++) {
        if (view->actions[i] == id) {
            return 1;
        }
    }
    return 0;
}

static int object_known(const struct agent_observed *view, uint64_t object_id) {
    uint32_t i;
    for (i = 0; i < view->object_count; i++) {
        if (view->objects[i].object_id == object_id) {
            return 1;
        }
    }
    return 0;
}

static int ruleset5_fill_harvest(const struct agent_observed *view, uint64_t object_id,
                                 struct proto_action *out) {
    uint32_t i;
    if (!out || !object_known(view, object_id) || !action_listed(view, PROTO_ACTION_HARVEST)) {
        return 4;
    }
    for (i = 0; i < view->afford_count; i++) {
        uint16_t t;
        if (view->affords[i].action_id != PROTO_ACTION_HARVEST) {
            continue;
        }
        for (t = 0; t < view->affords[i].target_count; t++) {
            if (view->affords[i].targets[t].entity_id != object_id) {
                continue;
            }
            memset(out, 0, sizeof *out);
            out->action_id = PROTO_ACTION_HARVEST;
            out->x = 0;
            out->y = 0;
            out->target_id = object_id;
            return 0;
        }
    }
    (void)RULESET5_KIND_DEER;
    return 4;
}

static int ruleset5_fill_deposit(const struct agent_observed *view, uint64_t object_id,
                                 struct proto_action *out) {
    uint32_t i;
    if (!out || !action_listed(view, PROTO_ACTION_DEPOSIT)) {
        return 4;
    }
    for (i = 0; i < view->cargo_count; i++) {
        if (view->cargo_id[i] != object_id) {
            continue;
        }
        memset(out, 0, sizeof *out);
        out->action_id = PROTO_ACTION_DEPOSIT;
        out->x = 0;
        out->y = 0;
        out->target_id = object_id;
        return 0;
    }
    (void)RULESET5_KIND_HALL;
    return 4;
}

static const struct agent_ruleset ruleset5_export = {
    AGENT_RULESET_VERSION,
    "ruleset5",
    5,
    ruleset5_fits,
    ruleset5_read_tail,
    ruleset5_project,
    ruleset5_next_step,
    ruleset5_fill_harvest,
    ruleset5_fill_deposit
};

const struct agent_ruleset *agent_ruleset5_export(void) {
    return &ruleset5_export;
}
