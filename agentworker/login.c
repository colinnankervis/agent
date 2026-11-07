/* View socket. This thread owns the fd. It logs in with the .key file,
   parses the view stream, and publishes map snapshots. It does not
   enter Lisp, MariaDB, or the ring. */
#include "agent.h"
#include "layer.h"
#include "log_line.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "login/login.h"
#include "view/view.h"

#define RX_CAP (1024u * 1024u)
#define HEARTBEAT_MS 60000

enum {
    ST_FRAME = 0,
    ST_HELLO,
    ST_SKIP,
    ST_REJECT,
    ST_RESULT,
    ST_SNAP,
    ST_CELLS,
    ST_OBJECTS,
    ST_TAIL,
    ST_AFRAME,
    ST_AIDS,
    ST_DELTA
};

static pthread_mutex_t hello_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hello_cv;
static int hello_ready;
static int hello_ok;
static int login_failed;
static int session_stop;
static int thread_up;
static pthread_t socket_thread;
static pthread_mutex_t start_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t start_cv = PTHREAD_COND_INITIALIZER;
static int start_go;

static int login_type;
static char identity[32];
static int sock = -1;
static int hello_flag;
static int close_before_hello;
static int login_said;
static int64_t next_hb;

static uint8_t rx_buf[RX_CAP];
static size_t rx_len;
static size_t rx_off;
static int rx_state;
static size_t skip_left;
static struct proto_frame rx_frame;
static struct proto_view_snapshot rx_snap;
static struct agent_observed rx_view;
static struct agent_observed rx_hold;
static int hold_on;
static const struct agent_ruleset *active_rules;
static uint32_t act_count;
static uint8_t delta_buf[sizeof(struct proto_view_delta) + PROTO_DELTA_MAX];
static size_t delta_fill;
static size_t delta_need;

void agent_block_signals(void) {
    sigset_t set;
    sigfillset(&set);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void hello_broadcast(int ok) {
    pthread_mutex_lock(&hello_mu);
    if (ok) {
        hello_ok = 1;
    } else {
        login_failed = 1;
    }
    pthread_cond_broadcast(&hello_cv);
    pthread_mutex_unlock(&hello_mu);
}

static int have_bytes(size_t n) {
    return rx_len - rx_off >= n;
}

static int pull(void *dst, size_t n) {
    if (!have_bytes(n)) {
        return 0;
    }
    if (dst && n != 0) {
        memcpy(dst, rx_buf + rx_off, n);
    }
    rx_off += n;
    return 1;
}

static void compact_rx(void) {
    if (rx_off == 0) {
        return;
    }
    if (rx_off > rx_len) {
        rx_off = rx_len;
    }
    memmove(rx_buf, rx_buf + rx_off, rx_len - rx_off);
    rx_len -= rx_off;
    rx_off = 0;
}

static int send_all(const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t wr;
        if (session_stop) {
            return -1;
        }
        wr = send(sock, p, n, MSG_NOSIGNAL);
        if (wr < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                pfd.fd = sock;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                if (poll(&pfd, 1, 200) < 0 && errno != EINTR) {
                    return -1;
                }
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

static int request_full(void) {
    struct proto_frame frame;

    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)PROTO_VIEW_REQUEST_FULL;
    (void)agent_log(1, "request-full");
    worker_note("request-full\n");
    return send_all(&frame, sizeof frame);
}

static int send_heartbeat(void) {
    struct proto_frame frame;
    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = PROTO_VIEW_HEARTBEAT;
    frame.nbytes = 0;
    return send_all(&frame, sizeof frame);
}

#define SENT_CAP 32u
#define ECHO_CAP 8u

struct sent_token {
    uint16_t len;
    uint8_t bytes[PROTO_RESUME_TOKEN_MAX];
};

struct echo_item {
    int kind;
    int code;
    uint16_t len;
    uint8_t bytes[PROTO_RESUME_TOKEN_MAX];
    uint64_t world_version;
    uint64_t agent_version;
};

static pthread_mutex_t echo_mu = PTHREAD_MUTEX_INITIALIZER;
static struct sent_token sent_tok[SENT_CAP];
static uint32_t sent_i;
static uint32_t sent_n;
static struct echo_item echoes[ECHO_CAP];
static uint32_t echo_r;
static uint32_t echo_w;
static uint32_t echo_n;

static void remember_sent(const struct proto_action *action) {
    struct sent_token *slot;
    uint16_t n;
    pthread_mutex_lock(&echo_mu);
    slot = &sent_tok[sent_i % SENT_CAP];
    n = action->token_len;
    if (n > PROTO_RESUME_TOKEN_MAX) {
        n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
    }
    memset(slot, 0, sizeof *slot);
    slot->len = n;
    if (n != 0) {
        memcpy(slot->bytes, action->resume_token, n);
    }
    sent_i++;
    if (sent_n < SENT_CAP) {
        sent_n++;
    }
    pthread_mutex_unlock(&echo_mu);
}

static int token_was_sent(const uint8_t *bytes, uint16_t len) {
    uint32_t i;
    int found = 0;
    if (len == 0 || len > PROTO_RESUME_TOKEN_MAX) {
        return 0;
    }
    pthread_mutex_lock(&echo_mu);
    for (i = 0; i < sent_n; i++) {
        uint32_t idx = (sent_i - 1u - i) % SENT_CAP;
        if (sent_tok[idx].len == len && memcmp(sent_tok[idx].bytes, bytes, len) == 0) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&echo_mu);
    return found;
}

static void push_echo(int kind, int code, const uint8_t *bytes, uint16_t len,
                       uint64_t world_version, uint64_t agent_version) {
    struct echo_item *slot;
    uint16_t n = len;
    int match;
    if (n > PROTO_RESUME_TOKEN_MAX) {
        n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
    }
    match = token_was_sent(bytes, n) && len == n;
    if (!match) {
        worker_note("resume echo mismatch\n");
    }
    pthread_mutex_lock(&echo_mu);
    if (echo_n == ECHO_CAP) {
        echo_r = (echo_r + 1u) % ECHO_CAP;
        echo_n--;
    }
    slot = &echoes[echo_w];
    memset(slot, 0, sizeof *slot);
    slot->kind = kind;
    slot->code = code;
    slot->len = len;
    slot->world_version = world_version;
    slot->agent_version = agent_version;
    if (n != 0 && bytes != NULL) {
        memcpy(slot->bytes, bytes, n);
    }
    echo_w = (echo_w + 1u) % ECHO_CAP;
    echo_n++;
    pthread_mutex_unlock(&echo_mu);
}

int agent_echo_take(char *dst, int dst_len, int *token_len, int *kind, int *code,
                    uint64_t *world_version, uint64_t *agent_version) {
    struct echo_item item;
    uint16_t n;
    if (dst == NULL || dst_len < 2 || token_len == NULL || kind == NULL || code == NULL ||
        world_version == NULL || agent_version == NULL) {
        return 0;
    }
    pthread_mutex_lock(&echo_mu);
    if (echo_n == 0) {
        pthread_mutex_unlock(&echo_mu);
        return 0;
    }
    item = echoes[echo_r];
    echo_r = (echo_r + 1u) % ECHO_CAP;
    echo_n--;
    pthread_mutex_unlock(&echo_mu);
    n = item.len;
    if (n > PROTO_RESUME_TOKEN_MAX) {
        n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
    }
    if ((int)n >= dst_len) {
        n = (uint16_t)(dst_len - 1);
    }
    if (n != 0) {
        memcpy(dst, item.bytes, n);
    }
    dst[n] = '\0';
    *token_len = (int)item.len;
    *kind = item.kind;
    *code = item.code;
    *world_version = item.world_version;
    *agent_version = item.agent_version;
    return 1;
}

static int send_command(const struct agent_outbound *item) {
    if (item->capability) {
        struct proto_frame frame;
        uint8_t msg[sizeof frame + PROTO_CAPABILITY_MAX];
        if (item->text_len == 0 || item->text_len > PROTO_CAPABILITY_MAX ||
            !proto_capability_bytes_ok(item->text, item->text_len)) {
            return -1;
        }
        memset(&frame, 0, sizeof frame);
        frame.magic = PROTO_VIEW_MAGIC;
        frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
        frame.type = (uint16_t)PROTO_VIEW_CAPABILITY;
        frame.nbytes = item->text_len;
        remember_sent(&item->action);
        memcpy(msg, &frame, sizeof frame);
        memcpy(msg + sizeof frame, item->text, item->text_len);
        return send_all(msg, sizeof frame + item->text_len);
    }
    {
        struct proto_frame frame;
        struct proto_view_command cmd;
        uint8_t msg[sizeof frame + sizeof cmd];
        memset(&frame, 0, sizeof frame);
        memset(&cmd, 0, sizeof cmd);
        frame.magic = PROTO_VIEW_MAGIC;
        frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
        frame.type = PROTO_VIEW_COMMAND;
        frame.nbytes = (uint32_t)sizeof cmd;
        cmd.action = item->action;
        cmd.action.seq = 0;
        remember_sent(&cmd.action);
        memcpy(msg, &frame, sizeof frame);
        memcpy(msg + sizeof frame, &cmd, sizeof cmd);
        return send_all(msg, sizeof msg);
    }
}

static int drain_commands(void) {
    uint64_t kicked = 0;
    if (agent_command_fd() >= 0) {
        ssize_t rd = read(agent_command_fd(), &kicked, sizeof kicked);
        (void)rd;
    }
    for (;;) {
        struct agent_outbound item;
        if (!agent_command_pop(&item)) {
            return 0;
        }
        if (send_command(&item) != 0) {
            return -1;
        }
    }
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

static int decode_key(const char *hex, uint8_t out[32]) {
    int i;
    if (strlen(hex) != 64) {
        return -1;
    }
    for (i = 0; i < 32; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static int key_zero(const uint8_t key[32]) {
    uint8_t z = 0;
    int i;
    for (i = 0; i < 32; i++) {
        z |= key[i];
    }
    return z == 0;
}

static int read_key_file(uint8_t key[32], char *host, size_t host_n, uint16_t *port) {
    char path[64];
    FILE *fp;
    int saw_key = 0;
    int saw_host = 0;
    int saw_port = 0;
    size_t n = strlen(identity);
    if (n + 5 >= sizeof path) {
        return -1;
    }
    memcpy(path, identity, n);
    memcpy(path + n, ".key", 5);
    fp = fopen(path, "r");
    if (!fp) {
        worker_note("login: cannot read %s\n", path);
        return -1;
    }
    for (;;) {
        char line[512];
        size_t len;
        if (!fgets(line, sizeof line, fp)) {
            break;
        }
        len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (line[0] == '\0' || line[0] == '#') {
            explicit_bzero(line, sizeof line);
            continue;
        }
        if (strncmp(line, "key=", 4) == 0 && !saw_key) {
            if (decode_key(line + 4, key) != 0 || key_zero(key)) {
                explicit_bzero(line, sizeof line);
                explicit_bzero(key, 32);
                fclose(fp);
                worker_note("login: bad key line\n");
                return -1;
            }
            saw_key = 1;
        } else if (strncmp(line, "host=", 5) == 0 && !saw_host) {
            if (line[5] == '\0' || strlen(line + 5) >= host_n) {
                explicit_bzero(line, sizeof line);
                fclose(fp);
                worker_note("login: bad host line\n");
                return -1;
            }
            memcpy(host, line + 5, strlen(line + 5) + 1);
            saw_host = 1;
        } else if (strncmp(line, "port=", 5) == 0 && !saw_port) {
            char *end = NULL;
            unsigned long value = strtoul(line + 5, &end, 10);
            if (!end || *end != '\0' || value == 0 || value > 65535) {
                explicit_bzero(line, sizeof line);
                fclose(fp);
                worker_note("login: bad port line\n");
                return -1;
            }
            *port = (uint16_t)value;
            saw_port = 1;
        } else {
            explicit_bzero(line, sizeof line);
            fclose(fp);
            worker_note("login: bad line in key file\n");
            return -1;
        }
        explicit_bzero(line, sizeof line);
    }
    fclose(fp);
    if (!saw_key || !saw_host || !saw_port) {
        explicit_bzero(key, 32);
        worker_note("login: key file is incomplete\n");
        return -1;
    }
    return 0;
}

static int dial(const char *host, uint16_t port) {
    char service[8];
    struct addrinfo hints;
    struct addrinfo *list = NULL;
    struct addrinfo *ai;
    int fd = -1;
    int n;
    n = snprintf(service, sizeof service, "%u", (unsigned)port);
    if (n < 0 || (size_t)n >= sizeof service) {
        worker_note("login: bad port line\n");
        return -1;
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, service, &hints, &list) != 0) {
        worker_note("login: cannot resolve %s\n", host);
        return -1;
    }
    for (ai = list; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(list);
    if (fd < 0) {
        worker_note("login: cannot connect to %s:%u\n", host, (unsigned)port);
    }
    return fd;
}

static int send_login(const uint8_t key[32]) {
    struct proto_frame frame;
    struct proto_login_key body;
    uint8_t msg[sizeof frame + sizeof body];
    int rc;
    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    frame.magic = PROTO_LOGIN_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)login_type;
    frame.nbytes = (uint32_t)sizeof body;
    memcpy(body.key, key, sizeof body.key);
    memcpy(msg, &frame, sizeof frame);
    memcpy(msg + sizeof frame, &body, sizeof body);
    rc = send_all(msg, sizeof msg);
    explicit_bzero(msg, sizeof msg);
    explicit_bzero(&body, sizeof body);
    return rc;
}

static int hello_name_ok(const struct proto_view_hello *hello) {
    uint16_t i;
    if (hello->name_reserved != 0 || hello->name_tail != 0 ||
        hello->name_len > PROTO_USERNAME_MAX) {
        return 0;
    }
    for (i = hello->name_len; i < PROTO_USERNAME_MAX; i++) {
        if (hello->name[i] != 0) {
            return 0;
        }
    }
    if (hello->name_len == 0) {
        return 1;
    }
    if (!isalpha((unsigned char)hello->name[0])) {
        return 0;
    }
    for (i = 1; i < hello->name_len; i++) {
        unsigned char c = hello->name[i];
        if (isalnum(c) || c == '_') {
            continue;
        }
        return 0;
    }
    return 1;
}

static int accept_hello(const struct proto_view_hello *hello) {
    uint64_t account = hello->token.account_id;
    if (!key_zero(hello->token.bytes) || hello->token.reserved0 != 0 ||
        hello->token.reserved1 != 0 || hello->game_id == 0 || hello->token.expires_unix != 0) {
        return -1;
    }
    if (!hello_name_ok(hello)) {
        return -1;
    }
    if (login_type == PROTO_LOGIN_AGENT) {
        if (hello->token.kind != PROTO_ACCOUNT_AGENT || account < PROTO_AGENT_ACTOR_BASE ||
            account >= PROTO_PLAYER_OBJECT_BASE) {
            return -1;
        }
    } else if (login_type == PROTO_LOGIN_AGENT_FAMILY) {
        if (hello->token.kind != PROTO_ACCOUNT_FAMILY || account < PROTO_FAMILY_ACTOR_BASE ||
            account >= PROTO_AGENT_ACTOR_BASE) {
            return -1;
        }
    } else {
        return -1;
    }
    agent_session_set_account(account);
    __atomic_store_n(&hello_flag, 1, __ATOMIC_RELEASE);
    next_hb = mono_ms() + HEARTBEAT_MS;
    hello_broadcast(1);
    return 0;
}

static int finish_snapshot(void) {
    struct agent_observed done;
    const struct agent_ruleset *rules;
    rules = agent_ruleset_for(rx_view.ruleset_id);
    if (!rules) {
        return -1;
    }
    if (active_rules && active_rules->id != rules->id) {
        return -1;
    }
    active_rules = rules;
    done = rx_view;
    if (rx_snap.flags & PROTO_VIEW_MORE) {
        if (!hold_on) {
            rx_hold = done;
            hold_on = 1;
            return 0;
        }
        if (done.generation != rx_hold.generation || done.ruleset_id != rx_hold.ruleset_id) {
            return -1;
        }
        if (rx_hold.cell_count + done.cell_count > PROTO_VIEW_MAX_CELLS ||
            rx_hold.object_count + done.object_count > PROTO_VIEW_MAX_OBJECTS) {
            return -1;
        }
        memcpy(rx_hold.cells + rx_hold.cell_count, done.cells,
               (size_t)done.cell_count * sizeof done.cells[0]);
        rx_hold.cell_count += done.cell_count;
        memcpy(rx_hold.objects + rx_hold.object_count, done.objects,
               (size_t)done.object_count * sizeof done.objects[0]);
        rx_hold.object_count += done.object_count;
        return 0;
    }
    if (hold_on) {
        if (done.generation != rx_hold.generation || done.ruleset_id != rx_hold.ruleset_id) {
            return -1;
        }
        if (rx_hold.cell_count + done.cell_count > PROTO_VIEW_MAX_CELLS ||
            rx_hold.object_count + done.object_count > PROTO_VIEW_MAX_OBJECTS) {
            return -1;
        }
        memcpy(rx_hold.cells + rx_hold.cell_count, done.cells,
               (size_t)done.cell_count * sizeof done.cells[0]);
        rx_hold.cell_count += done.cell_count;
        memcpy(rx_hold.objects + rx_hold.object_count, done.objects,
               (size_t)done.object_count * sizeof done.objects[0]);
        rx_hold.object_count += done.object_count;
        rx_hold.afford_count = done.afford_count;
        memcpy(rx_hold.affords, done.affords, sizeof done.affords);
        rx_hold.cargo_count = done.cargo_count;
        memcpy(rx_hold.cargo_id, done.cargo_id, sizeof done.cargo_id);
        memcpy(rx_hold.cargo_kind, done.cargo_kind, sizeof done.cargo_kind);
        rx_hold.action_count = done.action_count;
        memcpy(rx_hold.actions, done.actions, sizeof done.actions);
        rx_hold.flags = done.flags;
        rx_hold.sim_tick = done.sim_tick;
        rx_hold.world_version = done.world_version;
        rx_hold.agent_version = done.agent_version;
        done = rx_hold;
        hold_on = 0;
    }
    if (!rules->fits(&done)) {
        return -1;
    }
    if (agent_view_publish(&done) != 0) {
        return -1;
    }
    return 0;
}

static int drive(void) {
    for (;;) {
        if (rx_state == ST_FRAME) {
            struct proto_frame frame;
            if (!pull(&frame, sizeof frame)) {
                return 0;
            }
            if (frame.magic != PROTO_VIEW_MAGIC ||
                frame.version != (uint16_t)PROTO_LAYOUT_VERSION || frame.reserved != 0) {
                return -1;
            }
            rx_frame = frame;
            if (frame.type == PROTO_VIEW_HELLO) {
                if (hello_flag || frame.nbytes != sizeof(struct proto_view_hello)) {
                    return -1;
                }
                rx_state = ST_HELLO;
                continue;
            }
            if (!hello_flag) {
                return -1;
            }
            if (frame.type == PROTO_VIEW_SNAPSHOT) {
                if (frame.nbytes != sizeof(struct proto_view_snapshot)) {
                    return -1;
                }
                rx_state = ST_SNAP;
                continue;
            }
            if (frame.type == PROTO_VIEW_DELTA) {
                if (frame.nbytes < sizeof(struct proto_view_delta) ||
                    frame.nbytes > sizeof(struct proto_view_delta) + PROTO_DELTA_MAX) {
                    return -1;
                }
                delta_need = frame.nbytes;
                delta_fill = 0;
                rx_state = ST_DELTA;
                continue;
            }
            if (frame.type == PROTO_VIEW_REJECT) {
                if (frame.nbytes != sizeof(struct proto_view_rejection)) {
                    return -1;
                }
                rx_state = ST_REJECT;
                continue;
            }
            if (frame.type == PROTO_VIEW_RESULT) {
                if (frame.nbytes != sizeof(struct proto_view_result)) {
                    return -1;
                }
                rx_state = ST_RESULT;
                continue;
            } else if (frame.type == PROTO_VIEW_SAY) {
                if (frame.nbytes != sizeof(struct proto_view_say)) {
                    return -1;
                }
            } else if (frame.type == PROTO_VIEW_HEARTBEAT) {
                if (frame.nbytes != 0) {
                    return -1;
                }
            } else if (frame.type == PROTO_VIEW_HINT) {
                if (frame.nbytes > 65536u) {
                    return -1;
                }
            } else {
                return -1;
            }
            skip_left = frame.nbytes;
            rx_state = ST_SKIP;
            continue;
        }
        if (rx_state == ST_SKIP) {
            size_t avail = rx_len - rx_off;
            size_t take = skip_left < avail ? skip_left : avail;
            rx_off += take;
            skip_left -= take;
            if (skip_left > 0) {
                return 0;
            }
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_HELLO) {
            struct proto_view_hello hello;
            if (!pull(&hello, sizeof hello)) {
                return 0;
            }
            if (accept_hello(&hello) != 0) {
                worker_note("login: hello refused\n");
                login_said = 1;
                return -1;
            }
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_REJECT) {
            struct proto_view_rejection rej;
            if (!pull(&rej, sizeof rej)) {
                return 0;
            }
            push_echo(2, (int)rej.reason, rej.resume_token, rej.token_len, 0, 0);
            if (rej.reason == PROTO_VIEW_REJECT_NOT_ALLOWED ||
                rej.reason == PROTO_VIEW_REJECT_STALE ||
                rej.reason == PROTO_VIEW_REJECT_EXPIRED ||
                rej.reason == PROTO_VIEW_REJECT_BAD_SCHEMA ||
                rej.reason == PROTO_VIEW_REJECT_UNKNOWN) {
                if (rej.reason == PROTO_VIEW_REJECT_NOT_ALLOWED) {
                    worker_note("view: reject not allowed\n");
                }
                rx_state = ST_FRAME;
                continue;
            }
            return -1;
        }
        if (rx_state == ST_RESULT) {
            struct proto_view_result result;
            if (!pull(&result, sizeof result)) {
                return 0;
            }
            push_echo(1, (int)result.result_code, result.resume_token, result.token_len,
                      result.world_version, result.agent_version);
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_SNAP) {
            if (!pull(&rx_snap, sizeof rx_snap)) {
                return 0;
            }
            if (rx_snap.reserved != 0 || rx_snap.cell_count > PROTO_VIEW_MAX_CELLS ||
                rx_snap.object_count > PROTO_VIEW_MAX_OBJECTS) {
                return -1;
            }
            if (!agent_ruleset_for(rx_snap.ruleset_id)) {
                return -1;
            }
            memset(&rx_view, 0, sizeof rx_view);
            rx_view.generation = rx_snap.generation;
            rx_view.ruleset_id = rx_snap.ruleset_id;
            rx_view.flags = rx_snap.flags;
            rx_view.sim_tick = rx_snap.sim_tick;
            rx_view.world_version = rx_snap.world_version;
            rx_view.agent_version = rx_snap.agent_version;
            rx_view.cell_count = rx_snap.cell_count;
            rx_view.object_count = rx_snap.object_count;
            rx_state = ST_CELLS;
            continue;
        }
        if (rx_state == ST_CELLS) {
            size_t n = (size_t)rx_snap.cell_count * sizeof(struct proto_map_cell);
            if (!have_bytes(n)) {
                return 0;
            }
            if (n != 0 && !pull(rx_view.cells, n)) {
                return 0;
            }
            rx_state = ST_OBJECTS;
            continue;
        }
        if (rx_state == ST_OBJECTS) {
            size_t n = (size_t)rx_snap.object_count * sizeof(struct proto_map_object);
            if (!have_bytes(n)) {
                return 0;
            }
            if (n != 0) {
                pull(rx_view.objects, n);
            }
            rx_state = ST_TAIL;
            continue;
        }
        if (rx_state == ST_TAIL) {
            struct agent_cursor cursor;
            const struct agent_ruleset *rules = agent_ruleset_for(rx_view.ruleset_id);
            int rc;
            if (!rules) {
                return -1;
            }
            cursor.p = rx_buf + rx_off;
            cursor.end = rx_buf + rx_len;
            rc = rules->read_tail(&cursor, &rx_view, agent_session_account());
            if (rc == 1) {
                return 0;
            }
            if (rc != 0) {
                return -1;
            }
            if (cursor.p < rx_buf + rx_off || cursor.p > rx_buf + rx_len) {
                return -1;
            }
            rx_off = (size_t)(cursor.p - rx_buf);
            rx_state = ST_AFRAME;
            continue;
        }
        if (rx_state == ST_AFRAME) {
            struct proto_frame frame;
            struct proto_view_actions acts;
            if (!pull(&frame, sizeof frame)) {
                return 0;
            }
            if (frame.magic != PROTO_VIEW_MAGIC ||
                frame.version != (uint16_t)PROTO_LAYOUT_VERSION || frame.reserved != 0 ||
                frame.type != PROTO_VIEW_ACTIONS || frame.nbytes != sizeof acts) {
                return -1;
            }
            if (!pull(&acts, sizeof acts)) {
                rx_off -= sizeof frame;
                return 0;
            }
            if (acts.reserved != 0 || acts.count > PROTO_VIEW_MAX_ACTIONS) {
                return -1;
            }
            act_count = acts.count;
            rx_state = ST_AIDS;
            continue;
        }
        if (rx_state == ST_AIDS) {
            size_t id_bytes = (size_t)act_count * sizeof(uint16_t);
            size_t pad = (4u - (id_bytes % 4u)) % 4u;
            uint16_t ids[PROTO_VIEW_MAX_ACTIONS];
            uint32_t i;
            if (!have_bytes(id_bytes + pad)) {
                return 0;
            }
            memset(ids, 0, sizeof ids);
            if (id_bytes != 0) {
                pull(ids, id_bytes);
            }
            if (pad != 0) {
                pull(NULL, pad);
            }
            for (i = 0; i < act_count; i++) {
                rx_view.actions[i] = ids[i];
            }
            rx_view.action_count = act_count;
            if (finish_snapshot() != 0) {
                return -1;
            }
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_DELTA) {
            struct proto_view_delta hdr;
            size_t avail = rx_len - rx_off;
            size_t take = delta_need - delta_fill;

            if (take > avail) {
                take = avail;
            }
            if (take != 0) {
                memcpy(delta_buf + delta_fill, rx_buf + rx_off, take);
                rx_off += take;
                delta_fill += take;
            }
            if (delta_fill < delta_need) {
                return 0;
            }
            memcpy(&hdr, delta_buf, sizeof hdr);
            if (agent_view_apply_delta(&hdr, delta_buf + sizeof hdr,
                                       (uint32_t)(delta_need - sizeof hdr)) != 0) {
                if (request_full() != 0) {
                    return -1;
                }
            }
            rx_state = ST_FRAME;
            continue;
        }
        return -1;
    }
}

static int recv_more(void) {
    ssize_t n;
    compact_rx();
    if (rx_len >= sizeof rx_buf) {
        return -1;
    }
    n = recv(sock, rx_buf + rx_len, sizeof rx_buf - rx_len, 0);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
    if (n == 0) {
        if (!hello_flag) {
            close_before_hello = 1;
        }
        return -1;
    }
    rx_len += (size_t)n;
    return 0;
}

static void *socket_main(void *unused) {
    uint8_t key[32];
    char host[256];
    uint16_t port = 0;
    int flags;
    (void)unused;
    agent_block_signals();
    pthread_setname_np(pthread_self(), "agent-view");
    pthread_mutex_lock(&start_mu);
    while (!start_go && !session_stop) {
        pthread_cond_wait(&start_cv, &start_mu);
    }
    pthread_mutex_unlock(&start_mu);
    if (session_stop) {
        return NULL;
    }
    memset(key, 0, sizeof key);
    memset(host, 0, sizeof host);
    if (read_key_file(key, host, sizeof host, &port) != 0) {
        explicit_bzero(key, sizeof key);
        hello_broadcast(0);
        return NULL;
    }
    sock = dial(host, port);
    if (sock < 0 || send_login(key) != 0) {
        if (sock >= 0) {
            worker_note("login: send failed\n");
            close(sock);
            sock = -1;
        }
        explicit_bzero(key, sizeof key);
        hello_broadcast(0);
        return NULL;
    }
    explicit_bzero(key, sizeof key);
    flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    }
    for (;;) {
        struct pollfd pf[2];
        int wait_ms = 200;
        int64_t now;
        int nfds = 1;
        if (session_stop) {
            break;
        }
        now = mono_ms();
        if (hello_flag && next_hb > now && next_hb - now < wait_ms) {
            wait_ms = (int)(next_hb - now);
        }
        if (hello_flag && next_hb <= now) {
            wait_ms = 0;
        }
        pf[0].fd = sock;
        pf[0].events = POLLIN;
        pf[0].revents = 0;
        if (agent_command_fd() >= 0) {
            pf[1].fd = agent_command_fd();
            pf[1].events = POLLIN;
            pf[1].revents = 0;
            nfds = 2;
        }
        if (poll(pf, (nfds_t)nfds, wait_ms) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (session_stop) {
            break;
        }
        if (hello_flag && mono_ms() >= next_hb) {
            if (send_heartbeat() != 0) {
                break;
            }
            next_hb += HEARTBEAT_MS;
        }
        if (nfds == 2 && (pf[1].revents & POLLIN)) {
            if (drain_commands() != 0) {
                break;
            }
        }
        if (pf[0].revents & POLLIN) {
            if (recv_more() != 0 || drive() != 0) {
                break;
            }
        } else if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (!hello_flag) {
                close_before_hello = 1;
            }
            break;
        }
    }
    if (!__atomic_load_n(&hello_flag, __ATOMIC_ACQUIRE)) {
        if (!session_stop && !login_said) {
            if (close_before_hello) {
                worker_note("login: connection closed before HELLO\n");
            } else {
                worker_note("login: failed before HELLO\n");
            }
        }
        hello_broadcast(0);
    } else if (!session_stop) {
        worker_note("view: socket closed\n");
        _exit(1);
    }
    if (sock >= 0) {
        close(sock);
        sock = -1;
    }
    return NULL;
}

void agent_layer_configure(const char *cnf, const char *game, const char *database,
                           const char *core) {
    pthread_condattr_t attr;
    (void)game;
    agent_log_configure(cnf, database);
    agent_script_configure(cnf, database, core);
    agent_command_init();
    /* Both threads exist before SBCL. pthread_create after the image
       is up is wrapped by the runtime and re-enters Lisp. */
    agent_log_start();
    if (!thread_up && pthread_create(&socket_thread, NULL, socket_main, NULL) == 0) {
        thread_up = 1;
    }
    if (hello_ready) {
        return;
    }
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&hello_cv, &attr);
    pthread_condattr_destroy(&attr);
    hello_ready = 1;
}

int agent_layer_on_start(int type, const char *name) {
    struct timespec ts;
    size_t n;
    if (!hello_ready || !name) {
        return -1;
    }
    n = strlen(name);
    if (n == 0 || n > 31) {
        return -1;
    }
    if (type != PROTO_LOGIN_AGENT && type != PROTO_LOGIN_AGENT_FAMILY) {
        return -1;
    }
    login_type = type;
    memcpy(identity, name, n);
    identity[n] = '\0';
    log_set_who(identity);
    if (!thread_up) {
        return -1;
    }
    pthread_mutex_lock(&start_mu);
    start_go = 1;
    pthread_cond_broadcast(&start_cv);
    pthread_mutex_unlock(&start_mu);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += 30;
    pthread_mutex_lock(&hello_mu);
    while (!hello_ok && !login_failed) {
        int rc = pthread_cond_timedwait(&hello_cv, &hello_mu, &ts);
        if (rc == ETIMEDOUT) {
            login_failed = 1;
            worker_note("login: hello timed out\n");
            break;
        }
    }
    pthread_mutex_unlock(&hello_mu);
    if (!hello_ok || login_failed) {
        agent_layer_shutdown();
        return -1;
    }
    return agent_script_resolve(identity, agent_session_account(), login_type);
}

void agent_layer_shutdown(void) {
    uint64_t one = 1;
    session_stop = 1;
    pthread_mutex_lock(&start_mu);
    pthread_cond_broadcast(&start_cv);
    pthread_mutex_unlock(&start_mu);
    if (agent_command_fd() >= 0) {
        ssize_t wr = write(agent_command_fd(), &one, sizeof one);
        (void)wr;
    }
    if (sock >= 0) {
        shutdown(sock, SHUT_RDWR);
    }
    if (thread_up) {
        pthread_join(socket_thread, NULL);
        thread_up = 0;
    }
    agent_log_stop();
}
