/* Logger thread. The pool copies a line and returns. This thread is
   the only INSERT into agent_log. A full ring drops the new line.
   The calling thread copies sim_tick and generation, then releases
   map_mu, before it takes log_mu. This thread does not take map_mu. */
#include "layer.h"
#include "log_line.h"

#include <mysql.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG_CAP 256
#define LOG_TEXT 240

struct log_slot {
    uint64_t sim_tick;
    uint64_t generation;
    int len;
    char text[LOG_TEXT];
};

struct drop_mark {
    uint64_t sim_tick;
    uint64_t generation;
    long long agent_id;
    int known;
};

static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_cv = PTHREAD_COND_INITIALIZER;
static struct log_slot log_q[LOG_CAP];
static uint32_t log_head;
static uint32_t log_count;
static struct drop_mark drop_q[LOG_CAP];
static uint32_t drop_head;
static uint32_t drop_count;
static int log_stop;
static int log_drop_noted;
static int log_told;
static int log_up;
static pthread_t log_thread;
static char cnf_path[4096];
static char database[64];
static long long log_agent_id;
static int log_agent_known;

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void agent_log_configure(const char *cnf, const char *db) {
    snprintf(cnf_path, sizeof cnf_path, "%s", cnf ? cnf : "");
    snprintf(database, sizeof database, "%s", db ? db : "");
}

int agent_log(int level, const char *text) {
    struct log_slot slot;
    uint64_t tick = 0;
    uint64_t generation = 0;
    (void)level;
    agent_view_clock(&tick, &generation);
    memset(&slot, 0, sizeof slot);
    slot.sim_tick = tick;
    slot.generation = generation;
    snprintf(slot.text, sizeof slot.text, "%s", text ? text : "");
    slot.len = (int)strlen(slot.text);
    worker_note("%s\n", slot.text);
    pthread_mutex_lock(&log_mu);
    if (log_count >= LOG_CAP) {
        int tell = 0;
        if (!log_drop_noted) {
            log_drop_noted = 1;
            tell = 1;
        }
        if (drop_count < LOG_CAP) {
            struct drop_mark *mark = &drop_q[(drop_head + drop_count) % LOG_CAP];
            mark->sim_tick = tick;
            mark->generation = generation;
            mark->agent_id = log_agent_id;
            mark->known = log_agent_known;
            drop_count++;
            pthread_cond_signal(&log_cv);
        }
        pthread_mutex_unlock(&log_mu);
        if (tell) {
            worker_note("agent_log dropped\n");
        }
        return 1;
    }
    log_q[(log_head + log_count) % LOG_CAP] = slot;
    log_count++;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
    return 0;
}

void agent_log_set_agent(long long agent_id, int known) {
    pthread_mutex_lock(&log_mu);
    log_agent_id = agent_id;
    log_agent_known = known ? 1 : 0;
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

/* First word, cut to 32 characters, is action. The remainder, cut to
   64 characters, is target. No remainder leaves target NULL. */
static void split_words(const char *text, char *action, size_t action_n,
                        char *target, size_t target_n, int *have_target) {
    const char *s = text ? text : "";
    size_t n = 0;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    while (s[n] && s[n] != ' ' && s[n] != '\t') {
        n++;
    }
    if (n >= action_n) {
        n = action_n - 1;
    }
    memcpy(action, s, n);
    action[n] = '\0';
    s += n;
    while (*s && *s != ' ' && *s != '\t') {
        s++;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (*s == '\0') {
        *have_target = 0;
        if (target_n > 0) {
            target[0] = '\0';
        }
        return;
    }
    *have_target = 1;
    snprintf(target, target_n, "%s", s);
}

static int insert_row(MYSQL *db, uint64_t sim_tick, uint64_t generation,
                      const char *event_kind, long long agent_id, int known,
                      const char *action, const char *target, int have_target,
                      const char *outcome) {
    static const char sql[] =
        "INSERT INTO agent_log "
        "(sim_tick, generation, event_kind, agent_id, action, target, outcome) "
        "VALUES (?, ?, ?, ?, ?, ?, ?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[7];
    unsigned long lens[4];
    my_bool agent_null;
    my_bool target_null;
    uint64_t tick;
    uint64_t gen;

    tick = sim_tick;
    gen = generation;
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    agent_null = known ? 0 : 1;
    target_null = have_target ? 0 : 1;
    bind_u64(&b[0], &tick);
    bind_u64(&b[1], &gen);
    bind_str(&b[2], event_kind, &lens[0]);
    memset(&b[3], 0, sizeof b[3]);
    b[3].buffer_type = MYSQL_TYPE_LONGLONG;
    b[3].buffer = &agent_id;
    b[3].is_null = &agent_null;
    b[3].is_unsigned = 0;
    bind_str(&b[4], action, &lens[1]);
    bind_str(&b[5], have_target ? target : "", &lens[2]);
    b[5].is_null = &target_null;
    bind_str(&b[6], outcome, &lens[3]);
    if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0 ||
        mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
        worker_note("agent_log: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static int insert_log(MYSQL *db, const struct log_slot *slot, long long agent_id, int known) {
    char action[33];
    char target[65];
    int have_target = 0;
    split_words(slot->text, action, sizeof action, target, sizeof target, &have_target);
    return insert_row(db, slot->sim_tick, slot->generation, "think",
                      agent_id, known, action, target, have_target, "ok");
}

static int insert_drop(MYSQL *db, const struct drop_mark *mark) {
    return insert_row(db, mark->sim_tick, mark->generation, "log_drop",
                      mark->agent_id, mark->known, "drop", "", 0, "dropped");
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
    mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &timeout);
    mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, database, 0, NULL, 0)) {
        if (!log_told) {
            worker_note("agent_log: %s\n", mysql_error(db));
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
    agent_block_signals();
    pthread_setname_np(pthread_self(), "agent-log");
    if (!database[0]) {
        if (!log_told) {
            worker_note("agent_log: no database, inserts skipped\n");
            log_told = 1;
        }
    }
    for (;;) {
        struct log_slot slot;
        struct drop_mark drop;
        long long agent_id = 0;
        int known = 0;
        int mode = 0;
        int stop;
        pthread_mutex_lock(&log_mu);
        while (log_count == 0 && drop_count == 0 && !log_stop) {
            pthread_cond_wait(&log_cv, &log_mu);
        }
        stop = log_stop;
        if (drop_count > 0) {
            drop = drop_q[drop_head];
            mode = 2;
        } else if (log_count > 0) {
            slot = log_q[log_head];
            agent_id = log_agent_id;
            known = log_agent_known;
            mode = 1;
        }
        pthread_mutex_unlock(&log_mu);
        if (mode == 0) {
            if (stop) {
                break;
            }
            continue;
        }
        if (database[0] && !stop) {
            int64_t deadline = mono_ms() + 60000;
            for (;;) {
                int inserted;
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
                inserted = 0;
                if (db) {
                    inserted = mode == 2 ? insert_drop(db, &drop) == 0
                                         : insert_log(db, &slot, agent_id, known) == 0;
                }
                if (inserted) {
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
                {
                    struct timespec ts;
                    ts.tv_sec = 0;
                    ts.tv_nsec = 200 * 1000 * 1000;
                    nanosleep(&ts, NULL);
                }
            }
        }
        pthread_mutex_lock(&log_mu);
        if (mode == 2 && drop_count > 0) {
            drop_head = (drop_head + 1) % LOG_CAP;
            drop_count--;
        } else if (mode == 1 && log_count > 0) {
            log_head = (log_head + 1) % LOG_CAP;
            log_count--;
        }
        stop = log_stop && log_count == 0 && drop_count == 0;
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

void agent_log_start(void) {
    if (log_up) {
        return;
    }
    if (pthread_create(&log_thread, NULL, logger_main, NULL) == 0) {
        log_up = 1;
    }
}

void agent_log_stop(void) {
    if (!log_up) {
        return;
    }
    pthread_mutex_lock(&log_mu);
    log_stop = 1;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
    pthread_join(log_thread, NULL);
    log_up = 0;
}
