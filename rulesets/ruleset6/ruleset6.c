/* ruleset6 policy for the agent worker.
   The viewport is 9 by 9 in local coordinates. Cells and the
   next_step arguments are world coordinates. agent_ruleset6_export
   and the note hooks are the globals. */
#include "ruleset6.h"
#include "rulesets/ruleset6.h"

#include <string.h>

static void (*afford_begin_fn)(void);
static void (*afford_note_fn)(uint64_t actor_id, const struct agent_afford *act);
static void (*cargo_note_fn)(uint64_t account);
static void (*container_note_fn)(uint64_t object_id, uint32_t count, uint32_t cap,
				 const uint64_t *item_id, const uint32_t *item_kind,
				 const int32_t *item_qty);

void agent_ruleset6_on_afford_begin(void (*fn)(void)) {
    afford_begin_fn = fn;
}

void agent_ruleset6_on_afford(void (*fn)(uint64_t actor_id, const struct agent_afford *act)) {
    afford_note_fn = fn;
}

void agent_ruleset6_on_cargo(void (*fn)(uint64_t account)) {
    cargo_note_fn = fn;
}

void agent_ruleset6_on_container(void (*fn)(uint64_t object_id, uint32_t count, uint32_t cap,
					    const uint64_t *item_id, const uint32_t *item_kind,
					    const int32_t *item_qty)) {
    container_note_fn = fn;
}

#define GRID 9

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

static int in_window(const struct agent_observed *view, int32_t x, int32_t y,
                     int32_t *lx, int32_t *ly) {
    int32_t local_x;
    int32_t local_y;
    if (!view->have_window) {
        return 0;
    }
    local_x = x - view->origin_x;
    local_y = y - view->origin_y;
    if (local_x < 0 || local_y < 0 || local_x >= GRID || local_y >= GRID) {
        return 0;
    }
    if (lx != NULL) {
        *lx = local_x;
    }
    if (ly != NULL) {
        *ly = local_y;
    }
    return 1;
}

static int ruleset6_fits(const struct agent_observed *view) {
    unsigned char seen[GRID * GRID];
    uint32_t i;

    if (!view->have_window || view->cell_count != (uint32_t)(GRID * GRID)) {
        return 0;
    }
    memset(seen, 0, sizeof seen);
    for (i = 0; i < view->cell_count; i++) {
        int32_t x;
        int32_t y;
        uint32_t terrain = view->cells[i].material_id;
        unsigned slot;
        if (!in_window(view, view->cells[i].x, view->cells[i].y, &x, &y)) {
            return 0;
        }
        if (terrain != 0 &&
            (terrain < PROTO_TERRAIN_WATER || terrain > PROTO_TERRAIN_MOUNTAIN)) {
            return 0;
        }
        slot = (unsigned)y * (unsigned)GRID + (unsigned)x;
        if (seen[slot]) {
            return 0;
        }
        seen[slot] = 1;
    }
    for (i = 0; i < view->object_count; i++) {
        if (!in_window(view, view->objects[i].x, view->objects[i].y, NULL, NULL)) {
            return 0;
        }
    }
    return 1;
}

static int ruleset6_read_tail(struct agent_cursor *in, struct agent_observed *view,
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
    if (affords.reserved != 0 || affords.actor_count > PROTO_MAP6_AFFORD_ACTORS) {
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
            actor.action_count > PROTO_MAP6_AFFORD_ACTIONS) {
            return -1;
        }
        mine = account != 0 && actor.actor_id == account;
        for (a = 0; a < actor.action_count; a++) {
            struct proto_view_afford_action act;
            struct proto_afford_target targets[PROTO_MAP6_AFFORD_TARGETS];
            memset(&act, 0, sizeof act);
            memset(targets, 0, sizeof targets);
            if (take(in, &act, sizeof act) != 0) {
                return 1;
            }
            if (act.reserved != 0 || act.target_count > PROTO_MAP6_AFFORD_TARGETS) {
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
                if (view->afford_count >= PROTO_MAP6_AFFORD_ACTIONS) {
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
    if (cargo.cap != PROTO_MAP6_CARGO_CAP || cargo.count > PROTO_MAP6_CARGO_CAP) {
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
        if (view->cargo_count < PROTO_MAP6_CARGO_CAP) {
            view->cargo_kind[view->cargo_count] = item.designation_id;
            view->cargo_id[view->cargo_count++] = item.object_id;
        }
    }
    {
        struct proto_view_containers boxes;
        uint32_t c;
        memset(&boxes, 0, sizeof boxes);
        if (take(in, &boxes, sizeof boxes) != 0) {
            return 1;
        }
        if (boxes.reserved != 0 || boxes.count > PROTO_VIEW_MAX_OBJECTS) {
            return -1;
        }
        for (c = 0; c < boxes.count; c++) {
            struct proto_view_cargo pack;
            uint64_t ids[PROTO_MAP6_CARGO_CAP];
            uint32_t kinds[PROTO_MAP6_CARGO_CAP];
            int32_t qtys[PROTO_MAP6_CARGO_CAP];
            uint32_t n = 0;
            uint32_t k;
            memset(&pack, 0, sizeof pack);
            memset(ids, 0, sizeof ids);
            memset(kinds, 0, sizeof kinds);
            memset(qtys, 0, sizeof qtys);
            if (take(in, &pack, sizeof pack) != 0) {
                return 1;
            }
            if (pack.account_id == 0 || pack.cap != PROTO_MAP6_CARGO_CAP ||
                pack.count > PROTO_MAP6_CARGO_CAP) {
                return -1;
            }
            for (k = 0; k < pack.count; k++) {
                struct proto_view_cargo_item item;
                uint8_t text[PROTO_VIEW_NAME_MAX];
                memset(&item, 0, sizeof item);
                if (take(in, &item, sizeof item) != 0) {
                    return 1;
                }
                if (item.reserved0 != 0 || item.reserved1 != 0 ||
                    item.name_len > PROTO_VIEW_NAME_MAX) {
                    return -1;
                }
                if (item.name_len != 0 && take(in, text, item.name_len) != 0) {
                    return 1;
                }
                if (skip_pad(in, item.name_len) != 0) {
                    return 1;
                }
                if (n < PROTO_MAP6_CARGO_CAP) {
                    ids[n] = item.object_id;
                    kinds[n] = item.designation_id;
                    qtys[n] = item.quantity;
                    n++;
                }
            }
            if (container_note_fn != NULL) {
                container_note_fn(pack.account_id, pack.count, pack.cap,
                                  pack.count == 0 ? NULL : ids,
                                  pack.count == 0 ? NULL : kinds,
                                  pack.count == 0 ? NULL : qtys);
            }
        }
    }
    return 0;
}

/* Local terrain. Index ly * 9 + lx. Terrain 0 stays 0. */
static int ruleset6_project(const struct agent_observed *view, uint8_t *cells, int cap,
                            int32_t *width, int32_t *height) {
    uint32_t i;
    if (!view->have_window || !cells || !width || !height || cap < GRID * GRID) {
        return -1;
    }
    memset(cells, 0, (size_t)GRID * GRID);
    for (i = 0; i < view->cell_count && i < PROTO_VIEW_MAX_CELLS; i++) {
        int32_t x;
        int32_t y;
        if (!in_window(view, view->cells[i].x, view->cells[i].y, &x, &y)) {
            continue;
        }
        cells[(size_t)y * GRID + (size_t)x] = (uint8_t)view->cells[i].material_id;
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

/* lx and ly are local. Objects are stored in world coordinates. */
static int occupied(const struct agent_observed *view, int32_t lx, int32_t ly,
                    int32_t slx, int32_t sly, int32_t tlx, int32_t tly) {
    int32_t x;
    int32_t y;
    uint32_t i;
    if (lx == slx && ly == sly) {
        return 0;
    }
    if (lx == tlx && ly == tly) {
        return 0;
    }
    x = view->origin_x + lx;
    y = view->origin_y + ly;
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

static int blocked(uint8_t terrain) {
    return terrain == 0 || terrain == PROTO_TERRAIN_WATER || terrain == PROTO_TERRAIN_MOUNTAIN;
}

/* Indices match north, west, south, east. Heading is the longer axis.
 * |line_x| >= |line_y| is east or west. Right of east is south, of west
 * is north, of north is east, of south is west. A tied candidate yields
 * to the right-hand cardinal, then the left, then the earlier scan. */
static int keep_right_replaces(int cand, int best, int32_t line_x, int32_t line_y) {
    int32_t ax = line_x < 0 ? -line_x : line_x;
    int32_t ay = line_y < 0 ? -line_y : line_y;
    int right;
    int left;

    if (best < 0) {
        return 1;
    }
    if (ax == 0 && ay == 0) {
        return 0;
    }
    if (ax >= ay) {
        if (line_x >= 0) {
            right = 2;
            left = 0;
        } else {
            right = 0;
            left = 2;
        }
    } else if (line_y >= 0) {
        right = 3;
        left = 1;
    } else {
        right = 1;
        left = 3;
    }
    if (cand == right) {
        return 1;
    }
    if (best == right) {
        return 0;
    }
    if (cand == left) {
        return 1;
    }
    return 0;
}

/* from and to are world coordinates. The step is one local cardinal.
   Distances run backward from the Chebyshev ring. The kept step is
   the one closest to the line from the actor to the target. Equal
   cross-track keeps the smaller remaining axis. A remaining tie keeps
   the right-hand side of the goal heading, then the left, then north,
   west, south, east. The actor cell itself stays traversable. */
static int ruleset6_next_step(const struct agent_observed *view,
                              int32_t from_x, int32_t from_y,
                              int32_t to_x, int32_t to_y,
                              struct proto_action *out) {
    uint8_t grid[GRID * GRID];
    int32_t width = 0;
    int32_t height = 0;
    int32_t flx;
    int32_t fly;
    int32_t tlx;
    int32_t tly;
    int dist[GRID * GRID];
    int queue[GRID * GRID];
    int qh = 0;
    int qt = 0;
    int start;
    int best = -1;
    int best_cross = 0;
    int best_span = 0;
    int32_t line_x;
    int32_t line_y;
    int32_t y;
    int32_t x;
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
    if (!in_window(view, from_x, from_y, &flx, &fly) ||
        !in_window(view, to_x, to_y, &tlx, &tly)) {
        return 2;
    }
    if (ruleset6_project(view, grid, (int)sizeof grid, &width, &height) != 0) {
        return 2;
    }
    memset(dist, 0xff, sizeof dist);
    for (y = tly - 1; y <= tly + 1; y++) {
        for (x = tlx - 1; x <= tlx + 1; x++) {
            int ni;
            if (x < 0 || y < 0 || x >= width || y >= height) {
                continue;
            }
            ni = (int)y * (int)width + (int)x;
            if (blocked(grid[ni])) {
                continue;
            }
            if (occupied(view, x, y, (int)flx, (int)fly, (int)tlx, (int)tly)) {
                continue;
            }
            if (dist[ni] != -1) {
                continue;
            }
            dist[ni] = 0;
            queue[qt++] = ni;
        }
    }
    while (qh < qt) {
        int cur = queue[qh++];
        int cx = cur % (int)width;
        int cy = cur / (int)width;
        int d;
        for (d = 0; d < 4; d++) {
            int nx = cx + dxs[d];
            int ny = cy + dys[d];
            int ni;
            if (nx < 0 || ny < 0 || nx >= (int)width || ny >= (int)height) {
                continue;
            }
            ni = ny * (int)width + nx;
            if (dist[ni] != -1) {
                continue;
            }
            if (nx != (int)flx || ny != (int)fly) {
                if (blocked(grid[ni])) {
                    continue;
                }
                if (occupied(view, nx, ny, (int)flx, (int)fly, (int)tlx, (int)tly)) {
                    continue;
                }
            }
            dist[ni] = dist[cur] + 1;
            queue[qt++] = ni;
        }
    }
    start = (int)fly * (int)width + (int)flx;
    if (dist[start] < 0) {
        return 2;
    }
    line_x = to_x - from_x;
    line_y = to_y - from_y;
    for (x = 0; x < 4; x++) {
        int nx = (int)flx + dxs[x];
        int ny = (int)fly + dys[x];
        int ni;
        int cross;
        int span;
        if (nx < 0 || ny < 0 || nx >= (int)width || ny >= (int)height) {
            continue;
        }
        ni = ny * (int)width + nx;
        if (dist[ni] < 0 || dist[ni] != dist[start] - 1) {
            continue;
        }
        cross = (int)line_x * dys[x] - (int)line_y * dxs[x];
        if (cross < 0) {
            cross = -cross;
        }
        span = dxs[x] != 0 ? (line_x < 0 ? -(int)line_x : (int)line_x)
                           : (line_y < 0 ? -(int)line_y : (int)line_y);
        if (best < 0 || cross < best_cross || (cross == best_cross && span < best_span) ||
            (cross == best_cross && span == best_span &&
             keep_right_replaces((int)x, best, line_x, line_y))) {
            best = (int)x;
            best_cross = cross;
            best_span = span;
        }
    }
    if (best < 0) {
        return 2;
    }
    fill_step(out, acts[best]);
    return 0;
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

static int ruleset6_fill_harvest(const struct agent_observed *view, uint64_t object_id,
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
    (void)RULESET6_KIND_DEER;
    return 4;
}

static int ruleset6_fill_deposit(const struct agent_observed *view, uint64_t object_id,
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
    (void)RULESET6_KIND_HALL;
    return 4;
}

static int ruleset6_fill_withdraw(const struct agent_observed *view, uint64_t object_id,
                                  struct proto_action *out) {
    uint32_t i;
    if (!out || !object_known(view, object_id) || !action_listed(view, PROTO_ACTION_WITHDRAW)) {
        return 4;
    }
    for (i = 0; i < view->afford_count; i++) {
        uint16_t t;
        if (view->affords[i].action_id != PROTO_ACTION_WITHDRAW) {
            continue;
        }
        for (t = 0; t < view->affords[i].target_count; t++) {
            if (view->affords[i].targets[t].entity_id != object_id) {
                continue;
            }
            memset(out, 0, sizeof *out);
            out->action_id = PROTO_ACTION_WITHDRAW;
            out->x = 0;
            out->y = 0;
            out->target_id = object_id;
            return 0;
        }
    }
    return 4;
}

static const struct agent_ruleset ruleset6_export = {
    AGENT_RULESET_VERSION,
    "ruleset6",
    6,
    ruleset6_fits,
    ruleset6_read_tail,
    ruleset6_project,
    ruleset6_next_step,
    ruleset6_fill_harvest,
    ruleset6_fill_deposit,
    ruleset6_fill_withdraw
};

const struct agent_ruleset *agent_ruleset6_export(void) {
    return &ruleset6_export;
}
