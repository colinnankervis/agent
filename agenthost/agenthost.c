/* Per-game supervisor. No SBCL, no view socket, no .key read.
   The control thread is the only publisher and the only consumer
   of every ring. The logger thread inserts and does not touch them. */
#include "lisp_plane.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mysql.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

#include "log_line.h"

#define HLOG_CAP 64

struct hlog_slot {
    uint64_t sim_tick;
    uint64_t generation;
    char event_kind[33];
    char action[33];
    char target[65];
    char outcome[33];
};

struct slot_spec {
    int slot;
    int caste_id;
    char selector[32];
    uint64_t op_id;
    int op;
    int ready;
    int answered;
};

struct worker_spec {
    char name[32];
    int kind;
    int start_sent;
    uint64_t start_id;
    int expect_exit;
    int backoff_ms;
    int64_t next_spawn_ms;
    int phase1;
    int threads;
    int connections;
    int nslots;
    int boot;
    struct slot_spec slots[PLANE_POOL_MAX];
};

struct limit_spec {
    char name[32];
    int threads;
    int connections;
    int used;
};

static char game_name[64];
static char cnf_path[PATH_MAX];
static char core_path[PATH_MAX];
static char worker_path[PATH_MAX];
static char game_root[PATH_MAX];
static char database[64];
static int opt_core;
static int opt_worker;
static int pool_size = 2;
static int think_hz = 2;
static struct worker_spec specs[PLANE_WORKERS_MAX];
static int nspecs;
static struct limit_spec limits[PLANE_WORKERS_MAX];
static int nlimits;
static int prove_clear = -1;
static struct plane *plane;
static int signal_fd = -1;
static int shutting_down;
static int kill_fast;
static int reload_req;
static uint64_t next_id = 1;

static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_cv = PTHREAD_COND_INITIALIZER;
static struct hlog_slot log_q[HLOG_CAP];
static uint32_t log_head;
static uint32_t log_count;
static uint64_t log_dropped;
static int log_stop;
static int log_told;
static pthread_t log_thread;
static int log_thread_up;

__attribute__((format(printf, 1, 2)))
static void note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_linev(stderr, "agenthost", fmt, ap);
    va_end(ap);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void copy_str(char *dst, size_t n, const char *src) {
    if (n == 0) {
        return;
    }
    snprintf(dst, n, "%s", src ? src : "");
}

static int name_ok(const char *s) {
    size_t i;
    size_t n;
    if (!s || !s[0]) {
        return 0;
    }
    n = strlen(s);
    if (n > 31) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0])) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        /* A hyphen is an identity character (deer-01). It is not a path separator. */
        if (!isalnum(c) && c != '_' && c != '-') {
            return 0;
        }
    }
    return 1;
}

static int db_name_ok(const char *s) {
    size_t i;
    size_t n;
    if (!s || !s[0]) {
        return 0;
    }
    n = strlen(s);
    if (n > 63) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0])) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_') {
            return 0;
        }
    }
    return 1;
}

static void host_log(const char *kind, const char *action, const char *target, const char *outcome) {
    struct hlog_slot slot;
    memset(&slot, 0, sizeof slot);
    slot.sim_tick = 0;
    slot.generation = 0;
    copy_str(slot.event_kind, sizeof slot.event_kind, kind);
    copy_str(slot.action, sizeof slot.action, action);
    copy_str(slot.target, sizeof slot.target, target);
    copy_str(slot.outcome, sizeof slot.outcome, outcome);
    note("%s %s %s %s\n", slot.event_kind, slot.action, slot.target, slot.outcome);
    pthread_mutex_lock(&log_mu);
    if (log_count >= HLOG_CAP) {
        log_dropped++;
        pthread_mutex_unlock(&log_mu);
        if (log_dropped == 1) {
            note("agent_log dropped\n");
        }
        return;
    }
    log_q[(log_head + log_count) % HLOG_CAP] = slot;
    log_count++;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
}

static void bind_str(MYSQL_BIND *b, const char *s, unsigned long *len) {
    memset(b, 0, sizeof *b);
    *len = (unsigned long)strlen(s);
    b->buffer_type = MYSQL_TYPE_STRING;
    b->buffer = (char *)s;
    b->buffer_length = *len;
    b->length = len;
}

static void bind_u64(MYSQL_BIND *b, uint64_t *value) {
    memset(b, 0, sizeof *b);
    b->buffer_type = MYSQL_TYPE_LONGLONG;
    b->buffer = value;
    b->is_unsigned = 1;
}

static int insert_log(MYSQL *db, const struct hlog_slot *slot) {
    static const char sql[] =
        "INSERT INTO agent_log "
        "(sim_tick, generation, event_kind, agent_id, action, command, target, target_kind, comment, outcome) "
        "VALUES (?, ?, ?, NULL, ?, NULL, ?, NULL, NULL, ?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[6];
    unsigned long lens[4];
    char target[33];
    size_t n;
    uint64_t tick;
    uint64_t generation;

    tick = slot->sim_tick;
    generation = slot->generation;
    n = strlen(slot->target);
    if (n >= sizeof target) {
        n = sizeof target - 1;
    }
    memcpy(target, slot->target, n);
    target[n] = '\0';
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    bind_u64(&b[0], &tick);
    bind_u64(&b[1], &generation);
    bind_str(&b[2], slot->event_kind, &lens[0]);
    bind_str(&b[3], slot->action, &lens[1]);
    bind_str(&b[4], target, &lens[2]);
    bind_str(&b[5], slot->outcome, &lens[3]);
    if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0 ||
        mysql_stmt_bind_param(st, b) != 0 ||
        mysql_stmt_execute(st) != 0) {
        note("agent_log: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static MYSQL *connect_game(void) {
    MYSQL *db;
    unsigned int timeout = 2;
    if (!database[0]) {
        return NULL;
    }
    db = mysql_init(NULL);
    if (!db) {
        return NULL;
    }
    mysql_options(db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, database, 0, NULL, 0)) {
        if (!log_told) {
            note("agent_log: %s\n", mysql_error(db));
            log_told = 1;
        }
        mysql_close(db);
        return NULL;
    }
    mysql_autocommit(db, 1);
    mysql_set_character_set(db, "utf8mb4");
    return db;
}

static void *logger_main(void *unused) {
    MYSQL *db = NULL;
    (void)unused;
    pthread_setname_np(pthread_self(), "host-log");
    if (!database[0]) {
        if (!log_told) {
            note("agent_log: no database, inserts skipped\n");
            log_told = 1;
        }
    }
    for (;;) {
        struct hlog_slot slot;
        int have = 0;
        int stop;

        pthread_mutex_lock(&log_mu);
        while (log_count == 0 && !log_stop) {
            pthread_cond_wait(&log_cv, &log_mu);
        }
        stop = log_stop;
        if (log_count > 0) {
            slot = log_q[log_head];
            have = 1;
        }
        pthread_mutex_unlock(&log_mu);
        if (!have) {
            if (stop) {
                break;
            }
            continue;
        }
        if (database[0] && !stop) {
            int64_t deadline = mono_ms() + 60000;
            for (;;) {
                int leave;
                pthread_mutex_lock(&log_mu);
                leave = log_stop;
                pthread_mutex_unlock(&log_mu);
                if (leave) {
                    break;
                }
                if (!db) {
                    db = connect_game();
                }
                if (db && insert_log(db, &slot) == 0) {
                    break;
                }
                if (db) {
                    mysql_close(db);
                    db = NULL;
                }
                pthread_mutex_lock(&log_mu);
                leave = log_stop;
                pthread_mutex_unlock(&log_mu);
                if (leave || mono_ms() >= deadline) {
                    break;
                }
                struct timespec ts = {0, 200 * 1000 * 1000};
                nanosleep(&ts, NULL);
            }
        }
        pthread_mutex_lock(&log_mu);
        if (log_count > 0) {
            log_head = (log_head + 1) % HLOG_CAP;
            log_count--;
        }
        stop = log_stop && log_count == 0;
        pthread_mutex_unlock(&log_mu);
        if (stop) {
            break;
        }
    }
    if (db) {
        mysql_close(db);
    }
    return NULL;
}

static void logger_start(void) {
    if (pthread_create(&log_thread, NULL, logger_main, NULL) == 0) {
        log_thread_up = 1;
    }
}

static void logger_stop(void) {
    if (!log_thread_up) {
        return;
    }
    pthread_mutex_lock(&log_mu);
    log_stop = 1;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
    pthread_join(log_thread, NULL);
    log_thread_up = 0;
}

static int lookup_database(void) {
    MYSQL *db;
    MYSQL_STMT *st;
    MYSQL_BIND in, out;
    unsigned long in_len, out_len = 0;
    char found[65];
    my_bool is_null = 0;
    my_bool err = 0;
    unsigned int timeout = 2;
    static const char sql[] =
        "SELECT database_name FROM catalog WHERE game_name = ? OR config_name = ? LIMIT 1";
    int rc = -1;

    db = mysql_init(NULL);
    if (!db) {
        return -1;
    }
    mysql_options(db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, "core", 0, NULL, 0)) {
        note("catalog: %s\n", mysql_error(db));
        mysql_close(db);
        return -1;
    }
    st = mysql_stmt_init(db);
    if (!st || mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0) {
        note("catalog: %s\n", st ? mysql_stmt_error(st) : mysql_error(db));
        if (st) {
            mysql_stmt_close(st);
        }
        mysql_close(db);
        return -1;
    }
    memset(&in, 0, sizeof in);
    memset(&out, 0, sizeof out);
    memset(found, 0, sizeof found);
    in_len = (unsigned long)strlen(game_name);
    in.buffer_type = MYSQL_TYPE_STRING;
    in.buffer = game_name;
    in.buffer_length = in_len;
    in.length = &in_len;
    /* Two placeholders, same value. Bind twice with two structs. */
    {
        MYSQL_BIND params[2];
        unsigned long lens[2];
        memset(params, 0, sizeof params);
        lens[0] = lens[1] = in_len;
        params[0] = in;
        params[1] = in;
        params[0].length = &lens[0];
        params[1].length = &lens[1];
        if (mysql_stmt_bind_param(st, params) != 0 || mysql_stmt_execute(st) != 0) {
            note("catalog: %s\n", mysql_stmt_error(st));
            mysql_stmt_close(st);
            mysql_close(db);
            return -1;
        }
    }
    out.buffer_type = MYSQL_TYPE_STRING;
    out.buffer = found;
    out.buffer_length = sizeof found - 1;
    out.length = &out_len;
    out.is_null = &is_null;
    out.error = &err;
    if (mysql_stmt_bind_result(st, &out) != 0 || mysql_stmt_store_result(st) != 0) {
        note("catalog: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        mysql_close(db);
        return -1;
    }
    if (mysql_stmt_fetch(st) == 0 && !is_null && !err && db_name_ok(found)) {
        copy_str(database, sizeof database, found);
        rc = 0;
    }
    mysql_stmt_close(st);
    mysql_close(db);
    return rc;
}

static int parse_i(const char *s, int *out) {
    char *end = NULL;
    long n;
    errno = 0;
    n = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || n < 0 || n > 100000) {
        return -1;
    }
    *out = (int)n;
    return 0;
}

static int read_host_conf(const char *path) {
    FILE *fp;
    char line[512];
    int lineno = 0;
    fp = fopen(path, "r");
    if (!fp) {
        note("cannot read %s: %s\n", path, strerror(errno));
        return -1;
    }
    nspecs = 0;
    nlimits = 0;
    while (fgets(line, sizeof line, fp)) {
        char *hash;
        char *tok[40];
        int nt = 0;
        int overflow = 0;
        char *p;
        lineno++;
        hash = strchr(line, '#');
        if (hash) {
            *hash = '\0';
        }
        p = line;
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
                p++;
            }
            if (!*p) {
                break;
            }
            if (nt >= 40) {
                overflow = 1;
                break;
            }
            tok[nt++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
                p++;
            }
            if (*p) {
                *p++ = '\0';
            }
        }
        if (overflow) {
            note("bad line in %s:%d\n", path, lineno);
            fclose(fp);
            return -1;
        }
        if (nt == 0) {
            continue;
        }
        if (strcmp(tok[0], "database") == 0 && nt == 2) {
            if (!db_name_ok(tok[1])) {
                note("bad database in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            copy_str(database, sizeof database, tok[1]);
            continue;
        }
        if (strcmp(tok[0], "pool") == 0 && nt == 2) {
            int n = 0;
            if (parse_i(tok[1], &n) != 0) {
                note("bad pool in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            if (n < 1) {
                n = 1;
            }
            if (n > PLANE_POOL_MAX) {
                n = PLANE_POOL_MAX;
            }
            pool_size = n;
            continue;
        }
        if (strcmp(tok[0], "think-hz") == 0 && nt == 2) {
            int n = 0;
            if (parse_i(tok[1], &n) != 0 || n < 1) {
                note("bad think-hz in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            if (n > 10) {
                n = 10;
            }
            think_hz = n;
            continue;
        }
        if (strcmp(tok[0], "worker") == 0 && nt == 3) {
            int kind = 0;
            int i;
            if (strcmp(tok[1], "agent") == 0) {
                kind = 2;
            } else if (strcmp(tok[1], "family") == 0) {
                kind = 3;
            }
            if (!kind || !name_ok(tok[2])) {
                note("bad worker in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            if (nspecs >= PLANE_WORKERS_MAX) {
                note("too many workers in %s\n", path);
                fclose(fp);
                return -1;
            }
            for (i = 0; i < nspecs; i++) {
                if (strcmp(specs[i].name, tok[2]) == 0) {
                    note("repeated worker %s in %s\n", tok[2], path);
                    fclose(fp);
                    return -1;
                }
            }
            memset(&specs[nspecs], 0, sizeof specs[nspecs]);
            copy_str(specs[nspecs].name, sizeof specs[nspecs].name, tok[2]);
            specs[nspecs].kind = kind;
            specs[nspecs].backoff_ms = 1000;
            nspecs++;
            continue;
        }
        if (strcmp(tok[0], "worker") == 0) {
            int groups;
            int g;
            int i;
            if (nt < 6 || ((nt - 2) % 4) != 0) {
                note("bad worker in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            groups = (nt - 2) / 4;
            if (groups < 1 || groups > PLANE_POOL_MAX || !name_ok(tok[1]) ||
                strcmp(tok[1], "agent") == 0 || strcmp(tok[1], "family") == 0) {
                note("bad worker in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            if (nspecs >= PLANE_WORKERS_MAX) {
                note("too many workers in %s\n", path);
                fclose(fp);
                return -1;
            }
            for (i = 0; i < nspecs; i++) {
                if (strcmp(specs[i].name, tok[1]) == 0) {
                    note("repeated worker %s in %s\n", tok[1], path);
                    fclose(fp);
                    return -1;
                }
            }
            memset(&specs[nspecs], 0, sizeof specs[nspecs]);
            copy_str(specs[nspecs].name, sizeof specs[nspecs].name, tok[1]);
            specs[nspecs].phase1 = 1;
            specs[nspecs].nslots = groups;
            specs[nspecs].backoff_ms = 1000;
            for (g = 0; g < groups; g++) {
                int caste = 0;
                int base = 2 + 4 * g;
                char *end = NULL;
                long slot_n;
                if (strncmp(tok[base], "slot", 4) != 0 || !isdigit((unsigned char)tok[base][4])) {
                    note("bad worker in %s:%d\n", path, lineno);
                    fclose(fp);
                    return -1;
                }
                errno = 0;
                slot_n = strtol(tok[base] + 4, &end, 10);
                if (errno != 0 || !end || *end != '\0' || slot_n != g) {
                    note("bad worker in %s:%d\n", path, lineno);
                    fclose(fp);
                    return -1;
                }
                if (strcmp(tok[base + 1], "caste_id") != 0) {
                    note("bad worker in %s:%d\n", path, lineno);
                    fclose(fp);
                    return -1;
                }
                errno = 0;
                caste = 0;
                {
                    long caste_n = strtol(tok[base + 2], &end, 10);
                    if (errno != 0 || !end || *end != '\0' || caste_n < 1 || caste_n > 2147483647L) {
                        note("bad worker in %s:%d\n", path, lineno);
                        fclose(fp);
                        return -1;
                    }
                    caste = (int)caste_n;
                }
                if (!name_ok(tok[base + 3])) {
                    note("bad worker in %s:%d\n", path, lineno);
                    fclose(fp);
                    return -1;
                }
                specs[nspecs].slots[g].slot = g;
                specs[nspecs].slots[g].caste_id = caste;
                copy_str(specs[nspecs].slots[g].selector, sizeof specs[nspecs].slots[g].selector,
                         tok[base + 3]);
            }
            nspecs++;
            continue;
        }
        if (strcmp(tok[0], "limits") == 0 && nt == 6) {
            int threads = 0;
            int connections = 0;
            int i;
            if (!name_ok(tok[1]) || strcmp(tok[2], "threads") != 0 ||
                strcmp(tok[4], "connections") != 0 || parse_i(tok[3], &threads) != 0 ||
                parse_i(tok[5], &connections) != 0 || threads < 1 || threads > PLANE_POOL_MAX ||
                connections < 1 || connections > PLANE_POOL_MAX) {
                note("bad limits in %s:%d\n", path, lineno);
                fclose(fp);
                return -1;
            }
            for (i = 0; i < nlimits; i++) {
                if (strcmp(limits[i].name, tok[1]) == 0) {
                    note("repeated limits %s in %s\n", tok[1], path);
                    fclose(fp);
                    return -1;
                }
            }
            if (nlimits >= PLANE_WORKERS_MAX) {
                note("too many limits in %s\n", path);
                fclose(fp);
                return -1;
            }
            memset(&limits[nlimits], 0, sizeof limits[nlimits]);
            copy_str(limits[nlimits].name, sizeof limits[nlimits].name, tok[1]);
            limits[nlimits].threads = threads;
            limits[nlimits].connections = connections;
            nlimits++;
            continue;
        }
        note("unknown key in %s:%d\n", path, lineno);
        fclose(fp);
        return -1;
    }
    {
        int i;
        int j;
        for (i = 0; i < nspecs; i++) {
            int found = 0;
            if (!specs[i].phase1) {
                for (j = 0; j < nlimits; j++) {
                    if (strcmp(limits[j].name, specs[i].name) == 0) {
                        note("limits on legacy worker %s in %s\n", specs[i].name, path);
                        fclose(fp);
                        return -1;
                    }
                }
                continue;
            }
            for (j = 0; j < nlimits; j++) {
                if (strcmp(limits[j].name, specs[i].name) != 0) {
                    continue;
                }
                if (limits[j].used) {
                    note("repeated limits %s in %s\n", limits[j].name, path);
                    fclose(fp);
                    return -1;
                }
                if (specs[i].nslots < 1 || specs[i].nslots > limits[j].threads ||
                    specs[i].nslots > limits[j].connections) {
                    note("bad limits in %s\n", path);
                    fclose(fp);
                    return -1;
                }
                specs[i].threads = limits[j].threads;
                specs[i].connections = limits[j].connections;
                limits[j].used = 1;
                found = 1;
                break;
            }
            if (!found) {
                note("missing limits for %s in %s\n", specs[i].name, path);
                fclose(fp);
                return -1;
            }
        }
        for (j = 0; j < nlimits; j++) {
            if (!limits[j].used) {
                note("limits without worker %s in %s\n", limits[j].name, path);
                fclose(fp);
                return -1;
            }
        }
    }
    fclose(fp);
    return 0;
}

static int beside_exe(const char *suffix, char *out, size_t outlen) {
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    char *slash;
    if (n <= 0) {
        return -1;
    }
    exe[n] = '\0';
    slash = strrchr(exe, '/');
    if (!slash) {
        return -1;
    }
    *slash = '\0';
    if (strlen(exe) + strlen(suffix) + 1 >= outlen) {
        return -1;
    }
    snprintf(out, outlen, "%s%s", exe, suffix);
    return 0;
}

static void resolve_bin(char *dst, size_t n, int from_flag, const char *env_key,
                        const char *suffix, const char *baked, int exec_bit) {
    int mode = exec_bit ? X_OK : R_OK;
    const char *env;
    char beside[PATH_MAX];
    if (from_flag && dst[0]) {
        return;
    }
    env = getenv(env_key);
    if (env && env[0] && access(env, mode) == 0) {
        copy_str(dst, n, env);
        return;
    }
    if (beside_exe(suffix, beside, sizeof beside) == 0 && access(beside, mode) == 0) {
        copy_str(dst, n, beside);
        return;
    }
    if (baked && baked[0]) {
        copy_str(dst, n, baked);
    }
}

static void usage(void) {
    note("usage: agenthost --game NAME --cnf PATH --core PATH --worker PATH --game-root PATH [--prove-clear N]\n");
}

static void parse_args(int argc, char **argv) {
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--game") == 0 && i + 1 < argc) {
            copy_str(game_name, sizeof game_name, argv[++i]);
            log_set_game(game_name);
        } else if (strcmp(argv[i], "--cnf") == 0 && i + 1 < argc) {
            copy_str(cnf_path, sizeof cnf_path, argv[++i]);
        } else if (strcmp(argv[i], "--core") == 0 && i + 1 < argc) {
            copy_str(core_path, sizeof core_path, argv[++i]);
            opt_core = 1;
        } else if (strcmp(argv[i], "--worker") == 0 && i + 1 < argc) {
            copy_str(worker_path, sizeof worker_path, argv[++i]);
            opt_worker = 1;
        } else if (strcmp(argv[i], "--game-root") == 0 && i + 1 < argc) {
            copy_str(game_root, sizeof game_root, argv[++i]);
        } else if (strcmp(argv[i], "--prove-clear") == 0 && i + 1 < argc) {
            int n = 0;
            if (parse_i(argv[++i], &n) != 0) {
                usage();
                exit(2);
            }
            prove_clear = n;
        } else {
            usage();
            exit(2);
        }
    }
}

static int cwd_ok(void) {
    char cwd[PATH_MAX];
    char suffix[96];
    size_t clen;
    size_t slen;
    if (!getcwd(cwd, sizeof cwd)) {
        note("getcwd: %s\n", strerror(errno));
        return -1;
    }
    snprintf(suffix, sizeof suffix, "/%s/agent", game_name);
    clen = strlen(cwd);
    slen = strlen(suffix);
    if (clen < slen || strcmp(cwd + clen - slen, suffix) != 0) {
        note("working directory %s is not %s\n", cwd, suffix);
        return -1;
    }
    return 0;
}

static void arm_signals(void) {
    sigset_t block;
    struct sigaction sa;
    sigemptyset(&block);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    signal_fd = signalfd(-1, &block, SFD_NONBLOCK | SFD_CLOEXEC);
    if (signal_fd < 0) {
        note("signalfd: %s\n", strerror(errno));
        exit(1);
    }
}

static int think_name_empty(const struct plane_msg *msg) {
    int i;
    for (i = 0; i < 32; i++) {
        if (msg->name[i] != '\0') {
            return 0;
        }
    }
    return 1;
}

static void send_start(int index) {
    struct plane_msg msg;
    uint32_t accepted = 0;
    int rc;
    memset(&msg, 0, sizeof msg);
    msg.id = next_id++;
    msg.op = PLANE_OP_START;
    msg.a = specs[index].kind;
    copy_str(msg.name, sizeof msg.name, specs[index].name);
    rc = plane_try_send(plane, index, &msg, 1, &accepted);
    if (rc == 0 && accepted == 1) {
        specs[index].start_sent = 1;
        specs[index].start_id = msg.id;
    }
}

static int send_slot_op(int index, int si, int op) {
    struct plane_msg msg;
    struct slot_spec *sl = &specs[index].slots[si];
    uint32_t accepted = 0;
    int rc;
    memset(&msg, 0, sizeof msg);
    msg.id = next_id++;
    msg.op = op;
    msg.a = sl->slot;
    if (op == PLANE_OP_LOAD) {
        msg.b = sl->caste_id;
        copy_str(msg.name, sizeof msg.name, sl->selector);
    }
    rc = plane_try_send(plane, index, &msg, 1, &accepted);
    if (rc == 0 && accepted == 1) {
        sl->op_id = msg.id;
        sl->op = op;
        return 0;
    }
    return -1;
}

static int loads_settled(int index) {
    int s;
    for (s = 0; s < specs[index].nslots; s++) {
        if (specs[index].slots[s].op_id != 0 || !specs[index].slots[s].answered) {
            return 0;
        }
    }
    return 1;
}

static void advance_phase1(int index) {
    struct worker_spec *w = &specs[index];
    int s;
    if (w->boot == 0) {
        int pending = 0;
        for (s = 0; s < w->nslots; s++) {
            if (w->slots[s].answered || w->slots[s].op_id != 0) {
                continue;
            }
            if (send_slot_op(index, s, PLANE_OP_LOAD) != 0) {
                pending = 1;
            }
        }
        if (!pending) {
            w->boot = 1;
        }
        return;
    }
    if (w->boot == 1) {
        if (!loads_settled(index)) {
            return;
        }
        if (prove_clear == 0 && w->nslots > 0 && w->slots[0].slot == 0 && w->slots[0].ready) {
            w->boot = 2;
        } else {
            w->boot = 6;
            return;
        }
    }
    if (w->boot == 2) {
        if (send_slot_op(index, 0, PLANE_OP_CLEAR) != 0) {
            return;
        }
        w->slots[0].ready = 0;
        w->boot = 3;
        return;
    }
    if (w->boot == 3) {
        if (w->slots[0].op_id != 0) {
            return;
        }
        w->slots[0].answered = 0;
        w->boot = 4;
    }
    if (w->boot == 4) {
        if (send_slot_op(index, 0, PLANE_OP_LOAD) != 0) {
            return;
        }
        w->boot = 5;
        return;
    }
    if (w->boot == 5) {
        if (w->slots[0].op_id != 0) {
            return;
        }
        w->boot = 6;
    }
}

static void send_one_think(int index, int32_t slot, int32_t caste) {
    struct plane_msg msg;
    uint32_t accepted = 0;
    memset(&msg, 0, sizeof msg);
    msg.id = next_id++;
    msg.op = PLANE_OP_THINK;
    msg.a = slot;
    msg.b = caste;
    if (!think_name_empty(&msg)) {
        note("THINK slot name is not empty\n");
        exit(1);
    }
    plane_try_send(plane, index, &msg, 1, &accepted);
}

static void send_thinks(void) {
    int i;
    for (i = 0; i < nspecs; i++) {
        uint32_t state = 0;
        int s;
        if (plane_worker_state(plane, i, &state) != 0 || state != PLANE_STATE_READY) {
            continue;
        }
        if (specs[i].phase1) {
            if (specs[i].boot != 6) {
                continue;
            }
            for (s = 0; s < specs[i].nslots; s++) {
                if (!specs[i].slots[s].ready) {
                    continue;
                }
                send_one_think(i, specs[i].slots[s].slot, specs[i].slots[s].caste_id);
            }
            continue;
        }
        if (!specs[i].start_sent) {
            continue;
        }
        send_one_think(i, 0, 0);
    }
}

static void drain_replies(void) {
    int i;
    for (i = 0; i < nspecs; i++) {
        struct plane_msg msgs[8];
        uint32_t got = 0;
        uint32_t n;
        if (plane_try_recv(plane, i, msgs, 8, &got) != 0) {
            continue;
        }
        for (n = 0; n < got; n++) {
            int s;
            if (specs[i].start_id != 0 && msgs[n].id == specs[i].start_id) {
                if (msgs[n].status == 0) {
                    specs[i].backoff_ms = 1000;
                } else {
                    char outcome[16];
                    snprintf(outcome, sizeof outcome, "%d", msgs[n].status);
                    host_log("worker", "fail", specs[i].name, outcome);
                }
                specs[i].start_id = 0;
            }
            for (s = 0; s < specs[i].nslots; s++) {
                struct slot_spec *sl = &specs[i].slots[s];
                char outcome[16];
                if (sl->op_id == 0 || msgs[n].id != sl->op_id) {
                    continue;
                }
                if (sl->op == PLANE_OP_LOAD) {
                    sl->ready = msgs[n].status == 0;
                    if (msgs[n].status != 0) {
                        snprintf(outcome, sizeof outcome, "%d", msgs[n].status);
                        host_log("worker", "fail", sl->selector, outcome);
                    }
                } else if (sl->op == PLANE_OP_CLEAR) {
                    sl->ready = 0;
                    if (msgs[n].status != 0) {
                        snprintf(outcome, sizeof outcome, "%d", msgs[n].status);
                        host_log("worker", "fail", sl->selector, outcome);
                    }
                }
                sl->op_id = 0;
                sl->answered = 1;
            }
        }
    }
}

static void spawn_one(int index) {
    long ncpu;
    int ingress;
    int pool_cpu;
    ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) {
        ncpu = 1;
    }
    ingress = (int)((1 + index) % (int)ncpu);
    pool_cpu = (int)((ingress + 1) % (int)ncpu);
    host_log("worker", "spawn", specs[index].name, "ok");
    specs[index].start_sent = 0;
    specs[index].start_id = 0;
    specs[index].boot = 0;
    {
        int s;
        for (s = 0; s < specs[index].nslots; s++) {
            specs[index].slots[s].op_id = 0;
            specs[index].slots[s].op = 0;
            specs[index].slots[s].ready = 0;
            specs[index].slots[s].answered = 0;
        }
    }
    if (plane_spawn(plane, index,
                    specs[index].phase1 ? specs[index].threads : pool_size,
                    ingress, pool_cpu,
                    specs[index].phase1 ? specs[index].connections : 0,
                    specs[index].phase1 ? specs[index].nslots : 0) != 0) {
        const char *err = plane_last_error();
        host_log("worker", "fail", specs[index].name, (err && err[0]) ? err : "failed");
        specs[index].next_spawn_ms = mono_ms() + specs[index].backoff_ms;
        if (specs[index].backoff_ms < 30000) {
            specs[index].backoff_ms *= 2;
            if (specs[index].backoff_ms > 30000) {
                specs[index].backoff_ms = 30000;
            }
        }
        return;
    }
    /* Image ready is not a login. Backoff resets when START returns 0. */
    specs[index].next_spawn_ms = 0;
    host_log("worker", "ready", specs[index].name, "ok");
}

static void reap_workers(void) {
    for (;;) {
        int status = 0;
        pid_t got = waitpid(-1, &status, WNOHANG);
        int i;
        if (got <= 0) {
            return;
        }
        for (i = 0; i < nspecs; i++) {
            pid_t pid = plane_worker_pid(plane, i);
            if (pid != got) {
                continue;
            }
            plane_worker_reaped(plane, i);
            specs[i].start_sent = 0;
            if (status == 0) {
                host_log("worker", "reap", specs[i].name, "ok");
            } else {
                char outcome[16];
                snprintf(outcome, sizeof outcome, "%d", status);
                host_log("worker", "reap", specs[i].name, outcome);
            }
            if (!specs[i].expect_exit && !shutting_down && !reload_req) {
                specs[i].next_spawn_ms = mono_ms() + specs[i].backoff_ms;
                if (specs[i].backoff_ms < 30000) {
                    specs[i].backoff_ms *= 2;
                    if (specs[i].backoff_ms > 30000) {
                        specs[i].backoff_ms = 30000;
                    }
                }
            }
            specs[i].expect_exit = 0;
        }
    }
}

static void stop_workers(void) {
    int i;
    for (i = 0; i < nspecs; i++) {
        specs[i].expect_exit = 1;
        specs[i].start_sent = 0;
    }
    if (plane) {
        plane_destroy(plane);
        plane = NULL;
    }
}

static int open_plane(void) {
    if (plane_create(&plane, core_path, worker_path) != 0) {
        note("plane: %s\n", plane_last_error());
        return -1;
    }
    plane_set_worker_args(plane, cnf_path, game_name, database);
    return 0;
}

static void reload_conf(void) {
    stop_workers();
    database[0] = '\0';
    pool_size = 2;
    think_hz = 2;
    if (read_host_conf("agenthost.conf") != 0) {
        host_log("host", "reload", game_name, "failed");
        nspecs = 0;
        return;
    }
    if (!database[0] && lookup_database() != 0) {
        note("agent_log: no database, inserts skipped\n");
    }
    if (open_plane() != 0) {
        host_log("host", "reload", game_name, "failed");
        return;
    }
    host_log("host", "reload", game_name, "ok");
    reload_req = 0;
}

static void drain_signals(void) {
    for (;;) {
        struct signalfd_siginfo info;
        ssize_t n = read(signal_fd, &info, sizeof info);
        if (n != (ssize_t)sizeof info) {
            return;
        }
        if (info.ssi_signo == SIGCHLD) {
            reap_workers();
        } else if (info.ssi_signo == SIGHUP) {
            reload_req = 1;
        } else if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) {
            if (shutting_down) {
                kill_fast = 1;
            }
            shutting_down = 1;
        }
    }
}

static void control_loop(void) {
    int64_t next_think = mono_ms();
    int interval = 1000 / think_hz;
    if (interval < 1) {
        interval = 1;
    }
    while (!shutting_down) {
        struct pollfd pfd;
        int wait_ms;
        int64_t now;
        int i;
        if (reload_req) {
            reload_conf();
            next_think = mono_ms();
        }
        now = mono_ms();
        wait_ms = (int)(next_think - now);
        if (wait_ms < 0) {
            wait_ms = 0;
        }
        if (wait_ms > 200) {
            wait_ms = 200;
        }
        pfd.fd = signal_fd;
        pfd.events = POLLIN;
        poll(&pfd, 1, wait_ms);
        drain_signals();
        if (shutting_down) {
            break;
        }
        if (!plane) {
            continue;
        }
        reap_workers();
        drain_replies();
        now = mono_ms();
        for (i = 0; i < nspecs; i++) {
            uint32_t state = 0;
            pid_t pid = plane_worker_pid(plane, i);
            if (pid > 0 && plane_worker_state(plane, i, &state) == 0 &&
                state == PLANE_STATE_READY) {
                if (specs[i].phase1) {
                    advance_phase1(i);
                } else if (!specs[i].start_sent) {
                    send_start(i);
                }
            }
            if (pid <= 0 && specs[i].next_spawn_ms <= now && !specs[i].expect_exit) {
                spawn_one(i);
            }
        }
        now = mono_ms();
        if (now >= next_think) {
            send_thinks();
            next_think = now + interval;
        }
    }
}

int main(int argc, char **argv) {
    struct stat st;

    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) {
        return 1;
    }
    copy_str(game_root, sizeof game_root, "/home/gamed");
    parse_args(argc, argv);
    if (!name_ok(game_name) || !cnf_path[0] || !game_root[0]) {
        usage();
        return 2;
    }
    resolve_bin(core_path, sizeof core_path, opt_core, "AGENT_LISP_CORE",
                "/agent.core", AGENT_LISP_CORE_DEFAULT, 0);
    resolve_bin(worker_path, sizeof worker_path, opt_worker, "AGENT_LISP_WORKER",
                "/agentworker", AGENT_LISP_WORKER_DEFAULT, 1);
    if (access(core_path, R_OK) != 0 || access(worker_path, X_OK) != 0) {
        note("missing core or worker binary\n");
        return 1;
    }
    if (stat(cnf_path, &st) != 0 || !S_ISREG(st.st_mode) || access(cnf_path, R_OK) != 0) {
        note("credential file is not readable\n");
        return 1;
    }
    if (cwd_ok() != 0) {
        return 1;
    }
    if (read_host_conf("agenthost.conf") != 0) {
        return 1;
    }
    if (!database[0] && lookup_database() != 0) {
        note("agent_log: no database, inserts skipped\n");
        log_told = 1;
    }
    arm_signals();
    if (open_plane() != 0) {
        return 1;
    }
    logger_start();
    host_log("host", "start", game_name, "ok");
    control_loop();
    stop_workers();
    host_log("host", "stop", game_name, "ok");
    logger_stop();
    if (signal_fd >= 0) {
        close(signal_fd);
    }
    (void)kill_fast;
    return 0;
}
