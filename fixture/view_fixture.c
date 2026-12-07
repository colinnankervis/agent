/* One peer for the slice. It accepts a single agent login, sends one
   ruleset6 9 by 9 view, and records the commands. It does not link a ruleset. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "login/login.h"
#include "map/map.h"
#include "queue/queue.h"
#include "view/view.h"

_Static_assert(sizeof(struct proto_frame) == 16, "frame");
_Static_assert(sizeof(struct proto_login_key) == 32, "login key");
_Static_assert(sizeof(struct proto_view_hello) == 104, "hello");
_Static_assert(sizeof(struct proto_view_snapshot) == 56, "snapshot");
_Static_assert(sizeof(struct proto_map_cell) == 16, "cell");
_Static_assert(sizeof(struct proto_map_object) == 40, "object");
_Static_assert(sizeof(struct proto_view_command) == sizeof(struct proto_action), "command");

static const uint8_t TEST_KEY[32] = {
    1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32
};
static const uint8_t TEST_KEY2[32] = {
    33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48,
    49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64
};

static int ax = 1;
static int ay = 1;
static uint64_t generation = 1;
static uint64_t sim_tick = 1;
static int drop_deer;
static int have_cargo;
static int deer_present = 1;
static int delta_mode;
static int two_mode;
static FILE *trace;

/* Per connection. The file-scope names above stay the ones send_view
   and handle_capability already read. Do not macro them: a macro named
   generation would rewrite hdr.generation. */
struct scene {
    int ax;
    int ay;
    uint64_t generation;
    uint64_t sim_tick;
    int have_cargo;
    int deer_present;
};

static void scene_reset(struct scene *s) {
    s->ax = 1;
    s->ay = 1;
    s->generation = 1;
    s->sim_tick = 1;
    s->have_cargo = 0;
    s->deer_present = 1;
}

static void scene_load(const struct scene *s) {
    ax = s->ax;
    ay = s->ay;
    generation = s->generation;
    sim_tick = s->sim_tick;
    have_cargo = s->have_cargo;
    deer_present = s->deer_present;
}

static void scene_save(struct scene *s) {
    s->ax = ax;
    s->ay = ay;
    s->generation = generation;
    s->sim_tick = sim_tick;
    s->have_cargo = have_cargo;
    s->deer_present = deer_present;
}

static int send_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t wr = send(fd, p, n, MSG_NOSIGNAL);
        if (wr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (wr == 0) {
            return -1;
        }
        p += (size_t)wr;
        n -= (size_t)wr;
    }
    return 0;
}

static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t rd = recv(fd, p, n, 0);
        if (rd < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (rd == 0) {
            return -1;
        }
        p += (size_t)rd;
        n -= (size_t)rd;
    }
    return 0;
}

static uint64_t fixture_unit(void) {
    return PROTO_UNIT_ACTOR_BASE + 100ull;
}

static int send_frame(int fd, uint16_t type, const void *payload, uint32_t nbytes) {
    struct proto_frame frame;
    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = type;
    frame.nbytes = nbytes;
    if (send_all(fd, &frame, sizeof frame) != 0) {
        return -1;
    }
    if (nbytes != 0 && payload != NULL && send_all(fd, payload, nbytes) != 0) {
        return -1;
    }
    return 0;
}

static int send_birth(int fd) {
    struct proto_view_roster body;
    memset(&body, 0, sizeof body);
    body.op = PROTO_ROSTER_BIRTH;
    body.actor_id = fixture_unit();
    body.object_id = 100;
    return send_frame(fd, PROTO_VIEW_ROSTER, &body, (uint32_t)sizeof body);
}

static int take_caste(int fd) {
    struct proto_frame frame;
    struct proto_view_caste body;
    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    if (read_full(fd, &frame, sizeof frame) != 0 || read_full(fd, &body, sizeof body) != 0) {
        fprintf(stderr, "fixture: short caste\n");
        return -1;
    }
    if (frame.magic != PROTO_VIEW_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
        frame.type != (uint16_t)PROTO_VIEW_CASTE || frame.reserved != 0 ||
        frame.nbytes != (uint32_t)sizeof body || body.reserved != 0) {
        fprintf(stderr, "fixture: bad caste type %u nbytes %u\n", frame.type, frame.nbytes);
        return -1;
    }
    return 0;
}

static void put_cell(struct proto_map6_cell *cell, int x, int y) {
    memset(cell, 0, sizeof *cell);
    cell->x = x;
    cell->y = y;
    cell->terrain_id = (x == 2 && y != 8) ? PROTO_TERRAIN_WATER : PROTO_TERRAIN_PLAINS;
}

static void put_object(struct proto_map_object *obj, uint64_t id, int x, int y,
                       uint32_t designation, uint64_t actor, int mark) {
    memset(obj, 0, sizeof *obj);
    obj->object_id = id;
    obj->x = x;
    obj->y = y;
    obj->designation_id = designation;
    obj->agent_mark = (uint8_t)mark;
    obj->actor_id = actor;
}

static int send_view(int fd, uint64_t account, int with_deer) {
    struct proto_view_snapshot snap;
    struct proto_view6_window win;
    struct proto_map6_cell cells[81];
    struct proto_map_object objects[3];
    struct proto_view_names names;
    struct proto_view_affords affords;
    struct proto_view_afford_actor actor;
    struct proto_view_afford_action act;
    struct proto_view_afford_action deposit_act;
    struct proto_afford_target target;
    struct proto_afford_target deposit_target;
    struct proto_view_cargo cargo;
    struct proto_view_cargo_item item;
    struct proto_view_actions actions;
    uint16_t ids[6];
    int y;
    int x;
    int n = 0;
    uint64_t unit = fixture_unit();
    (void)account;
    if (send_birth(fd) != 0) {
        return -1;
    }
    memset(&snap, 0, sizeof snap);
    snap.generation = generation;
    snap.flags = 0;
    snap.cell_count = 81;
    snap.object_count = with_deer ? 3u : 2u;
    snap.ruleset_id = 6;
    snap.sim_tick = sim_tick;
    memset(&win, 0, sizeof win);
    for (y = 0; y < 9; y++) {
        for (x = 0; x < 9; x++) {
            put_cell(&cells[n++], x, y);
        }
    }
    put_object(&objects[0], 100, ax, ay, 1, unit, 1);
    if (with_deer) {
        put_object(&objects[1], 200, 8, 1, 10, 0, 0);
        put_object(&objects[2], 300, 0, 0, 20, 0, 0);
        /* The script deposits when this hall's pack is present and
         * its count is below cap. The flag is not that signal. */
        objects[2].flags = (uint32_t)PROTO_OBJECT_TAKES_ONE;
    } else {
        put_object(&objects[1], 300, 0, 0, 20, 0, 0);
        /* The script deposits when this hall's pack is present and
         * its count is below cap. The flag is not that signal. */
        objects[1].flags = (uint32_t)PROTO_OBJECT_TAKES_ONE;
    }
    memset(&names, 0, sizeof names);
    memset(&affords, 0, sizeof affords);
    affords.actor_count = 1;
    memset(&actor, 0, sizeof actor);
    actor.actor_id = unit;
    /* Legal actions are rebuilt from affordances. Harvest is always
     * offered. Deposit is offered once this body is carrying, aimed
     * at the cargo item on the hall cell.
     */
    actor.action_count = have_cargo ? 2u : 1u;
    memset(&act, 0, sizeof act);
    act.action_id = PROTO_ACTION_HARVEST;
    act.target_count = 1;
    memset(&target, 0, sizeof target);
    target.entity_id = 200;
    target.x = 8;
    target.y = 1;
    memset(&deposit_act, 0, sizeof deposit_act);
    deposit_act.action_id = (uint16_t)PROTO_ACTION_DEPOSIT;
    deposit_act.target_count = 1;
    memset(&deposit_target, 0, sizeof deposit_target);
    deposit_target.entity_id = 400;
    deposit_target.x = 0;
    deposit_target.y = 0;
    memset(&cargo, 0, sizeof cargo);
    cargo.account_id = unit;
    cargo.count = have_cargo ? 1u : 0u;
    cargo.cap = PROTO_MAP6_CARGO_CAP;
    memset(&item, 0, sizeof item);
    item.object_id = 400;
    item.designation_id = 11;
    item.quantity = 1;
    memset(&actions, 0, sizeof actions);
    actions.count = 6;
    ids[0] = PROTO_ACTION_W;
    ids[1] = PROTO_ACTION_A;
    ids[2] = PROTO_ACTION_S;
    ids[3] = PROTO_ACTION_D;
    ids[4] = PROTO_ACTION_HARVEST;
    ids[5] = PROTO_ACTION_DEPOSIT;
    if (send_frame(fd, PROTO_VIEW_SNAPSHOT, &snap, sizeof snap) != 0 ||
        send_all(fd, &win, sizeof win) != 0 ||
        send_all(fd, cells, sizeof cells) != 0 ||
        send_all(fd, objects, (size_t)snap.object_count * sizeof objects[0]) != 0 ||
        send_all(fd, &names, sizeof names) != 0 ||
        send_all(fd, &affords, sizeof affords) != 0 ||
        send_all(fd, &actor, sizeof actor) != 0 ||
        send_all(fd, &act, sizeof act) != 0 ||
        send_all(fd, &target, sizeof target) != 0) {
        return -1;
    }
    if (have_cargo &&
        (send_all(fd, &deposit_act, sizeof deposit_act) != 0 ||
         send_all(fd, &deposit_target, sizeof deposit_target) != 0)) {
        return -1;
    }
    if (send_all(fd, &cargo, sizeof cargo) != 0) {
        return -1;
    }
    if (have_cargo && send_all(fd, &item, sizeof item) != 0) {
        return -1;
    }
    {
        struct proto_view_containers boxes;
        struct proto_view_cargo hall;

        memset(&boxes, 0, sizeof boxes);
        memset(&hall, 0, sizeof hall);
        boxes.count = 1;
        hall.account_id = 300;
        hall.count = 0;
        hall.cap = PROTO_MAP6_CARGO_CAP;
        if (send_all(fd, &boxes, sizeof boxes) != 0 ||
            send_all(fd, &hall, sizeof hall) != 0) {
            return -1;
        }
    }
    if (send_frame(fd, PROTO_VIEW_ACTIONS, &actions, sizeof actions) != 0 ||
        send_all(fd, ids, sizeof ids) != 0) {
        return -1;
    }
    return 0;
}

static int send_hello(int fd, uint64_t account) {
    struct proto_view_hello hello;
    const char *name = "deer";
    memset(&hello, 0, sizeof hello);
    hello.token.account_id = account;
    hello.token.kind = PROTO_ACCOUNT_AGENT;
    hello.token.expires_unix = 0;
    hello.game_id = 1;
    hello.name_len = 4;
    memcpy(hello.name, name, 4);
    return send_frame(fd, PROTO_VIEW_HELLO, &hello, sizeof hello);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int send_object_replace(int fd, uint64_t account, uint64_t gen, uint64_t base,
                               uint64_t world, int x, int y) {
    struct proto_frame frame;
    struct proto_view_delta hdr;
    struct proto_view6_window win;
    struct proto_delta_op op;
    struct proto_map_object obj;
    uint8_t body[sizeof obj + 4u];
    uint16_t name_len = 0;
    uint16_t reserved = 0;
    uint64_t unit = fixture_unit();

    (void)account;
    if (send_birth(fd) != 0) {
        return -1;
    }
    memset(&hdr, 0, sizeof hdr);
    hdr.generation = gen;
    hdr.op_count = 1;
    hdr.ruleset_id = 6;
    hdr.sim_tick = gen;
    hdr.base_world_version = base;
    hdr.world_version = world;
    hdr.agent_version = world;
    memset(&op, 0, sizeof op);
    op.code = (uint16_t)PROTO_DELTA_OBJECT_REPLACE;
    op.nbytes = (uint32_t)sizeof body;
    put_object(&obj, 100, x, y, 1, unit, 1);
    memset(body, 0, sizeof body);
    memcpy(body, &obj, sizeof obj);
    memcpy(body + sizeof obj, &name_len, sizeof name_len);
    memcpy(body + sizeof obj + sizeof name_len, &reserved, sizeof reserved);
    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)PROTO_VIEW_DELTA;
    memset(&win, 0, sizeof win);
    frame.nbytes = (uint32_t)(sizeof hdr + sizeof win + sizeof op + sizeof body);
    if (send_all(fd, &frame, sizeof frame) != 0 || send_all(fd, &hdr, sizeof hdr) != 0 ||
        send_all(fd, &win, sizeof win) != 0 ||
        send_all(fd, &op, sizeof op) != 0 || send_all(fd, body, sizeof body) != 0) {
        return -1;
    }
    return 0;
}

/* One matching delta, then one whose base is stale. The worker asks
 * for a full snapshot once.
 */
static int take_commands(int fd, uint32_t nbytes, uint64_t account, int apply, int *rc_out);

static int run_delta(int fd, uint64_t account) {
    int requests = 0;
    int64_t deadline = mono_ms() + 5000;

    if (send_view(fd, account, 1) != 0 ||
        send_object_replace(fd, account, 2, 0, 1, 3, 1) != 0 ||
        send_object_replace(fd, account, 3, 0, 2, 4, 1) != 0) {
        return -1;
    }
    while (mono_ms() < deadline) {
        struct pollfd pfd;
        struct proto_frame frame;
        int left = (int)(deadline - mono_ms());
        int pr;

        if (left < 1) {
            break;
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, left);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (pr == 0) {
            break;
        }
        memset(&frame, 0, sizeof frame);
        if (read_full(fd, &frame, sizeof frame) != 0) {
            return -1;
        }
        if (frame.magic != PROTO_VIEW_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
            frame.reserved != 0) {
            fprintf(stderr, "fixture: bad frame\n");
            return -1;
        }
        if (frame.type == PROTO_VIEW_HEARTBEAT && frame.nbytes == 0) {
            continue;
        }
        if (frame.type == PROTO_VIEW_COMMANDS) {
            if (take_commands(fd, frame.nbytes, account, 0, NULL) != 0) {
                return -1;
            }
            continue;
        }
        if (frame.type == PROTO_VIEW_COMMAND && frame.nbytes == sizeof(struct proto_view_command)) {
            struct proto_view_command cmd;
            if (read_full(fd, &cmd, sizeof cmd) != 0) {
                return -1;
            }
            continue;
        }
        if (frame.type == PROTO_VIEW_CAPABILITY && frame.nbytes >= 1 &&
            frame.nbytes <= PROTO_CAPABILITY_ACTOR_HEADER + PROTO_CAPABILITY_MAX) {
            uint8_t body[PROTO_CAPABILITY_ACTOR_HEADER + PROTO_CAPABILITY_MAX];
            if (read_full(fd, body, frame.nbytes) != 0) {
                return -1;
            }
            continue;
        }
        if (frame.type == PROTO_VIEW_REQUEST_FULL && frame.nbytes == 0) {
            requests++;
            continue;
        }
        fprintf(stderr, "fixture: unexpected type %u\n", frame.type);
        return -1;
    }
    if (requests != 1) {
        fprintf(stderr, "fixture: request-full count %d\n", requests);
        return -1;
    }
    printf("delta ok\n");
    fflush(stdout);
    return 0;
}

/* Communication's connect-time ENTER result carries an empty token.
   The worker logs one resume echo mismatch and keeps the session. */
static int send_enter_echo(int fd, uint64_t account) {
    struct proto_view_result body;
    memset(&body, 0, sizeof body);
    body.actor_id = account;
    body.action_id = (uint16_t)PROTO_ACTION_ENTER;
    body.result_code = (uint16_t)PROTO_RESULT_OK;
    return send_frame(fd, PROTO_VIEW_RESULT, &body, sizeof body);
}

static int send_no_target(int fd, const struct proto_action *action) {
    struct proto_view_result body;
    uint16_t n;
    memset(&body, 0, sizeof body);
    body.seq = 1;
    body.actor_id = action->actor_id;
    body.target_id = action->target_id;
    body.action_id = action->action_id;
    body.result_code = (uint16_t)PROTO_RESULT_NO_TARGET;
    body.token_len = action->token_len;
    n = action->token_len;
    if (n > PROTO_RESUME_TOKEN_MAX) {
        n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
    }
    if (n != 0) {
        memcpy(body.resume_token, action->resume_token, n);
    }
    return send_frame(fd, PROTO_VIEW_RESULT, &body, sizeof body);
}

/* An applied capability. The token is the one the worker sent, so
 * the echo matches and does not add a resume-echo mismatch. */
static int send_ok_echo(int fd, uint64_t actor, uint64_t target, const char *token) {
    struct proto_view_result body;
    size_t len = strlen(token);
    memset(&body, 0, sizeof body);
    body.actor_id = actor;
    body.target_id = target;
    body.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
    body.result_code = (uint16_t)PROTO_RESULT_OK;
    if (len == 0 || len > PROTO_RESUME_TOKEN_MAX) {
        return -1;
    }
    body.token_len = (uint16_t)len;
    memcpy(body.resume_token, token, len);
    return send_frame(fd, PROTO_VIEW_RESULT, &body, sizeof body);
}

static int span_is(const uint8_t *p, uint32_t begin, uint32_t end, const char *lit) {
    size_t n = strlen(lit);
    return end - begin == n && memcmp(p + begin, lit, n) == 0;
}

static int sym_char(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == ':' || c == '/';
}

static int cap_fields(const uint8_t *p, uint32_t n, char *afford, size_t afford_cap,
                      uint64_t *target, char *token, size_t token_cap) {
    uint32_t i = 0;
    int got_aff = 0;
    int got_tgt = 0;
    int got_tok = 0;
    afford[0] = 0;
    token[0] = 0;
    *target = 0;
    while (i < n) {
        uint32_t begin;
        if (p[i] == '"') {
            i++;
            while (i < n && p[i] != '"') {
                if (p[i] == '\\') {
                    return -1;
                }
                i++;
            }
            if (i >= n) {
                return -1;
            }
            i++;
            continue;
        }
        if (!sym_char(p[i])) {
            i++;
            continue;
        }
        begin = i;
        while (i < n && sym_char(p[i])) {
            i++;
        }
        if (span_is(p, begin, i, ":affordance-id")) {
            uint32_t start;
            size_t len;
            while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
                i++;
            }
            if (i >= n || !sym_char(p[i])) {
                return -1;
            }
            start = i;
            while (i < n && sym_char(p[i])) {
                i++;
            }
            len = i - start;
            if (len + 1 > afford_cap) {
                return -1;
            }
            memcpy(afford, p + start, len);
            afford[len] = 0;
            got_aff = 1;
        } else if (!got_tgt && span_is(p, begin, i, ":target")) {
            uint64_t v = 0;
            int any = 0;
            while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
                i++;
            }
            while (i < n && p[i] >= '0' && p[i] <= '9') {
                v = v * 10u + (uint64_t)(p[i] - '0');
                any = 1;
                i++;
            }
            if (!any) {
                return -1;
            }
            *target = v;
            got_tgt = 1;
        } else if (span_is(p, begin, i, ":resume-token")) {
            uint32_t start;
            size_t len;
            while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
                i++;
            }
            if (i >= n || p[i] != '"') {
                return -1;
            }
            i++;
            start = i;
            while (i < n && p[i] != '"') {
                if (p[i] == '\\') {
                    return -1;
                }
                i++;
            }
            if (i >= n) {
                return -1;
            }
            len = i - start;
            i++;
            if (len + 1 > token_cap) {
                return -1;
            }
            memcpy(token, p + start, len);
            token[len] = 0;
            got_tok = 1;
        }
    }
    return (got_aff && got_tgt && got_tok) ? 0 : -1;
}

static int cheby(int x0, int y0, int x1, int y1) {
    int dx = x0 > x1 ? x0 - x1 : x1 - x0;
    int dy = y0 > y1 ? y0 - y1 : y1 - y0;
    return dx > dy ? dx : dy;
}

static int cell_blocked(int x, int y, int tx, int ty) {
    if (x == ax && y == ay) {
        return 0;
    }
    if (x == tx && y == ty) {
        return 0;
    }
    if (x == 2 && y != 8) {
        return 1;
    }
    if (deer_present && x == 8 && y == 1) {
        return 1;
    }
    if (x == 0 && y == 0) {
        return 1;
    }
    return 0;
}

/* One step toward the target. Neighbor order is north, west, south, east.
   0 wrote nx, ny. -1 no step. */
static int fixture_step(uint64_t target, int *nx, int *ny) {
    int tx;
    int ty;
    int parent[81];
    int queue[81];
    int qh = 0;
    int qt = 0;
    int start;
    int found = -1;
    static const int dxs[4] = {0, -1, 0, 1};
    static const int dys[4] = {1, 0, -1, 0};
    if (target == 200) {
        tx = 8;
        ty = 1;
    } else if (target == 300) {
        tx = 0;
        ty = 0;
    } else {
        return -1;
    }
    if (ax < 0 || ay < 0 || ax >= 9 || ay >= 9) {
        return -1;
    }
    start = ay * 9 + ax;
    memset(parent, 0xff, sizeof parent);
    parent[start] = start;
    queue[qt++] = start;
    while (qh < qt) {
        int cur = queue[qh++];
        int cx = cur % 9;
        int cy = cur / 9;
        int d;
        if (cur != start && cheby(cx, cy, tx, ty) <= 1 && !(cx == tx && cy == ty)) {
            found = cur;
            break;
        }
        for (d = 0; d < 4; d++) {
            int x = cx + dxs[d];
            int y = cy + dys[d];
            int ni;
            if (x < 0 || y < 0 || x >= 9 || y >= 9) {
                continue;
            }
            ni = y * 9 + x;
            if (parent[ni] != -1) {
                continue;
            }
            if (cell_blocked(x, y, tx, ty)) {
                continue;
            }
            if (x == tx && y == ty) {
                continue;
            }
            parent[ni] = cur;
            queue[qt++] = ni;
        }
    }
    if (found < 0) {
        return -1;
    }
    {
        int cur = found;
        int prev = parent[cur];
        int guard = 0;
        while (prev != start && guard++ < 100) {
            cur = prev;
            prev = parent[cur];
        }
        if (prev != start) {
            return -1;
        }
        *nx = cur % 9;
        *ny = cur / 9;
        if (*nx == tx && *ny == ty) {
            return -1;
        }
        return 0;
    }
}

static int handle_capability(int fd, const uint8_t *text, uint32_t n, uint64_t account) {
    char afford[32];
    char token[65];
    uint64_t target = 0;
    struct proto_action note;
    struct proto_capability_actor_header header;
    int nx;
    int ny;
    if (n < (uint32_t)sizeof header) {
        fprintf(stderr, "fixture: bad capability\n");
        return -1;
    }
    memset(&header, 0, sizeof header);
    memcpy(&header, text, sizeof header);
    if (header.magic != PROTO_CAPABILITY_ACTOR_MAGIC || header.reserved != 0) {
        fprintf(stderr, "fixture: bad capability\n");
        return -1;
    }
    text += sizeof header;
    n -= (uint32_t)sizeof header;
    if (cap_fields(text, n, afford, sizeof afford, &target, token, sizeof token) != 0) {
        fprintf(stderr, "fixture: bad capability\n");
        return -1;
    }
    fprintf(trace, "capability %s %llu %s\n", afford, (unsigned long long)target, token);
    fflush(trace);
    if (drop_deer) {
        size_t len = strlen(token);
        drop_deer = 0;
        deer_present = 0;
        generation++;
        sim_tick++;
        memset(&note, 0, sizeof note);
        note.actor_id = account;
        note.target_id = target;
        note.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
        if (len == 0 || len > PROTO_RESUME_TOKEN_MAX) {
            return -1;
        }
        note.token_len = (uint16_t)len;
        memcpy(note.resume_token, token, len);
        if (send_no_target(fd, &note) != 0 || send_view(fd, account, 0) != 0) {
            return -1;
        }
        return 0;
    }
    if (strcmp(afford, "move-to") == 0) {
        if (fixture_step(target, &nx, &ny) != 0) {
            fprintf(stderr, "fixture: no step toward %llu from %d,%d\n",
                    (unsigned long long)target, ax, ay);
            return -1;
        }
        ax = nx;
        ay = ny;
        generation++;
        sim_tick++;
        if (send_ok_echo(fd, header.actor_id, target, token) != 0) {
            return -1;
        }
        return send_view(fd, account, deer_present);
    }
    if (strcmp(afford, "harvest") == 0) {
        have_cargo = 1;
        generation++;
        sim_tick++;
        if (send_ok_echo(fd, header.actor_id, target, token) != 0) {
            return -1;
        }
        return send_view(fd, account, deer_present);
    }
    if (strcmp(afford, "deposit") == 0) {
        if (send_ok_echo(fd, header.actor_id, target, token) != 0) {
            return -1;
        }
        printf("done\n");
        fflush(stdout);
        return 1;
    }
    fprintf(stderr, "fixture: unknown affordance %s\n", afford);
    return -1;
}

/* Header plus sixteen entries, each a command entry and a sexp. */
#define FIXTURE_COMMANDS_MAX \
    ((uint32_t)sizeof(struct proto_view_commands) + \
     PROTO_ACTOR_CAP * ((uint32_t)sizeof(struct proto_view_command_entry) + \
                        PROTO_CAPABILITY_MAX))

/* One PROTO_VIEW_COMMANDS payload is already framed. Each entry's
 * actor header is the tail of proto_view_command_entry and the
 * s-expression follows it, which is the caste capability
 * handle_capability reads. apply 0 checks the lengths and drops
 * the bytes. A positive handle_capability result is kept in rc_out.
 */
static int take_commands(int fd, uint32_t nbytes, uint64_t account, int apply, int *rc_out) {
    uint8_t *raw;
    struct proto_view_commands hdr;
    uint32_t off;
    uint32_t i;
    int rc = 0;

    if (rc_out != NULL) {
        *rc_out = 0;
    }
    if (nbytes < (uint32_t)sizeof hdr || nbytes > FIXTURE_COMMANDS_MAX) {
        fprintf(stderr, "fixture: bad commands\n");
        return -1;
    }
    raw = malloc(nbytes);
    if (raw == NULL) {
        return -1;
    }
    if (read_full(fd, raw, nbytes) != 0) {
        free(raw);
        return -1;
    }
    memset(&hdr, 0, sizeof hdr);
    memcpy(&hdr, raw, sizeof hdr);
    if (hdr.reserved != 0 || hdr.count == 0 || hdr.count > PROTO_ACTOR_CAP) {
        fprintf(stderr, "fixture: bad commands\n");
        free(raw);
        return -1;
    }
    off = (uint32_t)sizeof hdr;
    for (i = 0; i < hdr.count; i++) {
        struct proto_view_command_entry entry;
        const uint8_t *span;
        int one;

        if (off + (uint32_t)sizeof entry > nbytes) {
            fprintf(stderr, "fixture: bad commands\n");
            free(raw);
            return -1;
        }
        span = raw + off;
        memset(&entry, 0, sizeof entry);
        memcpy(&entry, span, sizeof entry);
        off += (uint32_t)sizeof entry;
        if (entry.reserved != 0 ||
            entry.header.magic != PROTO_CAPABILITY_ACTOR_MAGIC ||
            entry.header.reserved != 0 ||
            entry.nbytes == 0 || entry.nbytes > PROTO_CAPABILITY_MAX ||
            off + entry.nbytes > nbytes) {
            fprintf(stderr, "fixture: bad commands\n");
            free(raw);
            return -1;
        }
        if (apply) {
            one = handle_capability(fd,
                                    span + offsetof(struct proto_view_command_entry, header),
                                    (uint32_t)sizeof entry.header + entry.nbytes, account);
            if (one < 0) {
                free(raw);
                return -1;
            }
            if (one > 0) {
                rc = one;
            }
        }
        off += entry.nbytes;
    }
    if (off != nbytes) {
        fprintf(stderr, "fixture: bad commands\n");
        free(raw);
        return -1;
    }
    free(raw);
    if (rc_out != NULL) {
        *rc_out = rc;
    }
    return 0;
}

struct peer {
    int fd;
    uint64_t account;
    int key_id;
    int done;
    struct scene scene;
};

static int accept_agent(int lfd, struct peer *peer) {
    struct proto_frame frame;
    struct proto_login_key body;
    int fd;
    int key_id = 0;
    uint64_t account = 0;
    fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        perror("accept");
        return -1;
    }
    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    if (read_full(fd, &frame, sizeof frame) != 0 || read_full(fd, &body, sizeof body) != 0) {
        fprintf(stderr, "fixture: short login\n");
        close(fd);
        return -1;
    }
    if (frame.magic != PROTO_LOGIN_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
        frame.type != PROTO_LOGIN_AGENT || frame.nbytes != sizeof body || frame.reserved != 0) {
        fprintf(stderr, "fixture: bad login type %u nbytes %u\n", frame.type, frame.nbytes);
        close(fd);
        return -1;
    }
    if (memcmp(body.key, TEST_KEY, sizeof TEST_KEY) == 0) {
        key_id = 1;
        account = PROTO_AGENT_ACTOR_BASE + 1ull;
    } else if (memcmp(body.key, TEST_KEY2, sizeof TEST_KEY2) == 0) {
        key_id = 2;
        account = PROTO_AGENT_ACTOR_BASE + 2ull;
    } else {
        fprintf(stderr, "fixture: unknown key\n");
        close(fd);
        return -1;
    }
    if (send_hello(fd, account) != 0 || take_caste(fd) != 0) {
        close(fd);
        return -1;
    }
    /* Load waits until a post-hello frame marks the belief phase.
     * A flag-clear session has no account frame. This heartbeat is
     * that mark. The view still waits for go.
     */
    if (send_frame(fd, PROTO_VIEW_HEARTBEAT, NULL, 0) != 0) {
        close(fd);
        return -1;
    }
    fprintf(trace, "login 2\n");
    fflush(trace);
    peer->fd = fd;
    peer->account = account;
    peer->key_id = key_id;
    peer->done = 0;
    scene_reset(&peer->scene);
    return 0;
}

static int wait_closed(int fd, int timeout_ms) {
    int64_t deadline = mono_ms() + timeout_ms;
    while (mono_ms() < deadline) {
        struct pollfd pfd;
        char buf[64];
        int left = (int)(deadline - mono_ms());
        int pr;
        ssize_t n;
        if (left < 0) {
            left = 0;
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, left);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (pr == 0) {
            continue;
        }
        n = recv(fd, buf, sizeof buf, 0);
        if (n == 0) {
            return 0;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
    }
    fprintf(stderr, "fixture: slot 0 did not drop\n");
    return -1;
}

/* Two logins, then the first key drops and is replaced, then both harvest. */
static int run_two(int lfd) {
    struct peer peers[2];
    int key1 = -1;
    int i;
    char line[16];
    int finished = 0;
    memset(peers, 0, sizeof peers);
    if (accept_agent(lfd, &peers[0]) != 0 || accept_agent(lfd, &peers[1]) != 0) {
        return 1;
    }
    if (peers[0].key_id == peers[1].key_id) {
        fprintf(stderr, "fixture: both logins used one key\n");
        return 1;
    }
    key1 = peers[0].key_id == 1 ? 0 : 1;
    if (wait_closed(peers[key1].fd, 30000) != 0) {
        return 1;
    }
    close(peers[key1].fd);
    if (accept_agent(lfd, &peers[key1]) != 0) {
        return 1;
    }
    if (peers[key1].key_id != 1) {
        fprintf(stderr, "fixture: replacement was not the first key\n");
        return 1;
    }
    fprintf(trace, "hello\n");
    fflush(trace);
    printf("hello\n");
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin) || strncmp(line, "go", 2) != 0) {
        fprintf(stderr, "fixture: expected go\n");
        return 1;
    }
    for (i = 0; i < 2; i++) {
        scene_load(&peers[i].scene);
        if (send_view(peers[i].fd, peers[i].account, 1) != 0 ||
            send_enter_echo(peers[i].fd, peers[i].account) != 0) {
            return 1;
        }
        scene_save(&peers[i].scene);
    }
    while (finished < 2) {
        struct pollfd pfds[2];
        int pr;
        for (i = 0; i < 2; i++) {
            pfds[i].fd = peers[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        pr = poll(pfds, 2, 60000);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            return 1;
        }
        if (pr == 0) {
            fprintf(stderr, "fixture: harvest timed out\n");
            return 1;
        }
        for (i = 0; i < 2; i++) {
            struct proto_frame frame;
            int rc = 0;
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            memset(&frame, 0, sizeof frame);
            if (read_full(peers[i].fd, &frame, sizeof frame) != 0) {
                fprintf(stderr, "fixture: peer %d closed early\n", i);
                return 1;
            }
            if (frame.magic != PROTO_VIEW_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
                frame.reserved != 0) {
                fprintf(stderr, "fixture: bad frame\n");
                return 1;
            }
            if (frame.type == PROTO_VIEW_HEARTBEAT && frame.nbytes == 0) {
                continue;
            }
            if (frame.type == PROTO_VIEW_COMMANDS) {
                if (peers[i].done) {
                    uint8_t junk[256];
                    uint32_t left = frame.nbytes;
                    while (left > 0) {
                        size_t take = left < sizeof junk ? left : sizeof junk;
                        if (read_full(peers[i].fd, junk, take) != 0) {
                            return 1;
                        }
                        left -= (uint32_t)take;
                    }
                    continue;
                }
                scene_load(&peers[i].scene);
                if (take_commands(peers[i].fd, frame.nbytes, peers[i].account, 1, &rc) != 0) {
                    return 1;
                }
                scene_save(&peers[i].scene);
            } else if (frame.type != PROTO_VIEW_CAPABILITY || frame.nbytes == 0 ||
                       frame.nbytes > PROTO_CAPABILITY_ACTOR_HEADER + PROTO_CAPABILITY_MAX) {
                fprintf(stderr, "fixture: unexpected type %u\n", frame.type);
                return 1;
            } else {
                uint8_t body[PROTO_CAPABILITY_ACTOR_HEADER + PROTO_CAPABILITY_MAX];
                if (read_full(peers[i].fd, body, frame.nbytes) != 0) {
                    return 1;
                }
                if (peers[i].done) {
                    continue;
                }
                scene_load(&peers[i].scene);
                rc = handle_capability(peers[i].fd, body, frame.nbytes, peers[i].account);
                scene_save(&peers[i].scene);
            }
            if (rc < 0) {
                return 1;
            }
            if (rc > 0) {
                peers[i].done = 1;
                finished++;
            }
        }
    }
    fclose(trace);
    return 0;
}

int main(int argc, char **argv) {
    int lfd;
    int fd;
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    struct proto_frame frame;
    struct proto_login_key body;
    uint64_t account = PROTO_AGENT_ACTOR_BASE + 1ull;
    char line[16];
    if (argc == 3 && strcmp(argv[2], "--drop-deer") == 0) {
        drop_deer = 1;
    } else if (argc == 3 && strcmp(argv[2], "--delta") == 0) {
        delta_mode = 1;
    } else if (argc == 3 && strcmp(argv[2], "--two") == 0) {
        two_mode = 1;
    } else if (argc != 2) {
        fprintf(stderr, "usage: view_fixture TRACE [--drop-deer|--delta|--two]\n");
        return 2;
    }
    trace = fopen(argv[1], "w");
    if (!trace) {
        perror("trace");
        return 1;
    }
    lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        perror("socket");
        return 1;
    }
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(lfd, two_mode ? 2 : 1) != 0 ||
        getsockname(lfd, (struct sockaddr *)&addr, &len) != 0) {
        perror("listen");
        return 1;
    }
    printf("port %u\n", (unsigned)ntohs(addr.sin_port));
    fflush(stdout);
    if (two_mode) {
        int rc = run_two(lfd);
        close(lfd);
        return rc;
    }
    fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        perror("accept");
        return 1;
    }
    close(lfd);
    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    if (read_full(fd, &frame, sizeof frame) != 0 || read_full(fd, &body, sizeof body) != 0) {
        fprintf(stderr, "fixture: short login\n");
        return 1;
    }
    if (frame.magic != PROTO_LOGIN_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
        frame.type != PROTO_LOGIN_AGENT || frame.nbytes != sizeof body || frame.reserved != 0 ||
        memcmp(body.key, TEST_KEY, sizeof TEST_KEY) != 0) {
        fprintf(stderr, "fixture: bad login type %u nbytes %u\n", frame.type, frame.nbytes);
        return 1;
    }
    fprintf(trace, "hello\n");
    fprintf(trace, "login 2\n");
    fflush(trace);
    if (send_hello(fd, account) != 0 || take_caste(fd) != 0) {
        return 1;
    }
    /* Load waits until a post-hello frame marks the belief phase.
     * A flag-clear session has no account frame. This heartbeat is
     * that mark. The view still waits for go.
     */
    if (send_frame(fd, PROTO_VIEW_HEARTBEAT, NULL, 0) != 0) {
        return 1;
    }
    printf("hello\n");
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin) || strncmp(line, "go", 2) != 0) {
        fprintf(stderr, "fixture: expected go\n");
        return 1;
    }
    if (delta_mode) {
        if (run_delta(fd, account) != 0) {
            return 1;
        }
        fclose(trace);
        return 0;
    }
    if (send_view(fd, account, 1) != 0 || send_enter_echo(fd, account) != 0) {
        return 1;
    }
    for (;;) {
        int rc;
        memset(&frame, 0, sizeof frame);
        if (read_full(fd, &frame, sizeof frame) != 0) {
            break;
        }
        if (frame.magic != PROTO_VIEW_MAGIC || frame.version != (uint16_t)PROTO_LAYOUT_VERSION ||
            frame.reserved != 0) {
            fprintf(stderr, "fixture: bad frame\n");
            return 1;
        }
        if (frame.type == PROTO_VIEW_HEARTBEAT && frame.nbytes == 0) {
            continue;
        }
        if (frame.type == PROTO_VIEW_COMMANDS) {
            if (take_commands(fd, frame.nbytes, account, 1, &rc) != 0) {
                return 1;
            }
        } else if (frame.type != PROTO_VIEW_CAPABILITY || frame.nbytes == 0 ||
                   frame.nbytes > PROTO_CAPABILITY_ACTOR_HEADER + PROTO_CAPABILITY_MAX) {
            fprintf(stderr, "fixture: unexpected type %u\n", frame.type);
            return 1;
        } else {
            uint8_t body[PROTO_CAPABILITY_ACTOR_HEADER + PROTO_CAPABILITY_MAX];
            if (read_full(fd, body, frame.nbytes) != 0) {
                return 1;
            }
            rc = handle_capability(fd, body, frame.nbytes, account);
        }
        if (rc < 0) {
            return 1;
        }
        if (rc > 0) {
            /* Stay up until the worker closes, so the host does not respawn. */
            for (;;) {
                char junk[256];
                ssize_t rd = recv(fd, junk, sizeof junk, 0);
                if (rd <= 0) {
                    fclose(trace);
                    return 0;
                }
            }
        }
    }
    fclose(trace);
    return 0;
}
