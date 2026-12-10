/* Pool thread copies the published view, drops map_mu, asks the
   ruleset for one action, then enqueues that POD. The socket thread
   owns the fd and is the only sender. */
#include "belief.h"
#include "layer.h"

#include "queue/queue.h"
#include "view/view.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define CMD_CAP 32
#define CMD_BUNDLE_MAX \
    ((uint32_t)sizeof(struct proto_view_commands) + \
     PROTO_ACTOR_CAP * ((uint32_t)sizeof(struct proto_view_command_entry) + PROTO_CAPABILITY_MAX))

struct staged_cap {
    int on;
    struct proto_action action;
    uint32_t text_len;
    uint8_t text[PROTO_CAPABILITY_MAX];
};

struct bundle_hold {
    uint32_t n;
    uint32_t nact;
    struct proto_action act[PROTO_ACTOR_CAP];
    uint8_t bytes[CMD_BUNDLE_MAX];
};

struct cmd_slot {
    pthread_mutex_t mu;
    struct agent_outbound items[CMD_CAP];
    struct bundle_hold hold[CMD_CAP];
    struct bundle_hold last;
    struct staged_cap stage[PROTO_ACTOR_CAP];
    uint32_t head;
    uint32_t count;
};

static struct cmd_slot cmds[AGENT_SLOT_MAX];
static pthread_once_t cmds_once = PTHREAD_ONCE_INIT;
static int cmd_fd[AGENT_SLOT_MAX];
static int cmd_ready;

#define STEER_STALL_CAP 8
#define STEER_HOME_REACH 4

struct steer_row {
    uint64_t actor_id;
    int32_t home_x;
    int32_t home_y;
    uint16_t ban_action;
    uint16_t last_action;
    uint8_t stall;
    uint8_t have_home;
    uint8_t ban_pending;
};

static struct steer_row steer[AGENT_SLOT_MAX][PROTO_ACTOR_CAP];
static pthread_mutex_t steer_mu = PTHREAD_MUTEX_INITIALIZER;

static struct steer_row *steer_row(int slot, uint64_t actor_id) {
    struct steer_row *tab = steer[slot];
    int i;
    int free_i = -1;

    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (tab[i].actor_id == actor_id) {
            return &tab[i];
        }
        if (free_i < 0 && tab[i].actor_id == 0) {
            free_i = i;
        }
    }
    if (free_i < 0) {
        free_i = 0;
    }
    memset(&tab[free_i], 0, sizeof tab[free_i]);
    tab[free_i].actor_id = actor_id;
    return &tab[free_i];
}

static void steer_reset_slot(int slot) {
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    pthread_mutex_lock(&steer_mu);
    memset(steer[slot], 0, sizeof steer[slot]);
    pthread_mutex_unlock(&steer_mu);
}

void agent_steer_forget(int slot, uint64_t actor_id) {
    int i;

    if (slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0) {
        return;
    }
    pthread_mutex_lock(&steer_mu);
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (steer[slot][i].actor_id == actor_id) {
            memset(&steer[slot][i], 0, sizeof steer[slot][i]);
        }
    }
    pthread_mutex_unlock(&steer_mu);
}

static int cardinal_action(uint16_t action_id) {
    return action_id == (uint16_t)PROTO_ACTION_W || action_id == (uint16_t)PROTO_ACTION_A ||
           action_id == (uint16_t)PROTO_ACTION_S || action_id == (uint16_t)PROTO_ACTION_D;
}

void agent_steer_reject(int slot, uint64_t actor_id, uint16_t action_id) {
    struct steer_row *row;

    if (slot < 0 || slot >= AGENT_SLOT_MAX || actor_id == 0 || !cardinal_action(action_id)) {
        return;
    }
    pthread_mutex_lock(&steer_mu);
    row = steer_row(slot, actor_id);
    row->ban_action = action_id;
    row->ban_pending = 1;
    pthread_mutex_unlock(&steer_mu);
}

static void init_cmds(void) {
    int i;
    for (i = 0; i < AGENT_SLOT_MAX; i++) {
        pthread_mutex_init(&cmds[i].mu, NULL);
        cmd_fd[i] = -1;
    }
}

static struct cmd_slot *cmd_now(void) {
    int slot = agent_current_slot();
    pthread_once(&cmds_once, init_cmds);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    return &cmds[slot];
}

#define send_mu (cmd_now()->mu)
#define queue (cmd_now()->items)
#define q_head (cmd_now()->head)
#define q_count (cmd_now()->count)

static int enqueue_outbound(const struct agent_outbound *item) {
    uint64_t one = 1;
    if (!item) {
        return 3;
    }
    pthread_mutex_lock(&send_mu);
    if (q_count >= CMD_CAP) {
        pthread_mutex_unlock(&send_mu);
        return 3;
    }
    queue[(q_head + q_count) % CMD_CAP] = *item;
    q_count++;
    pthread_mutex_unlock(&send_mu);
    if (agent_command_fd() >= 0) {
        ssize_t wr = write(agent_command_fd(), &one, sizeof one);
        if (wr < 0 && errno != EAGAIN) {
            return 0;
        }
    }
    return 0;
}

void agent_command_init(void) {
    int i;
    int n;
    pthread_once(&cmds_once, init_cmds);
    if (cmd_ready) {
        return;
    }
    n = agent_layer_connections();
    if (n < 1) {
        n = 1;
    }
    if (n > AGENT_SLOT_MAX) {
        n = AGENT_SLOT_MAX;
    }
    for (i = 0; i < n; i++) {
        if (cmd_fd[i] < 0) {
            cmd_fd[i] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        }
    }
    cmd_ready = 1;
}

int agent_command_fd(void) {
    int slot = agent_current_slot();
    pthread_once(&cmds_once, init_cmds);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    return cmd_fd[slot];
}

void agent_command_kick(int slot) {
    uint64_t one = 1;
    int fd;
    pthread_once(&cmds_once, init_cmds);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    fd = cmd_fd[slot];
    if (fd >= 0) {
        ssize_t wr = write(fd, &one, sizeof one);
        (void)wr;
    }
}

void agent_command_reset_slot(int slot) {
    struct cmd_slot *cmd;
    pthread_once(&cmds_once, init_cmds);
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    cmd = &cmds[slot];
    pthread_mutex_lock(&cmd->mu);
    cmd->head = 0;
    cmd->count = 0;
    memset(cmd->items, 0, sizeof cmd->items);
    memset(cmd->stage, 0, sizeof cmd->stage);
    memset(&cmd->last, 0, sizeof cmd->last);
    pthread_mutex_unlock(&cmd->mu);
    steer_reset_slot(slot);
}

int agent_command_enqueue(const struct proto_action *action) {
    struct agent_outbound item;
    if (!action) {
        return 3;
    }
    memset(&item, 0, sizeof item);
    item.action = *action;
    return enqueue_outbound(&item);
}

static int stage_capability(const struct proto_action *action, const uint8_t *text, uint32_t n) {
    struct cmd_slot *cmd = cmd_now();
    int i;
    int free_i = -1;

    if (!action || text == NULL || n == 0 || n > PROTO_CAPABILITY_MAX) {
        return 3;
    }
    pthread_mutex_lock(&cmd->mu);
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (cmd->stage[i].on && cmd->stage[i].action.actor_id == action->actor_id) {
            pthread_mutex_unlock(&cmd->mu);
            return 1;
        }
        if (!cmd->stage[i].on && free_i < 0) {
            free_i = i;
        }
    }
    if (free_i < 0) {
        pthread_mutex_unlock(&cmd->mu);
        return 3;
    }
    memset(&cmd->stage[free_i], 0, sizeof cmd->stage[free_i]);
    cmd->stage[free_i].on = 1;
    cmd->stage[free_i].action = *action;
    cmd->stage[free_i].text_len = n;
    memcpy(cmd->stage[free_i].text, text, n);
    pthread_mutex_unlock(&cmd->mu);
    return 0;
}

int agent_command_flush(void) {
    struct cmd_slot *cmd = cmd_now();
    struct proto_view_commands hdr;
    struct agent_outbound item;
    uint8_t payload[CMD_BUNDLE_MAX];
    struct proto_action acts[PROTO_ACTOR_CAP];
    uint32_t nact = 0;
    uint32_t n = 0;
    uint32_t idx;
    uint64_t one = 1;
    int i;

    memset(&hdr, 0, sizeof hdr);
    memset(payload, 0, sizeof payload);
    memset(acts, 0, sizeof acts);
    pthread_mutex_lock(&cmd->mu);
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        if (cmd->stage[i].on) {
            hdr.count++;
        }
    }
    if (hdr.count == 0) {
        pthread_mutex_unlock(&cmd->mu);
        return 0;
    }
    if (cmd->count >= CMD_CAP) {
        pthread_mutex_unlock(&cmd->mu);
        return 3;
    }
    memcpy(payload, &hdr, sizeof hdr);
    n = (uint32_t)sizeof hdr;
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        struct proto_view_command_entry ent;
        if (!cmd->stage[i].on) {
            continue;
        }
        memset(&ent, 0, sizeof ent);
        ent.nbytes = cmd->stage[i].text_len;
        ent.header.magic = PROTO_CAPABILITY_ACTOR_MAGIC;
        ent.header.actor_id = cmd->stage[i].action.actor_id;
        if (n + (uint32_t)sizeof ent + cmd->stage[i].text_len > CMD_BUNDLE_MAX) {
            pthread_mutex_unlock(&cmd->mu);
            return 3;
        }
        memcpy(payload + n, &ent, sizeof ent);
        n += (uint32_t)sizeof ent;
        memcpy(payload + n, cmd->stage[i].text, cmd->stage[i].text_len);
        n += cmd->stage[i].text_len;
        acts[nact++] = cmd->stage[i].action;
        cmd->stage[i].on = 0;
    }
    idx = (cmd->head + cmd->count) % CMD_CAP;
    memset(&cmd->hold[idx], 0, sizeof cmd->hold[idx]);
    cmd->hold[idx].n = n;
    cmd->hold[idx].nact = nact;
    memcpy(cmd->hold[idx].bytes, payload, n);
    memcpy(cmd->hold[idx].act, acts, (size_t)nact * sizeof acts[0]);
    memset(&item, 0, sizeof item);
    item.commands = 1;
    cmd->items[idx] = item;
    cmd->count++;
    pthread_mutex_unlock(&cmd->mu);
    if (agent_command_fd() >= 0) {
        ssize_t wr = write(agent_command_fd(), &one, sizeof one);
        if (wr < 0 && errno != EAGAIN) {
            return 0;
        }
    }
    return 0;
}

int agent_command_pop(struct agent_outbound *out) {
    if (!out) {
        return 0;
    }
    pthread_mutex_lock(&send_mu);
    if (q_count == 0) {
        pthread_mutex_unlock(&send_mu);
        return 0;
    }
    *out = queue[q_head];
    if (out->commands) {
        cmd_now()->last = cmd_now()->hold[q_head];
    }
    q_head = (q_head + 1) % CMD_CAP;
    q_count--;
    pthread_mutex_unlock(&send_mu);
    return 1;
}

int agent_command_bundle(const uint8_t **bytes, uint32_t *nbytes, const struct proto_action **acts,
                         uint32_t *nact) {
    struct cmd_slot *cmd = cmd_now();
    if (bytes == NULL || nbytes == NULL || acts == NULL || nact == NULL || cmd->last.n == 0) {
        return 0;
    }
    *bytes = cmd->last.bytes;
    *nbytes = cmd->last.n;
    *acts = cmd->last.act;
    *nact = cmd->last.nact;
    return 1;
}

static int find_object(const struct agent_observed *view, uint64_t object_id,
                       int32_t *x, int32_t *y) {
    uint32_t i;
    for (i = 0; i < view->object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (view->objects[i].object_id != object_id) {
            continue;
        }
        *x = view->objects[i].x;
        *y = view->objects[i].y;
        return 1;
    }
    return 0;
}

static int find_self(const struct agent_observed *view, int32_t *x, int32_t *y) {
    return agent_roster_self(view, x, y, NULL);
}

static int find_actor_cell(const struct agent_observed *view, uint64_t actor_id, int32_t *x,
                           int32_t *y) {
    uint32_t i;
    for (i = 0; i < view->object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (view->objects[i].actor_id != actor_id) {
            continue;
        }
        *x = view->objects[i].x;
        *y = view->objects[i].y;
        return 1;
    }
    return 0;
}

static uint64_t object_for_actor(const struct agent_observed *view, uint64_t actor_id) {
    uint32_t i;
    uint32_t n = view->object_count;
    if (n > PROTO_VIEW_MAX_OBJECTS) {
        n = PROTO_VIEW_MAX_OBJECTS;
    }
    for (i = 0; i < n; i++) {
        if (view->objects[i].actor_id == actor_id) {
            return view->objects[i].object_id;
        }
    }
    return 0;
}

static int self_actor(uint64_t *actor) {
    struct agent_observed view;
    if (agent_view_copy(&view) != 0) {
        return 0;
    }
    return agent_roster_self(&view, NULL, NULL, actor);
}

static int fill_token(struct proto_action *action, const char *token);

static int32_t torus_gap(int32_t a, int32_t b) {
    uint16_t side = (uint16_t)BELIEF_LEAF_SIDE;
    uint16_t wide = (uint16_t)BELIEF_LEAVES_WIDE;
    int32_t world;
    int32_t d;

    agent_belief_axes(&side, &wide);
    if (side == 0 || wide == 0) {
        side = (uint16_t)BELIEF_LEAF_SIDE;
        wide = (uint16_t)BELIEF_LEAVES_WIDE;
    }
    world = (int32_t)side * (int32_t)wide;
    a = belief_wrap(a, side, wide);
    b = belief_wrap(b, side, wide);
    d = a - b;
    if (d < 0) {
        d = -d;
    }
    if (world - d < d) {
        d = world - d;
    }
    return d;
}

static int32_t torus_chebyshev(int32_t ax, int32_t ay, int32_t bx, int32_t by) {
    int32_t dx = torus_gap(ax, bx);
    int32_t dy = torus_gap(ay, by);
    return dx > dy ? dx : dy;
}

/* Short signed arc from `from` to `to`. A half-width arc stays positive. */
static int32_t torus_delta(int32_t from, int32_t to) {
    uint16_t side = (uint16_t)BELIEF_LEAF_SIDE;
    uint16_t wide = (uint16_t)BELIEF_LEAVES_WIDE;
    int32_t world;
    int32_t d;

    agent_belief_axes(&side, &wide);
    if (side == 0 || wide == 0) {
        side = (uint16_t)BELIEF_LEAF_SIDE;
        wide = (uint16_t)BELIEF_LEAVES_WIDE;
    }
    world = (int32_t)side * (int32_t)wide;
    from = belief_wrap(from, side, wide);
    to = belief_wrap(to, side, wide);
    d = to - from;
    if (world > 0 && d > world / 2) {
        d -= world;
    }
    if (world > 0 && d < -(world / 2)) {
        d += world;
    }
    return d;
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

static int in_live_window(const struct agent_observed *view, int32_t x, int32_t y) {
    int32_t lx;
    int32_t ly;
    if (view->have_window == 0) {
        return 0;
    }
    lx = x - view->origin_x;
    ly = y - view->origin_y;
    return lx >= 0 && ly >= 0 && lx < (int32_t)PROTO_VIEW6_SIDE && ly < (int32_t)PROTO_VIEW6_SIDE;
}

static int live_terrain(const struct agent_observed *view, int32_t x, int32_t y, uint32_t *terrain) {
    uint32_t i;
    uint32_t n = view->cell_count;
    if (n > PROTO_VIEW_MAX_CELLS) {
        n = PROTO_VIEW_MAX_CELLS;
    }
    for (i = 0; i < n; i++) {
        if (view->cells[i].x != x || view->cells[i].y != y) {
            continue;
        }
        *terrain = view->cells[i].material_id;
        return 1;
    }
    return 0;
}

static int other_object(const struct agent_observed *view, int32_t x, int32_t y) {
    uint32_t i;
    uint32_t n = view->object_count;
    if (n > PROTO_VIEW_MAX_OBJECTS) {
        n = PROTO_VIEW_MAX_OBJECTS;
    }
    for (i = 0; i < n; i++) {
        if (view->objects[i].x == x && view->objects[i].y == y) {
            return 1;
        }
    }
    return 0;
}

static void step_coord(uint16_t action, int32_t *x, int32_t *y) {
    if (action == (uint16_t)PROTO_ACTION_W) {
        (*y)++;
    } else if (action == (uint16_t)PROTO_ACTION_A) {
        (*x)--;
    } else if (action == (uint16_t)PROTO_ACTION_S) {
        (*y)--;
    } else if (action == (uint16_t)PROTO_ACTION_D) {
        (*x)++;
    }
}

/* One extra object makes next_step treat the cell as occupied.
   0 when the object table is already full. */
static int mask_cell(struct agent_observed *view, int32_t x, int32_t y) {
    struct proto_map_object *obj;

    if (view->object_count >= PROTO_VIEW_MAX_OBJECTS) {
        return 0;
    }
    obj = &view->objects[view->object_count++];
    memset(obj, 0, sizeof *obj);
    obj->x = x;
    obj->y = y;
    obj->object_id = 1;
    return 1;
}

/* 1 writes one cardinal. A goal inside the live 9x9 uses that window's
 * search. A goal outside it searches the belief cache when that cache is
 * ready. The live window can refuse that step. Otherwise one neighbor
 * that does not increase the torus distance. Equal distance keeps the
 * right-hand side of the goal heading, then the left, then north, west,
 * south, east. skip is a banned cardinal, or 0.
 */
static int belief_cardinal(struct agent_observed *view, const struct agent_ruleset *rules,
                           int32_t sx, int32_t sy, int32_t tx, int32_t ty, uint64_t goal_id,
                           uint64_t self_id, uint16_t skip, uint16_t *cardinal) {
    static const int dxs[4] = {0, -1, 0, 1};
    static const int dys[4] = {1, 0, -1, 0};
    static const uint16_t acts[4] = {
        PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
    };
    int best = -1;
    int32_t best_d = 0;
    int32_t from_d;
    int32_t line_x;
    int32_t line_y;
    int i;
    if (cardinal == NULL || rules == NULL || rules->next_step == NULL) {
        return 0;
    }
    if (in_live_window(view, sx, sy) && in_live_window(view, tx, ty)) {
        struct proto_action step;
        int rc;
        memset(&step, 0, sizeof step);
        rc = rules->next_step(view, sx, sy, tx, ty, &step);
        if (rc != 0) {
            return 0;
        }
        if (skip != 0 && step.action_id == skip) {
            int32_t nx = sx;
            int32_t ny = sy;
            step_coord(skip, &nx, &ny);
            if (!mask_cell(view, nx, ny)) {
                return 0;
            }
            memset(&step, 0, sizeof step);
            rc = rules->next_step(view, sx, sy, tx, ty, &step);
            if (rc != 0 || step.action_id == skip) {
                return 0;
            }
        }
        *cardinal = step.action_id;
        return 1;
    }
    if (!in_live_window(view, sx, sy)) {
        return 0;
    }
    {
        uint16_t cached = 0;
        if (agent_belief_first_step(agent_current_slot(), sx, sy, tx, ty, goal_id, self_id,
                                    &cached) == 0 &&
            cached != skip) {
            int32_t nx = sx;
            int32_t ny = sy;
            uint32_t terrain = 0;
            step_coord(cached, &nx, &ny);
            if (in_live_window(view, nx, ny) && live_terrain(view, nx, ny, &terrain) &&
                belief_walkable(terrain) && !other_object(view, nx, ny)) {
                *cardinal = cached;
                return 1;
            }
        }
    }
    from_d = torus_chebyshev(sx, sy, tx, ty);
    line_x = torus_delta(sx, tx);
    line_y = torus_delta(sy, ty);
    for (i = 0; i < 4; i++) {
        int32_t nx = sx + dxs[i];
        int32_t ny = sy + dys[i];
        uint32_t terrain = 0;
        int32_t dist;
        if (skip != 0 && acts[i] == skip) {
            continue;
        }
        if (!in_live_window(view, nx, ny)) {
            continue;
        }
        if (!live_terrain(view, nx, ny, &terrain) || !belief_walkable(terrain)) {
            continue;
        }
        if (other_object(view, nx, ny)) {
            continue;
        }
        dist = torus_chebyshev(nx, ny, tx, ty);
        if (dist > from_d) {
            continue;
        }
        if (best < 0 || dist < best_d ||
            (dist == best_d && keep_right_replaces(i, best, line_x, line_y))) {
            best = i;
            best_d = dist;
        }
    }
    if (best < 0) {
        return 0;
    }
    *cardinal = acts[best];
    return 1;
}

/* One empty walkable neighbor. Skip the banned cardinal. Skip the last
 * sent cardinal when another neighbor is open. The closest to the goal
 * wins. A tie keeps the right-hand side, then the left, then north, west,
 * south, east. The step may increase the distance.
 */
static int escape_cardinal(const struct agent_observed *view, int32_t sx, int32_t sy, int32_t tx,
                           int32_t ty, uint16_t skip, uint16_t last, uint16_t *cardinal) {
    static const int dxs[4] = {0, -1, 0, 1};
    static const int dys[4] = {1, 0, -1, 0};
    static const uint16_t acts[4] = {
        PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
    };
    int32_t line_x = torus_delta(sx, tx);
    int32_t line_y = torus_delta(sy, ty);
    int open[4];
    int n = 0;
    int best = -1;
    int32_t best_d = 0;
    int i;

    for (i = 0; i < 4; i++) {
        int32_t nx = sx + dxs[i];
        int32_t ny = sy + dys[i];
        uint32_t terrain = 0;
        if (skip != 0 && acts[i] == skip) {
            continue;
        }
        if (!in_live_window(view, nx, ny)) {
            continue;
        }
        if (!live_terrain(view, nx, ny, &terrain) || !belief_walkable(terrain)) {
            continue;
        }
        if (other_object(view, nx, ny)) {
            continue;
        }
        open[n++] = i;
    }
    if (n == 0) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        int dir = open[i];
        int32_t dist;
        if (n > 1 && last != 0 && acts[dir] == last) {
            continue;
        }
        dist = torus_chebyshev(sx + dxs[dir], sy + dys[dir], tx, ty);
        if (best < 0 || dist < best_d ||
            (dist == best_d && keep_right_replaces(dir, best, line_x, line_y))) {
            best = dir;
            best_d = dist;
        }
    }
    if (best < 0) {
        return 0;
    }
    *cardinal = acts[best];
    return 1;
}

/* 1 writes the cardinal to send. 0 sends nothing. Every think counts
   while the body stays inside STEER_HOME_REACH of its home cell. The
   eighth think sends one escape step and clears the count.
 */
static int steer_move(struct agent_observed *view, const struct agent_ruleset *rules,
                      uint64_t actor_id, uint64_t target, int32_t sx, int32_t sy, int32_t tx,
                      int32_t ty, uint16_t *cardinal) {
    int slot = agent_current_slot();
    struct steer_row *row;
    uint16_t skip = 0;
    uint16_t last = 0;
    uint16_t chosen = 0;
    uint64_t self_id;
    int have;

    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    self_id = object_for_actor(view, actor_id);
    pthread_mutex_lock(&steer_mu);
    row = steer_row(slot, actor_id);
    if (row->have_home == 0 ||
        torus_chebyshev(sx, sy, row->home_x, row->home_y) >= STEER_HOME_REACH) {
        row->home_x = sx;
        row->home_y = sy;
        row->have_home = 1;
        row->stall = 0;
    }
    if (row->ban_pending && cardinal_action(row->ban_action)) {
        skip = row->ban_action;
    }
    row->ban_action = 0;
    row->ban_pending = 0;
    last = row->last_action;
    pthread_mutex_unlock(&steer_mu);

    have = belief_cardinal(view, rules, sx, sy, tx, ty, target, self_id, skip, &chosen);
    pthread_mutex_lock(&steer_mu);
    row = steer_row(slot, actor_id);
    if (row->stall < 255) {
        row->stall++;
    }
    if (row->stall < STEER_STALL_CAP) {
        if (!have) {
            pthread_mutex_unlock(&steer_mu);
            return 0;
        }
        row->last_action = chosen;
        pthread_mutex_unlock(&steer_mu);
        *cardinal = chosen;
        return 1;
    }
    row->stall = 0;
    pthread_mutex_unlock(&steer_mu);
    if (!escape_cardinal(view, sx, sy, tx, ty, skip, last, cardinal)) {
        return 0;
    }
    pthread_mutex_lock(&steer_mu);
    row = steer_row(slot, actor_id);
    row->last_action = *cardinal;
    pthread_mutex_unlock(&steer_mu);
    return 1;
}

static int fill_token(struct proto_action *action, const char *token) {
    size_t n;
    if (token == NULL) {
        return 0;
    }
    n = strlen(token);
    if (n == 0 || n > PROTO_RESUME_TOKEN_MAX) {
        return 0;
    }
    action->token_len = (uint16_t)n;
    memcpy(action->resume_token, token, n);
    return 1;
}

static int queue_action(struct proto_action *action, const char *token) {
    uint64_t actor = 0;
    if (!self_actor(&actor)) {
        return -1;
    }
    action->seq = 0;
    action->actor_id = actor;
    action->token_len = 0;
    action->reserved1 = 0;
    memset(action->resume_token, 0, sizeof action->resume_token);
    if (!fill_token(action, token)) {
        return -1;
    }
    return agent_command_enqueue(action);
}

int agent_command_move_to(uint64_t object_id) {
    (void)object_id;
    return 2;
}

int agent_command_move_to_token(uint64_t object_id, const char *token) {
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int32_t sx = 0;
    int32_t sy = 0;
    int32_t tx = 0;
    int32_t ty = 0;
    int rc;
    if (agent_view_copy(&view) != 0) {
        return 2;
    }
    if (!find_object(&view, object_id, &tx, &ty) || !find_self(&view, &sx, &sy)) {
        return 2;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return 2;
    }
    memset(&step, 0, sizeof step);
    rc = rules->next_step(&view, sx, sy, tx, ty, &step);
    if (rc == 1) {
        return 1;
    }
    if (rc != 0) {
        return 2;
    }
    rc = queue_action(&step, token);
    if (rc < 0) {
        return 2;
    }
    return rc;
}

int agent_command_harvest(uint64_t object_id) {
    (void)object_id;
    return 4;
}

int agent_command_harvest_token(uint64_t object_id, const char *token) {
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int rc;
    if (agent_view_copy(&view) != 0) {
        return 4;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return 4;
    }
    memset(&step, 0, sizeof step);
    rc = rules->fill_harvest(&view, object_id, &step);
    if (rc != 0) {
        return 4;
    }
    rc = queue_action(&step, token);
    if (rc < 0) {
        return 4;
    }
    return rc == 0 ? 0 : 3;
}

int agent_command_deposit(uint64_t object_id) {
    (void)object_id;
    return 4;
}

int agent_command_deposit_token(uint64_t object_id, const char *token) {
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int rc;
    if (agent_view_copy(&view) != 0) {
        return 4;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return 4;
    }
    memset(&step, 0, sizeof step);
    rc = rules->fill_deposit(&view, object_id, &step);
    if (rc != 0) {
        return 4;
    }
    rc = queue_action(&step, token);
    if (rc < 0) {
        return 4;
    }
    return rc == 0 ? 0 : 3;
}

int agent_command_capability_actor(uint64_t actor_id, const char *text, const char *affordance,
                                   uint64_t target, const char *token) {
    int move = affordance != NULL && strcmp(affordance, "move-to") == 0;
    int harvest = affordance != NULL && strcmp(affordance, "harvest") == 0;
    int deposit = affordance != NULL && strcmp(affordance, "deposit") == 0;
    int bad = move ? 2 : 4;
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int32_t sx = 0;
    int32_t sy = 0;
    size_t n;
    int rc;
    if (!move && !harvest && !deposit) {
        return 4;
    }
    if (actor_id == 0 || text == NULL || token == NULL) {
        return bad;
    }
    n = strlen(text);
    if (n == 0 || n > PROTO_CAPABILITY_MAX ||
        !proto_capability_bytes_ok((const uint8_t *)text, (uint32_t)n)) {
        return bad;
    }
    memset(&step, 0, sizeof step);
    if (!fill_token(&step, token)) {
        return bad;
    }
    if (agent_view_copy_actor(actor_id, &view) != 0) {
        return bad;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return bad;
    }
    if (!find_actor_cell(&view, actor_id, &sx, &sy)) {
        return bad;
    }
    if (move) {
        int32_t tx = 0;
        int32_t ty = 0;
        int have = 0;
        uint16_t cardinal = 0;
        if (find_object(&view, target, &tx, &ty)) {
            have = 1;
        } else if (agent_belief_locate(agent_current_slot(), target, &tx, &ty) == 0) {
            have = 1;
        }
        /* Already adjacent on the torus sends nothing. Any farther
         * goal is one cardinal toward the cell this view or the
         * belief cache holds. The command does not name the id.
         */
        if (!have) {
            return bad;
        }
        if (torus_chebyshev(sx, sy, tx, ty) <= 1) {
            return 1;
        }
        if (!steer_move(&view, rules, actor_id, target, sx, sy, tx, ty, &cardinal)) {
            return bad;
        }
        step.seq = 0;
        step.actor_id = actor_id;
        step.action_id = cardinal;
        step.x = 0;
        step.y = 0;
        step.target_id = 0;
        step.reserved1 = 0;
        rc = agent_command_enqueue(&step);
        return rc == 0 ? 0 : bad;
    } else if (harvest) {
        int32_t tx = 0;
        int32_t ty = 0;
        if (!find_object(&view, target, &tx, &ty) ||
            !agent_afford_has(actor_id, (uint16_t)PROTO_ACTION_HARVEST, target)) {
            return 4;
        }
    } else if (!agent_cargo_is(actor_id)) {
        return 4;
    } else {
        struct proto_action probed;
        memset(&probed, 0, sizeof probed);
        if (rules->fill_deposit(&view, target, &probed) != 0) {
            return 4;
        }
    }
    step.seq = 0;
    step.actor_id = actor_id;
    step.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
    step.reserved1 = 0;
    rc = stage_capability(&step, (const uint8_t *)text, (uint32_t)n);
    if (rc == 1 || rc == 3) {
        return rc;
    }
    return rc == 0 ? 0 : bad;
}

int agent_command_flush_slot(int slot) {
    agent_alien_slot_set(slot);
    return agent_command_flush();
}

int agent_command_move_to_token_slot(int slot, uint64_t object_id, const char *token) {
    agent_alien_slot_set(slot);
    return agent_command_move_to_token(object_id, token);
}

int agent_command_harvest_token_slot(int slot, uint64_t object_id, const char *token) {
    agent_alien_slot_set(slot);
    return agent_command_harvest_token(object_id, token);
}

int agent_command_deposit_token_slot(int slot, uint64_t object_id, const char *token) {
    agent_alien_slot_set(slot);
    return agent_command_deposit_token(object_id, token);
}

int agent_command_capability_actor_slot(int slot, uint64_t actor_id, const char *text,
                                        const char *affordance, uint64_t target,
                                        const char *token) {
    agent_alien_slot_set(slot);
    return agent_command_capability_actor(actor_id, text, affordance, target, token);
}
