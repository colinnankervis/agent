/* Pool thread copies the published view, drops map_mu, asks the
   ruleset for one action, then enqueues that POD. The socket thread
   owns the fd and is the only sender. */
#include "belief.h"
#include "layer.h"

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

static int self_actor(uint64_t *actor) {
    struct agent_observed view;
    if (agent_view_copy(&view) != 0) {
        return 0;
    }
    return agent_roster_self(&view, NULL, NULL, actor);
}

static int fill_token(struct proto_action *action, const char *token);

static int32_t torus_gap(int32_t a, int32_t b) {
    int32_t world = (int32_t)BELIEF_WORLD_SIDE;
    int32_t d;

    a = belief_wrap(a, (uint16_t)BELIEF_LEAF_SIDE, (uint16_t)BELIEF_LEAVES_WIDE);
    b = belief_wrap(b, (uint16_t)BELIEF_LEAF_SIDE, (uint16_t)BELIEF_LEAVES_WIDE);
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

/* 0 when the leaf cannot be named. Those goals stay on the
 * capability path.
 */
static int leaves_differ(int32_t sx, int32_t sy, int32_t tx, int32_t ty) {
    uint32_t a = 0;
    uint32_t b = 0;

    if (belief_leaf_index(sx, sy, (uint16_t)BELIEF_LEAF_SIDE, (uint16_t)BELIEF_LEAVES_WIDE, &a) !=
        0) {
        return 0;
    }
    if (belief_leaf_index(tx, ty, (uint16_t)BELIEF_LEAF_SIDE, (uint16_t)BELIEF_LEAVES_WIDE, &b) !=
        0) {
        return 0;
    }
    return a != b;
}

/* 1 when some object other than the mover stands on this world cell.
 * Cargo is already absent from the window. The goal is not exempt.
 */
static int cell_holds_other(const struct agent_observed *view, int32_t x, int32_t y,
                            uint64_t actor_id) {
    uint32_t i;

    for (i = 0; i < view->object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (view->objects[i].x != x || view->objects[i].y != y) {
            continue;
        }
        if (actor_id != 0 && view->objects[i].actor_id == actor_id) {
            continue;
        }
        return 1;
    }
    return 0;
}

static int cell_terrain(const struct agent_observed *view, int32_t x, int32_t y,
                        uint32_t *terrain) {
    uint32_t i;

    for (i = 0; i < view->cell_count && i < PROTO_VIEW_MAX_CELLS; i++) {
        if (view->cells[i].x != x || view->cells[i].y != y) {
            continue;
        }
        *terrain = view->cells[i].material_id;
        return 1;
    }
    return 0;
}

static int send_cardinal(uint64_t actor_id, uint16_t action_id, const char *token) {
    struct proto_action action;
    int rc;

    memset(&action, 0, sizeof action);
    action.actor_id = actor_id;
    action.action_id = action_id;
    if (!fill_token(&action, token)) {
        return 2;
    }
    rc = agent_command_enqueue(&action);
    if (rc == 0 || rc == 3) {
        return rc;
    }
    return 2;
}

/* One step that stays inside the published window. North, west,
 * south, then east. Skip a cell that holds another object, and
 * skip a cell farther from the goal on the torus. An equal
 * distance may replace a blocked closer cell. Already adjacent
 * sends nothing.
 */
static int other_leaf_step(const struct agent_observed *view, uint64_t actor_id, int32_t sx,
                           int32_t sy, int32_t tx, int32_t ty, const char *token) {
    static const int dxs[4] = {0, -1, 0, 1};
    static const int dys[4] = {1, 0, -1, 0};
    static const uint16_t ids[4] = {PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S,
                                    PROTO_ACTION_D};
    int best = -1;
    int32_t best_d = 0;
    int32_t current;
    int i;

    current = torus_chebyshev(sx, sy, tx, ty);
    if (current <= 1) {
        return 1;
    }
    for (i = 0; i < 4; i++) {
        int32_t dx = sx + dxs[i];
        int32_t dy = sy + dys[i];
        uint32_t terrain = 0;
        int32_t dist;

        if (!cell_terrain(view, dx, dy, &terrain) || !belief_walkable(terrain)) {
            continue;
        }
        if (cell_holds_other(view, dx, dy, actor_id)) {
            continue;
        }
        dist = torus_chebyshev(dx, dy, tx, ty);
        if (dist > current) {
            continue;
        }
        if (best < 0 || dist < best_d) {
            best = i;
            best_d = dist;
        }
    }
    if (best < 0) {
        return 2;
    }
    return send_cardinal(actor_id, ids[best], token);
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
        struct proto_action probed;

        if (find_object(&view, target, &tx, &ty)) {
            have = 1;
        } else if (agent_belief_locate(agent_current_slot(), target, &tx, &ty) == 0) {
            have = 1;
        }
        if (have && leaves_differ(sx, sy, tx, ty)) {
            return other_leaf_step(&view, actor_id, sx, sy, tx, ty, token);
        }
        /* Already adjacent returns 1 and sends nothing. Any other
         * local result, including a window with no step, is sent.
         * The server searches the body's leaf. An id that cannot
         * be located is sent the same way.
         */
        if (find_object(&view, target, &tx, &ty)) {
            memset(&probed, 0, sizeof probed);
            rc = rules->next_step(&view, sx, sy, tx, ty, &probed);
            if (rc == 1) {
                return 1;
            }
        }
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
