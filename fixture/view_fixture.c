/* One peer for the slice. It accepts a single agent login, sends one
   ruleset5 view, and records the commands. It does not link a ruleset. */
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

static int ax = 1;
static int ay = 1;
static uint64_t generation = 1;
static uint64_t sim_tick = 1;
static FILE *trace;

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

static void put_cell(struct proto_map_cell *cell, int x, int y) {
    memset(cell, 0, sizeof *cell);
    cell->x = x;
    cell->y = y;
    cell->material_id = (x == 2 && y != 9) ? PROTO_TERRAIN_WATER : PROTO_TERRAIN_PLAINS;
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
    struct proto_map_cell cells[100];
    struct proto_map_object objects[3];
    struct proto_view_names names;
    struct proto_view_affords affords;
    struct proto_view_afford_actor actor;
    struct proto_view_afford_action act;
    struct proto_afford_target target;
    struct proto_view_cargo cargo;
    struct proto_view_actions actions;
    uint16_t ids[5];
    uint8_t pad[2];
    int y;
    int x;
    int n = 0;
    memset(&snap, 0, sizeof snap);
    snap.generation = generation;
    snap.flags = 0;
    snap.cell_count = 100;
    snap.object_count = with_deer ? 3u : 2u;
    snap.ruleset_id = 5;
    snap.sim_tick = sim_tick;
    for (y = 0; y < 10; y++) {
        for (x = 0; x < 10; x++) {
            put_cell(&cells[n++], x, y);
        }
    }
    put_object(&objects[0], 100, ax, ay, 1, account, 1);
    if (with_deer) {
        put_object(&objects[1], 200, 8, 1, 10, 0, 0);
        put_object(&objects[2], 300, 0, 0, 20, 0, 0);
    } else {
        put_object(&objects[1], 300, 0, 0, 20, 0, 0);
    }
    memset(&names, 0, sizeof names);
    memset(&affords, 0, sizeof affords);
    affords.actor_count = 1;
    memset(&actor, 0, sizeof actor);
    actor.actor_id = account;
    actor.action_count = 1;
    memset(&act, 0, sizeof act);
    act.action_id = PROTO_ACTION_HARVEST;
    act.target_count = 1;
    memset(&target, 0, sizeof target);
    target.entity_id = 200;
    target.x = 8;
    target.y = 1;
    memset(&cargo, 0, sizeof cargo);
    cargo.account_id = account;
    cargo.count = 0;
    cargo.cap = PROTO_MAP5_CARGO_CAP;
    memset(&actions, 0, sizeof actions);
    actions.count = 5;
    ids[0] = PROTO_ACTION_W;
    ids[1] = PROTO_ACTION_A;
    ids[2] = PROTO_ACTION_S;
    ids[3] = PROTO_ACTION_D;
    ids[4] = PROTO_ACTION_HARVEST;
    memset(pad, 0, sizeof pad);
    if (send_frame(fd, PROTO_VIEW_SNAPSHOT, &snap, sizeof snap) != 0 ||
        send_all(fd, cells, sizeof cells) != 0 ||
        send_all(fd, objects, (size_t)snap.object_count * sizeof objects[0]) != 0 ||
        send_all(fd, &names, sizeof names) != 0 ||
        send_all(fd, &affords, sizeof affords) != 0 ||
        send_all(fd, &actor, sizeof actor) != 0 ||
        send_all(fd, &act, sizeof act) != 0 ||
        send_all(fd, &target, sizeof target) != 0 ||
        send_all(fd, &cargo, sizeof cargo) != 0 ||
        send_frame(fd, PROTO_VIEW_ACTIONS, &actions, sizeof actions) != 0 ||
        send_all(fd, ids, sizeof ids) != 0 ||
        send_all(fd, pad, sizeof pad) != 0) {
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

static int legal_step(uint16_t action, int *nx, int *ny) {
    *nx = ax;
    *ny = ay;
    if (action == PROTO_ACTION_W) {
        (*ny)++;
    } else if (action == PROTO_ACTION_A) {
        (*nx)--;
    } else if (action == PROTO_ACTION_S) {
        (*ny)--;
    } else if (action == PROTO_ACTION_D) {
        (*nx)++;
    } else {
        return 0;
    }
    if (*nx < 0 || *ny < 0 || *nx >= 10 || *ny >= 10) {
        return 0;
    }
    if (*nx == 2 && *ny != 9) {
        return 0;
    }
    return 1;
}

static int drop_deer;
static int delta_mode;

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int send_object_replace(int fd, uint64_t account, uint64_t gen, uint64_t base,
                               uint64_t world, int x, int y) {
    struct proto_frame frame;
    struct proto_view_delta hdr;
    struct proto_delta_op op;
    struct proto_map_object obj;
    uint8_t body[sizeof obj + 4u];
    uint16_t name_len = 0;
    uint16_t reserved = 0;

    memset(&hdr, 0, sizeof hdr);
    hdr.generation = gen;
    hdr.op_count = 1;
    hdr.ruleset_id = 5;
    hdr.sim_tick = gen;
    hdr.base_world_version = base;
    hdr.world_version = world;
    hdr.agent_version = world;
    memset(&op, 0, sizeof op);
    op.code = (uint16_t)PROTO_DELTA_OBJECT_REPLACE;
    op.nbytes = (uint32_t)sizeof body;
    put_object(&obj, 100, x, y, 1, account, 1);
    memset(body, 0, sizeof body);
    memcpy(body, &obj, sizeof obj);
    memcpy(body + sizeof obj, &name_len, sizeof name_len);
    memcpy(body + sizeof obj + sizeof name_len, &reserved, sizeof reserved);
    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)PROTO_VIEW_DELTA;
    frame.nbytes = (uint32_t)(sizeof hdr + sizeof op + sizeof body);
    if (send_all(fd, &frame, sizeof frame) != 0 || send_all(fd, &hdr, sizeof hdr) != 0 ||
        send_all(fd, &op, sizeof op) != 0 || send_all(fd, body, sizeof body) != 0) {
        return -1;
    }
    return 0;
}

/* One matching delta, then one whose base is stale. The worker asks
 * for a full snapshot once.
 */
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
        if (frame.type == PROTO_VIEW_COMMAND && frame.nbytes == sizeof(struct proto_view_command)) {
            struct proto_view_command cmd;
            if (read_full(fd, &cmd, sizeof cmd) != 0) {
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

static int handle_command(int fd, const struct proto_action *action, uint64_t account) {
    int nx;
    int ny;
    if (!proto_resume_token_ok(action->token_len)) {
        fprintf(stderr, "fixture: empty resume token\n");
        return -1;
    }
    fprintf(trace, "command %u %d %d %llu %llu %.*s\n", action->action_id, action->x, action->y,
            (unsigned long long)action->target_id, (unsigned long long)action->actor_id,
            (int)action->token_len, (const char *)action->resume_token);
    fflush(trace);
    if (drop_deer) {
        drop_deer = 0;
        generation++;
        sim_tick++;
        if (send_no_target(fd, action) != 0 || send_view(fd, account, 0) != 0) {
            return -1;
        }
        return 0;
    }
    if (action->action_id == PROTO_ACTION_HARVEST) {
        printf("done\n");
        fflush(stdout);
        return 1;
    }
    if (action->x != 0 || action->y != 0 || action->target_id != 1 || action->actor_id != account) {
        fprintf(stderr, "fixture: unexpected move fields\n");
    }
    if (!legal_step(action->action_id, &nx, &ny)) {
        fprintf(stderr, "fixture: illegal step %u from %d,%d\n", action->action_id, ax, ay);
        return 0;
    }
    ax = nx;
    ay = ny;
    generation++;
    sim_tick++;
    return send_view(fd, account, 1);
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
    } else if (argc != 2) {
        fprintf(stderr, "usage: view_fixture TRACE [--drop-deer|--delta]\n");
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
        listen(lfd, 1) != 0 ||
        getsockname(lfd, (struct sockaddr *)&addr, &len) != 0) {
        perror("listen");
        return 1;
    }
    printf("port %u\n", (unsigned)ntohs(addr.sin_port));
    fflush(stdout);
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
    if (send_hello(fd, account) != 0) {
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
    if (send_view(fd, account, 1) != 0) {
        return 1;
    }
    for (;;) {
        struct proto_view_command cmd;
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
        if (frame.type != PROTO_VIEW_COMMAND || frame.nbytes != sizeof cmd) {
            fprintf(stderr, "fixture: unexpected type %u\n", frame.type);
            return 1;
        }
        memset(&cmd, 0, sizeof cmd);
        if (read_full(fd, &cmd, sizeof cmd) != 0) {
            return 1;
        }
        rc = handle_command(fd, &cmd.action, account);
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
