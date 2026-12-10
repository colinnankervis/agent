/* View socket. This thread owns the fd. It logs in with the .key file,
   parses the view stream, and publishes map snapshots. It does not
   enter Lisp, MariaDB, or the ring. */
#include "agent.h"
#include "belief.h"
#include "desire.h"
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
    ST_DELTA,
    ST_ROSTER,
    ST_BUNDLE,
    ST_BENTRY,
    ST_BPAY,
    ST_ACCOUNT,
    ST_MAP,
    ST_DESIRE,
    ST_REQUEST
};

#define SENT_CAP 32u
/* One publish can return one result for every body. A dropped echo
   leaves that body in flight, and the script will not send for it again. */
#define ECHO_CAP PROTO_ACTOR_CAP

struct sent_token {
    uint16_t len;
    uint8_t bytes[PROTO_RESUME_TOKEN_MAX];
    uint64_t actor_id;
};

struct echo_item {
    int kind;
    int code;
    uint16_t len;
    uint8_t bytes[PROTO_RESUME_TOKEN_MAX];
    uint64_t world_version;
    uint64_t agent_version;
};

/* One gate per pre-created socket thread. Field names are prefixed so
   the macros below can keep the names drive() already uses. */
struct conn_gate {
    pthread_mutex_t hello_mu;
    pthread_cond_t hello_cv;
    int hello_ok;
    int login_failed;
    pthread_mutex_t start_mu;
    pthread_cond_t start_cv;
    int start_go;
    int clearing;
    int parked;
    int occupied;
    int ready;
    int loaded;
    int caste;
    int thread_up;
    pthread_t thread;
    int fd_pub;
    char selector[32];
    int io_login_type;
    char io_identity[32];
    char io_caste[64];
    int io_sock;
    int io_hello_flag;
    int io_close_before_hello;
    int io_login_said;
    int64_t io_next_hb;
    uint8_t io_rx_buf[RX_CAP];
    size_t io_rx_len;
    size_t io_rx_off;
    int io_rx_state;
    size_t io_skip_left;
    struct proto_frame io_rx_frame;
    struct proto_view_snapshot io_rx_snap;
    struct agent_observed io_rx_view;
    struct agent_observed io_rx_hold;
    int io_hold_on;
    const struct agent_ruleset *io_active_rules;
    uint32_t io_act_count;
    uint8_t io_delta_buf[sizeof(struct proto_view_delta) + sizeof(struct proto_view6_window) +
                         PROTO_DELTA_MAX];
    size_t io_delta_fill;
    size_t io_delta_need;
    uint32_t io_bundle_remain;
    uint32_t io_bundle_left;
    uint32_t io_bundle_need;
    uint64_t io_bundle_actor;
    uint16_t io_bundle_kind;
    uint8_t *io_map_buf;
    size_t io_map_fill;
    size_t io_map_need;
    uint16_t io_map_kind;
    uint8_t *io_desire_buf;
    size_t io_desire_fill;
    size_t io_desire_need;
    uint8_t *io_request_buf;
    size_t io_request_fill;
    size_t io_request_need;
    pthread_mutex_t echo_mu;
    struct sent_token sent_tok[SENT_CAP];
    uint32_t sent_i;
    uint32_t sent_n;
    struct echo_item echoes[ECHO_CAP];
    uint32_t echo_r;
    uint32_t echo_w;
    uint32_t echo_n;
};

static struct conn_gate gates[AGENT_SLOT_MAX];
static int gates_inited;
static int nconns = 1;
static int nslots = 1;
static int session_stop;

static struct conn_gate *io_gate(void) {
    int slot = agent_current_slot();
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        slot = 0;
    }
    return &gates[slot];
}

#define login_type (io_gate()->io_login_type)
#define identity (io_gate()->io_identity)
#define sock (io_gate()->io_sock)
#define hello_flag (io_gate()->io_hello_flag)
#define close_before_hello (io_gate()->io_close_before_hello)
#define login_said (io_gate()->io_login_said)
#define next_hb (io_gate()->io_next_hb)
#define rx_buf (io_gate()->io_rx_buf)
#define rx_len (io_gate()->io_rx_len)
#define rx_off (io_gate()->io_rx_off)
#define rx_state (io_gate()->io_rx_state)
#define skip_left (io_gate()->io_skip_left)
#define rx_frame (io_gate()->io_rx_frame)
#define rx_snap (io_gate()->io_rx_snap)
#define rx_view (io_gate()->io_rx_view)
#define rx_hold (io_gate()->io_rx_hold)
#define hold_on (io_gate()->io_hold_on)
#define active_rules (io_gate()->io_active_rules)
#define act_count (io_gate()->io_act_count)
#define delta_buf (io_gate()->io_delta_buf)
#define delta_fill (io_gate()->io_delta_fill)
#define delta_need (io_gate()->io_delta_need)
#define bundle_remain (io_gate()->io_bundle_remain)
#define bundle_left (io_gate()->io_bundle_left)
#define bundle_need (io_gate()->io_bundle_need)
#define bundle_actor (io_gate()->io_bundle_actor)
#define bundle_kind (io_gate()->io_bundle_kind)
#define map_buf (io_gate()->io_map_buf)
#define map_fill (io_gate()->io_map_fill)
#define map_need (io_gate()->io_map_need)
#define map_kind (io_gate()->io_map_kind)
#define desire_buf (io_gate()->io_desire_buf)
#define desire_fill (io_gate()->io_desire_fill)
#define desire_need (io_gate()->io_desire_need)
#define request_buf (io_gate()->io_request_buf)
#define request_fill (io_gate()->io_request_fill)
#define request_need (io_gate()->io_request_need)

static void publish_fd(void) {
    __atomic_store_n(&io_gate()->fd_pub, sock, __ATOMIC_RELEASE);
}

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
    struct conn_gate *g = io_gate();
    pthread_mutex_lock(&g->hello_mu);
    if (ok) {
        g->hello_ok = 1;
    } else {
        g->login_failed = 1;
    }
    pthread_cond_broadcast(&g->hello_cv);
    pthread_mutex_unlock(&g->hello_mu);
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
    (void)agent_log_error("request-full");
    return send_all(&frame, sizeof frame);
}

static int send_caste(void);

static int send_heartbeat(void) {
    struct proto_frame frame;
    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = PROTO_VIEW_HEARTBEAT;
    frame.nbytes = 0;
    return send_all(&frame, sizeof frame);
}

static struct conn_gate *echo_gate(void) {
    return io_gate();
}

static void remember_sent(const struct proto_action *action) {
    struct conn_gate *g = echo_gate();
    struct sent_token *slot;
    uint16_t n;
    pthread_mutex_lock(&g->echo_mu);
    slot = &g->sent_tok[g->sent_i % SENT_CAP];
    n = action->token_len;
    if (n > PROTO_RESUME_TOKEN_MAX) {
        n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
    }
    memset(slot, 0, sizeof *slot);
    slot->len = n;
    slot->actor_id = action->actor_id;
    if (n != 0) {
        memcpy(slot->bytes, action->resume_token, n);
    }
    g->sent_i++;
    if (g->sent_n < SENT_CAP) {
        g->sent_n++;
    }
    pthread_mutex_unlock(&g->echo_mu);
}

static int token_was_sent(const uint8_t *bytes, uint16_t len) {
    struct conn_gate *g = echo_gate();
    uint32_t i;
    int found = 0;
    if (len == 0 || len > PROTO_RESUME_TOKEN_MAX) {
        return 0;
    }
    pthread_mutex_lock(&g->echo_mu);
    for (i = 0; i < g->sent_n; i++) {
        uint32_t idx = (g->sent_i - 1u - i) % SENT_CAP;
        if (g->sent_tok[idx].len == len && memcmp(g->sent_tok[idx].bytes, bytes, len) == 0) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g->echo_mu);
    return found;
}

/* 1 and *actor_id is the mind stored with that token. Newest first.
   0 when the token is gone or the stored mind is 0. */
static int sent_actor(const uint8_t *bytes, uint16_t len, uint64_t *actor_id) {
    struct conn_gate *g = echo_gate();
    uint32_t i;
    int found = 0;
    if (actor_id == NULL || bytes == NULL || len == 0 || len > PROTO_RESUME_TOKEN_MAX) {
        return 0;
    }
    pthread_mutex_lock(&g->echo_mu);
    for (i = 0; i < g->sent_n; i++) {
        uint32_t idx = (g->sent_i - 1u - i) % SENT_CAP;
        struct sent_token *tok = &g->sent_tok[idx];
        if (tok->len == len && tok->actor_id != 0 && memcmp(tok->bytes, bytes, len) == 0) {
            *actor_id = tok->actor_id;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g->echo_mu);
    return found;
}

static void push_echo(int kind, int code, const uint8_t *bytes, uint16_t len,
                       uint64_t world_version, uint64_t agent_version) {
    struct conn_gate *g = echo_gate();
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
    pthread_mutex_lock(&g->echo_mu);
    if (g->echo_n == ECHO_CAP) {
        g->echo_r = (g->echo_r + 1u) % ECHO_CAP;
        g->echo_n--;
    }
    slot = &g->echoes[g->echo_w];
    memset(slot, 0, sizeof *slot);
    slot->kind = kind;
    slot->code = code;
    slot->len = len;
    slot->world_version = world_version;
    slot->agent_version = agent_version;
    if (n != 0 && bytes != NULL) {
        memcpy(slot->bytes, bytes, n);
    }
    g->echo_w = (g->echo_w + 1u) % ECHO_CAP;
    g->echo_n++;
    pthread_mutex_unlock(&g->echo_mu);
}

int agent_echo_take(char *dst, int dst_len, int *token_len, int *kind, int *code,
                    uint64_t *world_version, uint64_t *agent_version) {
    struct conn_gate *g = echo_gate();
    struct echo_item item;
    uint16_t n;
    if (dst == NULL || dst_len < 2 || token_len == NULL || kind == NULL || code == NULL ||
        world_version == NULL || agent_version == NULL) {
        return 0;
    }
    pthread_mutex_lock(&g->echo_mu);
    if (g->echo_n == 0) {
        pthread_mutex_unlock(&g->echo_mu);
        return 0;
    }
    item = g->echoes[g->echo_r];
    g->echo_r = (g->echo_r + 1u) % ECHO_CAP;
    g->echo_n--;
    pthread_mutex_unlock(&g->echo_mu);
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
    if (item->commands) {
        const uint8_t *bytes = NULL;
        const struct proto_action *acts = NULL;
        uint32_t nbytes = 0;
        uint32_t nact = 0;
        uint32_t i;
        struct proto_frame frame;
        if (!agent_command_bundle(&bytes, &nbytes, &acts, &nact) || bytes == NULL) {
            return -1;
        }
        for (i = 0; i < nact; i++) {
            remember_sent(&acts[i]);
        }
        memset(&frame, 0, sizeof frame);
        frame.magic = PROTO_VIEW_MAGIC;
        frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
        frame.type = (uint16_t)PROTO_VIEW_COMMANDS;
        frame.nbytes = nbytes;
        if (send_all(&frame, sizeof frame) != 0) {
            return -1;
        }
        return nbytes == 0 ? 0 : send_all(bytes, nbytes);
    }
    if (item->capability) {
        struct proto_frame frame;
        struct proto_capability_actor_header header;
        uint8_t msg[sizeof frame + sizeof header + PROTO_CAPABILITY_MAX];
        if (item->text_len == 0 || item->text_len > PROTO_CAPABILITY_MAX ||
            !proto_capability_bytes_ok(item->text, item->text_len)) {
            return -1;
        }
        memset(&frame, 0, sizeof frame);
        memset(&header, 0, sizeof header);
        frame.magic = PROTO_VIEW_MAGIC;
        frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
        frame.type = (uint16_t)PROTO_VIEW_CAPABILITY;
        frame.nbytes = (uint32_t)sizeof header + item->text_len;
        header.magic = PROTO_CAPABILITY_ACTOR_MAGIC;
        header.reserved = 0;
        header.actor_id = item->action.actor_id;
        remember_sent(&item->action);
        memcpy(msg, &frame, sizeof frame);
        memcpy(msg + sizeof frame, &header, sizeof header);
        memcpy(msg + sizeof frame + sizeof header, item->text, item->text_len);
        return send_all(msg, sizeof frame + sizeof header + item->text_len);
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

/* 1 sent one inspect. 0 the queue is empty. -1 the write failed. */
static int send_one_inspect(void) {
    uint8_t *payload;
    uint32_t n = 0;
    int rc;
    struct proto_frame frame;

    payload = malloc(AGENT_ENVELOPE_MAX);
    if (payload == NULL) {
        return -1;
    }
    rc = agent_inspect_pop(agent_current_slot(), payload, AGENT_ENVELOPE_MAX, &n);
    if (rc == 0) {
        free(payload);
        return 0;
    }
    if (rc < 0) {
        free(payload);
        return -1;
    }
    memset(&frame, 0, sizeof frame);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)PROTO_VIEW_INSPECT;
    frame.nbytes = n;
    if (send_all(&frame, sizeof frame) != 0 || (n != 0 && send_all(payload, n) != 0)) {
        free(payload);
        return -1;
    }
    free(payload);
    return 1;
}

static int drain_commands(void) {
    uint64_t kicked = 0;
    if (agent_command_fd() >= 0) {
        ssize_t rd = read(agent_command_fd(), &kicked, sizeof kicked);
        (void)rd;
    }
    for (;;) {
        struct agent_outbound item;
        int did = 0;
        int irc;
        if (agent_command_pop(&item)) {
            if (send_command(&item) != 0) {
                return -1;
            }
            did = 1;
        }
        irc = send_one_inspect();
        if (irc < 0) {
            return -1;
        }
        if (irc > 0) {
            did = 1;
        }
        if (!did) {
            return 0;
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
    if (__atomic_load_n(&io_gate()->clearing, __ATOMIC_ACQUIRE)) {
        return -1;
    }
    if (!key_zero(hello->token.bytes) || hello->token.reserved0 != 0 ||
        hello->token.reserved1 != 0 || hello->game_id == 0 || hello->token.expires_unix != 0) {
        return -1;
    }
    if (!hello_name_ok(hello)) {
        return -1;
    }
    if (login_type != PROTO_LOGIN_AGENT || hello->token.kind != PROTO_ACCOUNT_AGENT ||
        account < PROTO_AGENT_ACTOR_BASE || account >= PROTO_PLAYER_OBJECT_BASE) {
        return -1;
    }
    agent_session_set_account(account);
    if (send_caste() != 0) {
        return -1;
    }
    __atomic_store_n(&hello_flag, 1, __ATOMIC_RELEASE);
    next_hb = mono_ms() + HEARTBEAT_MS;
    hello_broadcast(1);
    return 0;
}

static int send_caste(void) {
    struct proto_frame frame;
    struct proto_view_caste body;
    uint8_t msg[sizeof frame + sizeof body];
    int caste = agent_layer_caste();

    memset(&frame, 0, sizeof frame);
    memset(&body, 0, sizeof body);
    frame.magic = PROTO_VIEW_MAGIC;
    frame.version = (uint16_t)PROTO_LAYOUT_VERSION;
    frame.type = (uint16_t)PROTO_VIEW_CASTE;
    frame.nbytes = (uint32_t)sizeof body;
    if (caste > 0) {
        body.caste_id = (uint32_t)caste;
    }
    memcpy(msg, &frame, sizeof frame);
    memcpy(msg + sizeof frame, &body, sizeof body);
    return send_all(msg, sizeof msg);
}

static const char *reject_word(uint16_t reason) {
    switch (reason) {
    case PROTO_VIEW_REJECT_BAD_TOKEN:
        return "bad-token";
    case PROTO_VIEW_REJECT_NOT_ALLOWED:
        return "not-allowed";
    case PROTO_VIEW_REJECT_FLOOD:
        return "flood";
    case PROTO_VIEW_REJECT_BAD_FIELD:
        return "bad-field";
    case PROTO_VIEW_REJECT_QUEUE_FULL:
        return "queue-full";
    case PROTO_VIEW_REJECT_STALE:
        return "stale";
    case PROTO_VIEW_REJECT_EXPIRED:
        return "expired";
    case PROTO_VIEW_REJECT_BAD_SCHEMA:
        return "bad-schema";
    case PROTO_VIEW_REJECT_UNKNOWN:
        return "unknown";
    case PROTO_VIEW_REJECT_BUSY:
        return "busy";
    default:
        return "reject";
    }
}

static int quiet_reason[AGENT_SLOT_MAX];
static uint16_t quiet_len[AGENT_SLOT_MAX];
static uint8_t quiet_token[AGENT_SLOT_MAX][PROTO_RESUME_TOKEN_MAX];

/* Same reason and the same token stay quiet. A different command logs. */
static void note_view_reject(uint16_t reason, uint32_t action_id, const uint8_t *token,
                             uint16_t token_len) {
    int slot = agent_current_slot();
    char line[16 + PROTO_RESUME_TOKEN_MAX];
    char tok[PROTO_RESUME_TOKEN_MAX + 1];
    uint16_t n = token_len;

    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    if (n > PROTO_RESUME_TOKEN_MAX) {
        n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
    }
    if (token == NULL) {
        n = 0;
    }
    {
        uint64_t actor = 0;
        if (n != 0 && sent_actor(token, n, &actor) &&
            reason == (uint16_t)PROTO_VIEW_REJECT_NOT_ALLOWED && action_id <= 0xffffu) {
            agent_steer_reject(slot, actor, (uint16_t)action_id);
        }
    }
    if (quiet_reason[slot] == (int)reason && quiet_len[slot] == n &&
        (n == 0 || memcmp(quiet_token[slot], token, n) == 0)) {
        return;
    }
    quiet_reason[slot] = (int)reason;
    quiet_len[slot] = n;
    if (n != 0) {
        memcpy(quiet_token[slot], token, n);
    }
    {
        uint64_t actor = 0;
        uint64_t entity = 0;
        int have_actor = 0;
        int have_entity = 0;
        if (n != 0 && sent_actor(token, n, &actor)) {
            have_actor = 1;
            if (agent_roster_object(slot, actor, &entity)) {
                have_entity = 1;
            }
        }
        if (n == 0) {
            agent_log_error_ids(reject_word(reason), 0, 0, 0, 0);
            return;
        }
        memcpy(tok, token, n);
        tok[n] = '\0';
        snprintf(line, sizeof line, "%s %s", reject_word(reason), tok);
        agent_log_error_ids(line, actor, have_actor, entity, have_entity);
    }
}

static int belief_failed(void);

static int apply_leaf_grid(const uint8_t *buf, uint32_t n)
{
    struct proto_view_leaf_grid grid;
    uint8_t name_len;
    int rc;

    if (buf == NULL || n < sizeof grid + 1u) {
        return -1;
    }
    memcpy(&grid, buf, sizeof grid);
    name_len = buf[sizeof grid];
    if ((uint32_t)sizeof grid + 1u + name_len != n) {
        return -1;
    }
    rc = agent_belief_open_grid(agent_current_slot(), grid.leaves_wide, grid.side, grid.leaf_count,
                                grid.reserved, grid.world_gen, buf + sizeof grid + 1u, name_len);
    if (rc == -3) {
        return belief_failed();
    }
    if (rc < 0) {
        return -1;
    }
    return 0;
}

static int belief_failed(void) {
    worker_note("belief map load failed\n");
    agent_log_error("belief-map failed");
    agent_belief_fail(agent_current_slot());
    return -1;
}

/* 0 stored or there was nothing to store. -1 the window could not
 * be stored. The first own viewport logs once and opens think.
 */
static int absorb_observed(const struct agent_observed *view) {
    int slot = agent_current_slot();
    int rc;

    if (!agent_belief_active(slot)) {
        return 0;
    }
    rc = agent_belief_merge_observed(slot, view);
    if (rc < 0) {
        return belief_failed();
    }
    if (rc == 2) {
        agent_log(1, "belief map loaded");
    }
    return 0;
}

static int absorb_fronts(void) {
    int slot = agent_current_slot();
    int i;
    int ready = 0;
    int bad = 0;
    int fronts = 0;

    if (!agent_belief_active(slot)) {
        return 0;
    }
    for (i = 0; i < (int)PROTO_ACTOR_CAP; i++) {
        struct agent_observed view;
        int rc;

        if (agent_view_front_at(i, &view) != 0) {
            continue;
        }
        fronts++;
        rc = agent_belief_merge_observed(slot, &view);
        if (rc == 2) {
            ready = 1;
        } else if (rc < 0) {
            bad = 1;
        }
    }
    if (bad) {
        return belief_failed();
    }
    /* A caste with no body gets a bundle of zero fronts. Open think
     * without stamping a window. The first real 9×9 still logs.
     */
    if (fronts == 0) {
        agent_belief_admit(slot);
    }
    if (ready) {
        agent_log(1, "belief map loaded");
    }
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
    if (absorb_observed(&done) != 0) {
        return -1;
    }
    return 0;
}

/* Window, then 81 MAP6 cells. Stored cells are the 16-byte records. */
static int fill_view6_cells(struct agent_observed *view, const uint8_t *p, const uint8_t *end,
                            const uint8_t **out) {
    struct proto_view6_window win;
    struct proto_map6_cell raw[PROTO_VIEW6_CELLS];
    uint32_t i;

    if (view->cell_count != PROTO_VIEW6_CELLS) {
        return -1;
    }
    if ((size_t)(end - p) < sizeof win + sizeof raw) {
        return -1;
    }
    memcpy(&win, p, sizeof win);
    p += sizeof win;
    if (win.reserved0 != 0 || win.reserved1 != 0) {
        return -1;
    }
    memcpy(raw, p, sizeof raw);
    p += sizeof raw;
    for (i = 0; i < PROTO_VIEW6_CELLS; i++) {
        memset(&view->cells[i], 0, sizeof view->cells[i]);
        view->cells[i].x = raw[i].x;
        view->cells[i].y = raw[i].y;
        view->cells[i].material_id = raw[i].terrain_id;
        view->cells[i].flags = raw[i].flags;
        view->cell_watermark[i] = raw[i].watermark;
    }
    view->have_window = 1;
    view->origin_x = win.origin_x;
    view->origin_y = win.origin_y;
    view->publisher = win.publisher;
    view->world_gen = win.world_gen;
    *out = p;
    return 0;
}

/* A bundle entry is one snapshot or one delta. The bytes are already
   in the buffer. 0 stored the back. -2 the actor is not on this
   socket. -1 the entry does not apply. */
static int store_bundle_snapshot(const uint8_t *p, uint32_t n) {
    const uint8_t *end = p + n;
    struct proto_view_snapshot snap;
    struct proto_view_actions acts;
    struct agent_cursor cursor;
    const struct agent_ruleset *rules;
    size_t id_bytes;
    size_t pad;
    uint32_t i;
    int rc;

    memset(&rx_view, 0, sizeof rx_view);
    if ((size_t)(end - p) < sizeof snap) {
        return -1;
    }
    memcpy(&snap, p, sizeof snap);
    p += sizeof snap;
    if (snap.reserved != 0 || (snap.flags & PROTO_VIEW_MORE) != 0 ||
        snap.cell_count > PROTO_VIEW_MAX_CELLS || snap.object_count > PROTO_VIEW_MAX_OBJECTS) {
        return -1;
    }
    rx_view.generation = snap.generation;
    rx_view.ruleset_id = snap.ruleset_id;
    rx_view.flags = snap.flags;
    rx_view.sim_tick = snap.sim_tick;
    rx_view.world_version = snap.world_version;
    rx_view.agent_version = snap.agent_version;
    rx_view.cell_count = snap.cell_count;
    rx_view.object_count = snap.object_count;
    if (snap.ruleset_id == 6u) {
        if (fill_view6_cells(&rx_view, p, end, &p) != 0) {
            return -1;
        }
    } else {
        id_bytes = (size_t)snap.cell_count * sizeof(struct proto_map_cell);
        if ((size_t)(end - p) < id_bytes) {
            return -1;
        }
        if (id_bytes != 0) {
            memcpy(rx_view.cells, p, id_bytes);
            p += id_bytes;
        }
    }
    id_bytes = (size_t)snap.object_count * sizeof(struct proto_map_object);
    if ((size_t)(end - p) < id_bytes) {
        return -1;
    }
    if (id_bytes != 0) {
        memcpy(rx_view.objects, p, id_bytes);
        p += id_bytes;
    }
    rules = agent_ruleset_for(snap.ruleset_id);
    if (snap.ruleset_id == 6u) {
        if (!rules) {
            return -1;
        }
        cursor.p = p;
        cursor.end = end;
        rc = rules->read_tail(&cursor, &rx_view, bundle_actor);
        if (rc != 0 || cursor.p < p || cursor.p > end) {
            return -1;
        }
        p = cursor.p;
    } else if (snap.ruleset_id != 0 && !rules) {
        return -1;
    }
    if ((size_t)(end - p) < sizeof acts) {
        return -1;
    }
    memcpy(&acts, p, sizeof acts);
    p += sizeof acts;
    if (acts.reserved != 0 || acts.count > PROTO_VIEW_MAX_ACTIONS) {
        return -1;
    }
    id_bytes = (size_t)acts.count * sizeof(uint16_t);
    pad = (4u - (id_bytes % 4u)) % 4u;
    if ((size_t)(end - p) < id_bytes + pad) {
        return -1;
    }
    for (i = 0; i < acts.count; i++) {
        uint16_t id;
        memcpy(&id, p, sizeof id);
        p += sizeof id;
        rx_view.actions[i] = id;
    }
    p += pad;
    if (p != end) {
        return -1;
    }
    rx_view.action_count = acts.count;
    if (rules && !rules->fits(&rx_view)) {
        return -1;
    }
    if (rules && active_rules && active_rules->id != rules->id) {
        return -1;
    }
    if (rules) {
        active_rules = rules;
    }
    return agent_view_bundle_snapshot(bundle_actor, &rx_view);
}

static int store_bundle_delta(const uint8_t *p, uint32_t n) {
    struct proto_view_delta hdr;
    uint32_t op_bytes;

    if (n < sizeof hdr) {
        return -1;
    }
    memcpy(&hdr, p, sizeof hdr);
    op_bytes = n - (uint32_t)sizeof hdr;
    if (hdr.ruleset_id == 6u) {
        if (op_bytes < sizeof(struct proto_view6_window) ||
            op_bytes - (uint32_t)sizeof(struct proto_view6_window) > PROTO_DELTA_MAX) {
            return -1;
        }
    } else if (op_bytes > PROTO_DELTA_MAX) {
        return -1;
    }
    return agent_view_bundle_delta(bundle_actor, &hdr, p + sizeof hdr, op_bytes);
}

static int store_bundle_payload(const uint8_t *p, uint32_t n) {
    if (bundle_kind == (uint16_t)PROTO_VIEW_SNAPSHOT) {
        return store_bundle_snapshot(p, n);
    }
    if (bundle_kind == (uint16_t)PROTO_VIEW_DELTA) {
        return store_bundle_delta(p, n);
    }
    return -1;
}

/* The entry did not apply. Drop the backs, skip the rest of this
   frame, and ask for a snapshot. The socket stays up. */
static int bundle_refuse(void) {
    agent_view_bundle_abort();
    skip_left = bundle_remain;
    bundle_remain = 0;
    bundle_left = 0;
    rx_state = ST_SKIP;
    if (request_full() != 0) {
        return -1;
    }
    return 0;
}

static int bundle_entry_done(void) {
    if (bundle_left == 0) {
        return -1;
    }
    bundle_left--;
    if (bundle_left > 0) {
        rx_state = ST_BENTRY;
        return 0;
    }
    if (bundle_remain != 0) {
        agent_view_bundle_abort();
        return -1;
    }
    rx_state = ST_FRAME;
    if (agent_view_bundle_commit() != 0) {
        if (request_full() != 0) {
            return -1;
        }
    } else if (absorb_fronts() != 0) {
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
            if (frame.type == PROTO_VIEW_ROSTER) {
                if (!hello_flag || frame.nbytes != sizeof(struct proto_view_roster)) {
                    return -1;
                }
                rx_state = ST_ROSTER;
                continue;
            }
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
            if (frame.type != (uint16_t)PROTO_VIEW_ACCOUNT &&
                frame.type != (uint16_t)PROTO_VIEW_MAP_DELTA &&
                frame.type != (uint16_t)PROTO_VIEW_LEAF_GRID) {
                agent_belief_saw_other(agent_current_slot());
            }
            if (frame.type == (uint16_t)PROTO_VIEW_ACCOUNT) {
                if (frame.nbytes < sizeof(struct proto_view_account) ||
                    frame.nbytes > sizeof(struct proto_view_account) + PROTO_TEAM_NAME_MAX) {
                    return -1;
                }
                rx_state = ST_ACCOUNT;
                continue;
            }
            if (frame.type == (uint16_t)PROTO_VIEW_MAP_DELTA) {
                int take = agent_belief_take_map(agent_current_slot());

                if (take < 0) {
                    return belief_failed();
                }
                if (take == 0) {
                    skip_left = frame.nbytes;
                    rx_state = ST_SKIP;
                    continue;
                }
                if (frame.nbytes > 256u * 1024u) {
                    return belief_failed();
                }
                free(map_buf);
                map_buf = malloc(frame.nbytes == 0 ? 1u : frame.nbytes);
                if (map_buf == NULL) {
                    return belief_failed();
                }
                map_need = frame.nbytes;
                map_fill = 0;
                map_kind = frame.type;
                rx_state = ST_MAP;
                continue;
            }
            if (frame.type == PROTO_VIEW_SNAPSHOT) {
                if (frame.nbytes != sizeof(struct proto_view_snapshot)) {
                    return -1;
                }
                rx_state = ST_SNAP;
                continue;
            }
            if (frame.type == PROTO_VIEW_BUNDLE) {
                if (frame.nbytes < sizeof(struct proto_view_bundle)) {
                    return -1;
                }
                bundle_remain = frame.nbytes;
                bundle_left = 0;
                bundle_need = 0;
                bundle_actor = 0;
                bundle_kind = 0;
                rx_state = ST_BUNDLE;
                continue;
            }
            if (frame.type == PROTO_VIEW_DELTA) {
                if (frame.nbytes < sizeof(struct proto_view_delta) ||
                    frame.nbytes > sizeof delta_buf) {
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
            } else if (frame.type == PROTO_VIEW_DESIRE) {
                if (frame.nbytes > AGENT_ENVELOPE_MAX) {
                    skip_left = frame.nbytes;
                    rx_state = ST_SKIP;
                    continue;
                }
                free(desire_buf);
                desire_buf = malloc(frame.nbytes == 0 ? 1u : frame.nbytes);
                if (desire_buf == NULL) {
                    skip_left = frame.nbytes;
                    rx_state = ST_SKIP;
                    continue;
                }
                desire_need = frame.nbytes;
                desire_fill = 0;
                rx_state = ST_DESIRE;
                continue;
            } else if (frame.type == PROTO_VIEW_LEAF_GRID) {
                if (frame.nbytes < sizeof(struct proto_view_leaf_grid) + 1u ||
                    frame.nbytes > sizeof(struct proto_view_leaf_grid) + 1u + PROTO_TEAM_NAME_MAX) {
                    return -1;
                }
                free(map_buf);
                map_buf = malloc(frame.nbytes);
                if (map_buf == NULL) {
                    return belief_failed();
                }
                map_need = frame.nbytes;
                map_fill = 0;
                map_kind = frame.type;
                rx_state = ST_MAP;
                continue;
            } else if (frame.type == PROTO_VIEW_INSPECT_REQUEST) {
                if (frame.nbytes > AGENT_ENVELOPE_MAX) {
                    skip_left = frame.nbytes;
                    rx_state = ST_SKIP;
                    continue;
                }
                free(request_buf);
                request_buf = malloc(frame.nbytes == 0 ? 1u : frame.nbytes);
                if (request_buf == NULL) {
                    skip_left = frame.nbytes;
                    rx_state = ST_SKIP;
                    continue;
                }
                request_need = frame.nbytes;
                request_fill = 0;
                rx_state = ST_REQUEST;
                continue;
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
        if (rx_state == ST_DESIRE) {
            size_t avail = rx_len - rx_off;
            size_t need = desire_need - desire_fill;
            size_t take = need < avail ? need : avail;
            if (take != 0 && desire_buf != NULL) {
                memcpy(desire_buf + desire_fill, rx_buf + rx_off, take);
            }
            rx_off += take;
            desire_fill += take;
            if (desire_fill < desire_need) {
                return 0;
            }
            (void)agent_desire_offer(agent_current_slot(), desire_buf, (uint32_t)desire_need);
            free(desire_buf);
            desire_buf = NULL;
            desire_fill = 0;
            desire_need = 0;
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_REQUEST) {
            size_t avail = rx_len - rx_off;
            size_t need = request_need - request_fill;
            size_t take = need < avail ? need : avail;
            if (take != 0 && request_buf != NULL) {
                memcpy(request_buf + request_fill, rx_buf + rx_off, take);
            }
            rx_off += take;
            request_fill += take;
            if (request_fill < request_need) {
                return 0;
            }
            (void)agent_inspect_request_offer(agent_current_slot(), request_buf,
                                              (uint32_t)request_need);
            free(request_buf);
            request_buf = NULL;
            request_fill = 0;
            request_need = 0;
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_ROSTER) {
            struct proto_view_roster note;
            if (!pull(&note, sizeof note)) {
                return 0;
            }
            {
                int had = 0;
                if (note.op == PROTO_ROSTER_DEATH) {
                    had = agent_roster_has(agent_current_slot(), note.actor_id);
                }
                if (note.reserved != 0 ||
                    (note.op != PROTO_ROSTER_BIRTH && note.op != PROTO_ROSTER_DEATH) ||
                    agent_roster_apply(agent_current_slot(), note.op, note.actor_id,
                                       note.object_id) != 0) {
                    return -1;
                }
                if (had) {
                    agent_log_life(note.actor_id, note.object_id);
                }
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
        if (rx_state == ST_ACCOUNT) {
            uint8_t raw[sizeof(struct proto_view_account) + PROTO_TEAM_NAME_MAX];
            struct proto_view_account body;
            uint32_t extra;
            int opened;

            if (rx_frame.nbytes > sizeof raw) {
                return -1;
            }
            /* pull returns 0 without consuming. The name bytes must
             * be available with the body, or the next drive reads
             * them as a new frame.
             */
            if (!pull(raw, rx_frame.nbytes)) {
                return 0;
            }
            memcpy(&body, raw, sizeof body);
            extra = rx_frame.nbytes - (uint32_t)sizeof body;
            if (body.reserved1 != 0 || body.reserved2 != 0 || body.team_len != extra ||
                (body.team_map != 0 && body.team_map != 1) ||
                (body.team_map == 0 && body.team_len == 0) ||
                (body.team_len != 0 &&
                 !proto_team_name_ok(raw + sizeof body, body.team_len))) {
                return belief_failed();
            }
            if (body.team_map == 0) {
                agent_belief_saw_other(agent_current_slot());
                rx_state = ST_FRAME;
                continue;
            }
            opened = agent_belief_open(agent_current_slot());
            if (opened == -2) {
                return -1;
            }
            if (opened < 0) {
                return belief_failed();
            }
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_MAP) {
            size_t avail = rx_len - rx_off;
            size_t take = map_need - map_fill;
            int rc;

            if (take > avail) {
                take = avail;
            }
            if (take != 0) {
                memcpy(map_buf + map_fill, rx_buf + rx_off, take);
                rx_off += take;
                map_fill += take;
            }
            if (map_fill < map_need) {
                return 0;
            }
            {
                int grid = map_kind == (uint16_t)PROTO_VIEW_LEAF_GRID;

                if (grid) {
                    rc = apply_leaf_grid(map_buf, (uint32_t)map_need);
                } else {
                    rc = agent_belief_delta(agent_current_slot(), map_buf, (uint32_t)map_need);
                }
                free(map_buf);
                map_buf = NULL;
                map_fill = 0;
                map_need = 0;
                map_kind = 0;
                if (rc < 0) {
                    if (!grid) {
                        worker_note("belief map load failed\n");
                        agent_log_error("belief-map failed");
                    }
                    return -1;
                }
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
            note_view_reject(rej.reason, rej.action_id, rej.resume_token, rej.token_len);
            if (rej.reason == PROTO_VIEW_REJECT_NOT_ALLOWED ||
                rej.reason == PROTO_VIEW_REJECT_STALE ||
                rej.reason == PROTO_VIEW_REJECT_EXPIRED ||
                rej.reason == PROTO_VIEW_REJECT_BAD_SCHEMA ||
                rej.reason == PROTO_VIEW_REJECT_UNKNOWN ||
                rej.reason == PROTO_VIEW_REJECT_BUSY) {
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
            if (rx_snap.ruleset_id == 6u) {
                uint8_t raw[sizeof(struct proto_view6_window) +
                            PROTO_VIEW6_CELLS * sizeof(struct proto_map6_cell)];
                const uint8_t *next = NULL;
                size_t n = sizeof raw;

                if (rx_snap.cell_count != PROTO_VIEW6_CELLS) {
                    return -1;
                }
                if (!have_bytes(n)) {
                    return 0;
                }
                if (!pull(raw, n)) {
                    return 0;
                }
                if (fill_view6_cells(&rx_view, raw, raw + n, &next) != 0 || next != raw + n) {
                    return -1;
                }
            } else {
                size_t n = (size_t)rx_snap.cell_count * sizeof(struct proto_map_cell);
                if (!have_bytes(n)) {
                    return 0;
                }
                if (n != 0 && !pull(rx_view.cells, n)) {
                    return 0;
                }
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
            {
                uint64_t tail_account = agent_session_account();
                uint64_t unit = 0;
                if (agent_roster_earliest(agent_current_slot(), &unit)) {
                    tail_account = unit;
                }
                rc = rules->read_tail(&cursor, &rx_view, tail_account);
            }
            if (rc == 1) {
                return 0;
            }
            if (rc != 0) {
                return -1;
            }
            if (cursor.p < rx_buf + rx_off || cursor.p > rx_buf + rx_len) {
                return -1;
            }
            agent_afford_stage_ready();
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
            } else {
                struct agent_observed fresh;

                if (agent_view_copy(&fresh) == 0 && absorb_observed(&fresh) != 0) {
                    return -1;
                }
            }
            rx_state = ST_FRAME;
            continue;
        }
        if (rx_state == ST_BUNDLE) {
            struct proto_view_bundle bundle;
            if (!pull(&bundle, sizeof bundle)) {
                return 0;
            }
            if (bundle_remain < sizeof bundle || bundle.reserved != 0 ||
                bundle.count > PROTO_ACTOR_CAP) {
                return -1;
            }
            bundle_remain -= (uint32_t)sizeof bundle;
            if (agent_view_bundle_begin(bundle.generation, bundle.count) != 0) {
                return -1;
            }
            if (bundle.count == 0) {
                if (bundle_remain != 0) {
                    agent_view_bundle_abort();
                    return -1;
                }
                rx_state = ST_FRAME;
                if (agent_view_bundle_commit() != 0) {
                    if (request_full() != 0) {
                        return -1;
                    }
                } else if (absorb_fronts() != 0) {
                    return -1;
                }
                continue;
            }
            bundle_left = bundle.count;
            rx_state = ST_BENTRY;
            continue;
        }
        if (rx_state == ST_BENTRY) {
            struct proto_view_bundle_entry ent;
            if (bundle_remain < sizeof ent) {
                agent_view_bundle_abort();
                return -1;
            }
            if (!pull(&ent, sizeof ent)) {
                return 0;
            }
            bundle_remain -= (uint32_t)sizeof ent;
            if (ent.reserved != 0 || ent.actor_id == 0 ||
                (ent.kind != (uint16_t)PROTO_VIEW_SNAPSHOT &&
                 ent.kind != (uint16_t)PROTO_VIEW_DELTA) ||
                ent.nbytes > bundle_remain) {
                agent_view_bundle_abort();
                return -1;
            }
            bundle_actor = ent.actor_id;
            bundle_kind = ent.kind;
            bundle_need = ent.nbytes;
            rx_state = ST_BPAY;
            continue;
        }
        if (rx_state == ST_BPAY) {
            int rc;
            if (bundle_need > RX_CAP) {
                if (bundle_refuse() != 0) {
                    return -1;
                }
                continue;
            }
            if (!have_bytes(bundle_need)) {
                return 0;
            }
            rc = store_bundle_payload(rx_buf + rx_off, bundle_need);
            rx_off += bundle_need;
            bundle_remain -= bundle_need;
            if (rc != 0) {
                agent_view_bundle_abort();
                if (rc == -2) {
                    return -1;
                }
                skip_left = bundle_remain;
                bundle_remain = 0;
                bundle_left = 0;
                rx_state = ST_SKIP;
                if (request_full() != 0) {
                    return -1;
                }
                continue;
            }
            if (bundle_entry_done() != 0) {
                return -1;
            }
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

static void reset_io(void) {
    sock = -1;
    publish_fd();
    __atomic_store_n(&hello_flag, 0, __ATOMIC_RELEASE);
    close_before_hello = 0;
    login_said = 0;
    next_hb = 0;
    rx_len = 0;
    rx_off = 0;
    rx_state = ST_FRAME;
    skip_left = 0;
    hold_on = 0;
    active_rules = NULL;
    act_count = 0;
    delta_fill = 0;
    delta_need = 0;
    bundle_remain = 0;
    bundle_left = 0;
    bundle_need = 0;
    bundle_actor = 0;
    bundle_kind = 0;
    free(map_buf);
    map_buf = NULL;
    free(desire_buf);
    desire_buf = NULL;
    desire_fill = 0;
    desire_need = 0;
    free(request_buf);
    request_buf = NULL;
    request_fill = 0;
    request_need = 0;
    map_fill = 0;
    map_need = 0;
    map_kind = 0;
    memset(&rx_frame, 0, sizeof rx_frame);
    memset(&rx_snap, 0, sizeof rx_snap);
}

static void park_gate(struct conn_gate *g) {
    pthread_mutex_lock(&g->start_mu);
    g->parked = 1;
    pthread_cond_broadcast(&g->start_cv);
    while (!g->start_go && !session_stop) {
        pthread_cond_wait(&g->start_cv, &g->start_mu);
    }
    g->start_go = 0;
    g->parked = 0;
    pthread_mutex_unlock(&g->start_mu);
}

static void *socket_main(void *arg) {
    int slot = (int)(intptr_t)arg;
    struct conn_gate *g = &gates[slot];
    agent_io_slot_set(slot);
    agent_block_signals();
    pthread_setname_np(pthread_self(), "agent-view");
    for (;;) {
        uint8_t key[32];
        char host[256];
        uint16_t port = 0;
        int flags;
        int intentional;
        park_gate(g);
        if (session_stop) {
            agent_belief_reset(slot);
            return NULL;
        }
        __atomic_store_n(&g->clearing, 0, __ATOMIC_RELEASE);
        reset_io();
        agent_roster_reset(slot);
        agent_command_reset_slot(slot);
        agent_echo_reset_slot(slot);
        agent_view_reset_slot(slot);
        agent_belief_reset(slot);
        memset(key, 0, sizeof key);
        memset(host, 0, sizeof host);
        if (read_key_file(key, host, sizeof host, &port) != 0) {
            explicit_bzero(key, sizeof key);
            hello_broadcast(0);
            continue;
        }
        sock = dial(host, port);
        publish_fd();
        if (sock < 0 || send_login(key) != 0 ||
            __atomic_load_n(&g->clearing, __ATOMIC_ACQUIRE)) {
            if (sock >= 0) {
                if (!__atomic_load_n(&g->clearing, __ATOMIC_ACQUIRE)) {
                    worker_note("login: send failed\n");
                }
                close(sock);
                sock = -1;
                publish_fd();
            }
            explicit_bzero(key, sizeof key);
            hello_broadcast(0);
            continue;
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
            if (session_stop || __atomic_load_n(&g->clearing, __ATOMIC_ACQUIRE)) {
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
            if (session_stop || __atomic_load_n(&g->clearing, __ATOMIC_ACQUIRE)) {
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
        intentional = session_stop || __atomic_load_n(&g->clearing, __ATOMIC_ACQUIRE);
        if (!__atomic_load_n(&hello_flag, __ATOMIC_ACQUIRE)) {
            if (!intentional && !login_said) {
                if (close_before_hello) {
                    worker_note("login: connection closed before HELLO\n");
                } else {
                    worker_note("login: failed before HELLO\n");
                }
            }
            hello_broadcast(0);
        } else if (!intentional) {
            worker_note("view: socket closed\n");
            if (nconns <= 1) {
                _exit(1);
            }
            pthread_mutex_lock(&g->start_mu);
            g->ready = 0;
            pthread_mutex_unlock(&g->start_mu);
        }
        if (sock >= 0) {
            close(sock);
            sock = -1;
            publish_fd();
        }
        if (!session_stop) {
            agent_command_reset_slot(slot);
            agent_echo_reset_slot(slot);
            agent_view_reset_slot(slot);
            agent_belief_reset(slot);
        }
    }
    return NULL;
}

static void init_gates(void) {
    pthread_condattr_t attr;
    int i;
    if (gates_inited) {
        return;
    }
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    for (i = 0; i < AGENT_SLOT_MAX; i++) {
        pthread_mutex_init(&gates[i].hello_mu, NULL);
        pthread_mutex_init(&gates[i].start_mu, NULL);
        pthread_mutex_init(&gates[i].echo_mu, NULL);
        pthread_cond_init(&gates[i].hello_cv, &attr);
        pthread_cond_init(&gates[i].start_cv, &attr);
        gates[i].fd_pub = -1;
        gates[i].io_sock = -1;
    }
    pthread_condattr_destroy(&attr);
    gates_inited = 1;
}

void agent_layer_set_limits(int connections, int slots) {
    if (connections < 1) {
        connections = 1;
    }
    if (connections > AGENT_SLOT_MAX) {
        connections = AGENT_SLOT_MAX;
    }
    if (slots < 1) {
        slots = connections;
    }
    if (slots > AGENT_SLOT_MAX) {
        slots = AGENT_SLOT_MAX;
    }
    if (slots > connections) {
        slots = connections;
    }
    nconns = connections;
    nslots = slots;
}

int agent_layer_connections(void) {
    return nconns;
}

int agent_layer_slots(void) {
    return nslots;
}

void agent_echo_reset_slot(int slot) {
    struct conn_gate *g;
    init_gates();
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    g = &gates[slot];
    pthread_mutex_lock(&g->echo_mu);
    g->sent_i = 0;
    g->sent_n = 0;
    g->echo_r = 0;
    g->echo_w = 0;
    g->echo_n = 0;
    memset(g->sent_tok, 0, sizeof g->sent_tok);
    memset(g->echoes, 0, sizeof g->echoes);
    pthread_mutex_unlock(&g->echo_mu);
}

int agent_echo_take_slot(int slot, char *dst, int dst_len, int *token_len,
                         int *kind, int *code,
                         uint64_t *world_version, uint64_t *agent_version) {
    agent_alien_slot_set(slot);
    return agent_echo_take(dst, dst_len, token_len, kind, code, world_version, agent_version);
}

static int wait_hello(struct conn_gate *g) {
    struct timespec ts;
    int ok;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += 30;
    pthread_mutex_lock(&g->hello_mu);
    while (!g->hello_ok && !g->login_failed) {
        int rc = pthread_cond_timedwait(&g->hello_cv, &g->hello_mu, &ts);
        if (rc == ETIMEDOUT) {
            g->login_failed = 1;
            worker_note("login: hello timed out\n");
            break;
        }
    }
    ok = g->hello_ok && !g->login_failed;
    pthread_mutex_unlock(&g->hello_mu);
    return ok;
}

static void wake_slot(struct conn_gate *g) {
    pthread_mutex_lock(&g->start_mu);
    g->start_go = 1;
    pthread_cond_broadcast(&g->start_cv);
    pthread_mutex_unlock(&g->start_mu);
}

void agent_layer_configure(const char *cnf, const char *game, const char *database,
                           const char *core) {
    int i;
    (void)game;
    init_gates();
    agent_log_configure(cnf, database);
    agent_script_configure(cnf, database, core);
    agent_command_init();
    /* Socket threads exist before SBCL. pthread_create after the image
       is up is wrapped by the runtime and re-enters Lisp. */
    agent_log_start();
    for (i = 0; i < nconns; i++) {
        if (gates[i].thread_up) {
            continue;
        }
        if (pthread_create(&gates[i].thread, NULL, socket_main, (void *)(intptr_t)i) == 0) {
            gates[i].thread_up = 1;
        }
    }
}

static void wait_parked(struct conn_gate *g);

static int name_len_ok(const char *s, size_t *n_out) {
    size_t n;
    if (!s) {
        return 0;
    }
    n = strlen(s);
    if (n == 0 || n > 31) {
        return 0;
    }
    *n_out = n;
    return 1;
}

/* Display name. Empty, longer than 63, a slash, "." , or ".." cannot
 * be a cache directory.
 */
static int caste_name_ok(const char *s, size_t *n_out) {
    size_t n;
    if (!s) {
        return 0;
    }
    n = strlen(s);
    if (n == 0 || n > 63 || strchr(s, '/') != NULL) {
        return 0;
    }
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) {
        return 0;
    }
    *n_out = n;
    return 1;
}

static void release_occupied(struct conn_gate *g) {
    pthread_mutex_lock(&g->start_mu);
    g->occupied = 0;
    g->ready = 0;
    g->loaded = 0;
    g->caste = 0;
    g->selector[0] = '\0';
    g->io_identity[0] = '\0';
    g->io_caste[0] = '\0';
    pthread_mutex_unlock(&g->start_mu);
}

int agent_layer_caste(void) {
    struct conn_gate *g;
    int id;
    if (!gates_inited) {
        return 0;
    }
    g = io_gate();
    pthread_mutex_lock(&g->start_mu);
    id = g->caste;
    pthread_mutex_unlock(&g->start_mu);
    if (id < 1) {
        return 0;
    }
    return id;
}

int agent_gate_names(int slot, char *agent, size_t agent_n, char *caste, size_t caste_n) {
    struct conn_gate *g;
    if (!gates_inited || slot < 0 || slot >= AGENT_SLOT_MAX || agent == NULL || agent_n == 0 ||
        caste == NULL || caste_n == 0) {
        return -1;
    }
    g = &gates[slot];
    pthread_mutex_lock(&g->start_mu);
    snprintf(agent, agent_n, "%s", g->io_identity);
    snprintf(caste, caste_n, "%s", g->io_caste);
    pthread_mutex_unlock(&g->start_mu);
    if (agent[0] == '\0' || caste[0] == '\0') {
        return -1;
    }
    return 0;
}

int agent_layer_on_load(int slot, int caste, int wire_type, const char *key,
                        const char *script, const char *caste_name) {
    struct conn_gate *g;
    size_t key_n;
    size_t script_n;
    size_t caste_n;
    if (!gates_inited) {
        return 3;
    }
    if (slot < 0 || slot >= nslots || slot >= nconns) {
        return 3;
    }
    if (wire_type != PROTO_LOGIN_AGENT || caste < 0) {
        return 3;
    }
    if (!name_len_ok(key, &key_n) || !name_len_ok(script, &script_n) ||
        !caste_name_ok(caste_name, &caste_n)) {
        return 3;
    }
    g = &gates[slot];
    if (!g->thread_up) {
        return 3;
    }
    pthread_mutex_lock(&g->start_mu);
    if (g->occupied) {
        pthread_mutex_unlock(&g->start_mu);
        return 3;
    }
    g->occupied = 1;
    g->ready = 0;
    g->loaded = 0;
    g->caste = caste;
    memcpy(g->selector, script, script_n);
    g->selector[script_n] = '\0';
    g->io_login_type = wire_type;
    memcpy(g->io_identity, key, key_n);
    g->io_identity[key_n] = '\0';
    memcpy(g->io_caste, caste_name, caste_n);
    g->io_caste[caste_n] = '\0';
    __atomic_store_n(&g->clearing, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g->start_mu);
    if (agent_script_prepare(script) != 0) {
        release_occupied(g);
        return 1;
    }
    pthread_mutex_lock(&g->hello_mu);
    g->hello_ok = 0;
    g->login_failed = 0;
    pthread_mutex_unlock(&g->hello_mu);
    log_set_who(g->io_identity);
    wake_slot(g);
    if (!wait_hello(g)) {
        __atomic_store_n(&g->clearing, 1, __ATOMIC_RELEASE);
        {
            int fd = __atomic_load_n(&g->fd_pub, __ATOMIC_ACQUIRE);
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
        }
        wait_parked(g);
        release_occupied(g);
        return 2;
    }
    return 0;
}

void agent_layer_mark_ready(int slot) {
    struct conn_gate *g;
    if (slot < 0 || slot >= AGENT_SLOT_MAX) {
        return;
    }
    g = &gates[slot];
    if (agent_belief_wait(slot) != 0) {
        int fd;

        __atomic_store_n(&g->clearing, 1, __ATOMIC_RELEASE);
        fd = __atomic_load_n(&g->fd_pub, __ATOMIC_ACQUIRE);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
        return;
    }
    pthread_mutex_lock(&g->start_mu);
    g->ready = 1;
    g->loaded = 1;
    pthread_mutex_unlock(&g->start_mu);
}

int agent_layer_clear_begin(int slot, int *unload) {
    struct conn_gate *g;
    char selector[32];
    int ready;
    int loaded;
    if (slot < 0 || slot >= nslots) {
        return 3;
    }
    g = &gates[slot];
    pthread_mutex_lock(&g->start_mu);
    ready = g->ready;
    loaded = g->loaded;
    if (g->selector[0]) {
        memcpy(selector, g->selector, sizeof selector);
        selector[31] = '\0';
    } else {
        selector[0] = '\0';
    }
    pthread_mutex_unlock(&g->start_mu);
    worker_note("clear slot %d %s %s\n", slot, selector[0] ? selector : "-",
                ready ? "ready" : "not-ready");
    if (unload) {
        *unload = loaded || ready;
    }
    return 0;
}

static void wait_parked(struct conn_gate *g) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&g->start_mu);
    while (!g->parked && !session_stop) {
        int rc = pthread_cond_timedwait(&g->start_cv, &g->start_mu, &ts);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&g->start_mu);
}

void agent_layer_clear_finish(int slot) {
    struct conn_gate *g;
    int fd;
    if (slot < 0 || slot >= nslots) {
        return;
    }
    g = &gates[slot];
    __atomic_store_n(&g->clearing, 1, __ATOMIC_RELEASE);
    fd = __atomic_load_n(&g->fd_pub, __ATOMIC_ACQUIRE);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
    agent_command_kick(slot);
    wait_parked(g);
    agent_echo_reset_slot(slot);
    agent_command_reset_slot(slot);
    agent_view_reset_slot(slot);
    pthread_mutex_lock(&g->start_mu);
    g->ready = 0;
    g->loaded = 0;
    g->occupied = 0;
    g->caste = 0;
    g->selector[0] = '\0';
    g->io_identity[0] = '\0';
    g->io_caste[0] = '\0';
    pthread_mutex_unlock(&g->start_mu);
}

void agent_layer_shutdown(void) {
    int i;
    session_stop = 1;
    if (gates_inited) {
        for (i = 0; i < AGENT_SLOT_MAX; i++) {
            int fd;
            pthread_mutex_lock(&gates[i].start_mu);
            pthread_cond_broadcast(&gates[i].start_cv);
            pthread_mutex_unlock(&gates[i].start_mu);
            fd = __atomic_load_n(&gates[i].fd_pub, __ATOMIC_ACQUIRE);
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
            agent_command_kick(i);
        }
    }
    for (i = 0; i < nconns && i < AGENT_SLOT_MAX; i++) {
        if (gates[i].thread_up) {
            pthread_join(gates[i].thread, NULL);
            gates[i].thread_up = 0;
        }
    }
    agent_log_stop();
}
