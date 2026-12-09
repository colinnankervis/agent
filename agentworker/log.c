/* Logger thread. The pool copies a line and returns. This thread is
   the only INSERT into agent_log. A full ring drops the new line.
   The calling thread copies sim_tick, generation, world_version,
   agent_version, and the target designation, then releases map_mu,
   before it takes log_mu. It copies the narrating fields into the
   slot on that same thread, also before log_mu. This thread does
   not take map_mu and does not read the view or the sketch. */
#include "agent.h"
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
    uint32_t target_kind;
    int have_target_kind;
    int len;
    char text[LOG_TEXT];
    char sketch_id[65];
    int have_sketch_id;
    char cursor[33];
    int have_cursor;
    uint32_t revision;
    int have_revision;
    char resume_token[256];
    int have_resume_token;
    char reject_reason[33];
    int have_reject_reason;
    char affordance_id[33];
    int have_affordance_id;
    uint64_t request_seq;
    int have_request_seq;
    uint64_t world_version;
    uint64_t agent_version;
    int have_versions;
    long long agent_id;
    int known;
    uint64_t caste_id;
    int have_caste;
    uint64_t actor_id;
    int have_actor;
    uint64_t entity_id;
    int have_entity;
    int error;
};

struct drop_mark {
    uint64_t sim_tick;
    uint64_t generation;
    uint64_t world_version;
    uint64_t agent_version;
    int have_versions;
    long long agent_id;
    int known;
    uint64_t caste_id;
    int have_caste;
    uint64_t actor_id;
    int have_actor;
    uint64_t entity_id;
    int have_entity;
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

static int target_object(const char *text, uint64_t *object_id);

/* Null or empty stores SQL NULL. A longer value is cut to the buffer. */
static void copy_opt(char *dst, size_t dst_n, int *have, const char *src) {
    if (dst_n == 0) {
        *have = 0;
        return;
    }
    if (!src || src[0] == '\0') {
        dst[0] = '\0';
        *have = 0;
        return;
    }
    snprintf(dst, dst_n, "%s", src);
    *have = dst[0] != '\0';
}

void agent_log_configure(const char *cnf, const char *db) {
    snprintf(cnf_path, sizeof cnf_path, "%s", cnf ? cnf : "");
    snprintf(database, sizeof database, "%s", db ? db : "");
}

static int queue_slot(struct log_slot *slot) {
    pthread_mutex_lock(&log_mu);
    if (log_count >= LOG_CAP) {
        int tell = 0;
        if (!log_drop_noted) {
            log_drop_noted = 1;
            tell = 1;
        }
        if (drop_count < LOG_CAP) {
            struct drop_mark *mark = &drop_q[(drop_head + drop_count) % LOG_CAP];
            memset(mark, 0, sizeof *mark);
            mark->sim_tick = slot->sim_tick;
            mark->generation = slot->generation;
            mark->world_version = slot->world_version;
            mark->agent_version = slot->agent_version;
            mark->have_versions = slot->have_versions;
            mark->agent_id = slot->agent_id;
            mark->known = slot->known;
            mark->caste_id = slot->caste_id;
            mark->have_caste = slot->have_caste;
            mark->actor_id = slot->actor_id;
            mark->have_actor = slot->have_actor;
            mark->entity_id = slot->entity_id;
            mark->have_entity = slot->have_entity;
            drop_count++;
            pthread_cond_signal(&log_cv);
        }
        pthread_mutex_unlock(&log_mu);
        if (tell) {
            worker_note("agent_log dropped\n");
        }
        return 1;
    }
    log_q[(log_head + log_count) % LOG_CAP] = *slot;
    log_count++;
    pthread_cond_signal(&log_cv);
    pthread_mutex_unlock(&log_mu);
    return 0;
}

/* seek_target reads a designation when the text names an object id.
   The caller passes the mind and the body separately. The logger does
   not parse them out of the text. */
static void fill_stamp(struct log_slot *slot, const char *text, int seek_target) {
    uint64_t object_id = 0;
    int seek = 0;
    uint64_t tick = 0;
    uint64_t generation = 0;
    uint64_t world = 0;
    uint64_t agent = 0;
    uint32_t kind = 0;
    int have_kind = 0;
    int have_versions = 0;
    long long stamped_id = 0;
    int stamped_known = 0;
    int caste = 0;

    if (seek_target) {
        seek = target_object(text, &object_id);
    }
    agent_view_log_stamp(&tick, &generation, object_id, seek, &kind, &have_kind,
                         &world, &agent, &have_versions);
    pthread_mutex_lock(&log_mu);
    if (agent_current_slot() == 0 && log_agent_known) {
        stamped_id = log_agent_id;
        stamped_known = 1;
    }
    pthread_mutex_unlock(&log_mu);
    if (!stamped_known) {
        /* HELLO account_id is PROTO_AGENT_ACTOR_BASE + agent.id. */
        uint64_t account = agent_session_account();
        if (account >= PROTO_AGENT_ACTOR_BASE && account < PROTO_PLAYER_OBJECT_BASE) {
            stamped_id = (long long)(account - PROTO_AGENT_ACTOR_BASE);
            stamped_known = stamped_id > 0;
        }
    }
    caste = agent_layer_caste();
    memset(slot, 0, sizeof *slot);
    slot->agent_id = stamped_id;
    slot->known = stamped_known;
    slot->caste_id = caste > 0 ? (uint64_t)caste : 0;
    slot->have_caste = caste > 0;
    slot->sim_tick = tick;
    slot->generation = generation;
    slot->world_version = world;
    slot->agent_version = agent;
    slot->have_versions = have_versions;
    slot->target_kind = kind;
    slot->have_target_kind = have_kind;
    snprintf(slot->text, sizeof slot->text, "%s", text ? text : "");
    slot->len = (int)strlen(slot->text);
}

int agent_log(int level, const char *text) {
    return agent_log_narrate(level, text, NULL, NULL, 0, 0, NULL, NULL, NULL, 0, 0, 0, 0, 0, 0);
}

int agent_log_narrate(int level, const char *text,
                      const char *sketch_id,
                      const char *cursor,
                      unsigned revision, int have_revision,
                      const char *resume_token,
                      const char *reject_reason,
                      const char *affordance_id,
                      unsigned long long request_seq, int have_request_seq,
                      unsigned long long actor_id, int have_actor,
                      unsigned long long entity_id, int have_entity) {
    struct log_slot slot;
    (void)level;
    fill_stamp(&slot, text, 1);
    copy_opt(slot.sketch_id, sizeof slot.sketch_id, &slot.have_sketch_id, sketch_id);
    copy_opt(slot.cursor, sizeof slot.cursor, &slot.have_cursor, cursor);
    if (have_revision) {
        slot.have_revision = 1;
        slot.revision = revision;
    }
    copy_opt(slot.resume_token, sizeof slot.resume_token, &slot.have_resume_token, resume_token);
    copy_opt(slot.reject_reason, sizeof slot.reject_reason, &slot.have_reject_reason, reject_reason);
    copy_opt(slot.affordance_id, sizeof slot.affordance_id, &slot.have_affordance_id, affordance_id);
    if (have_request_seq) {
        slot.have_request_seq = 1;
        slot.request_seq = request_seq;
    }
    if (have_actor && actor_id != 0) {
        slot.have_actor = 1;
        slot.actor_id = actor_id;
    }
    if (have_entity && entity_id != 0) {
        slot.have_entity = 1;
        slot.entity_id = entity_id;
    }
    return queue_slot(&slot);
}

int agent_log_error_ids(const char *text,
                        unsigned long long actor_id, int have_actor,
                        unsigned long long entity_id, int have_entity) {
    struct log_slot slot;
    fill_stamp(&slot, text, 0);
    slot.error = 1;
    if (have_actor && actor_id != 0) {
        slot.have_actor = 1;
        slot.actor_id = actor_id;
    }
    if (have_entity && entity_id != 0) {
        slot.have_entity = 1;
        slot.entity_id = entity_id;
    }
    return queue_slot(&slot);
}

int agent_log_error(const char *text) {
    return agent_log_error_ids(text, 0, 0, 0, 0);
}

void agent_worker_note(const char *line) {
    worker_note("%s\n", line != NULL ? line : "");
}

void agent_log_life(uint64_t actor_id, uint64_t entity_id) {
    struct log_slot slot;
    if (actor_id == 0 || entity_id == 0) {
        return;
    }
    fill_stamp(&slot, "life-ended", 0);
    slot.have_actor = 1;
    slot.actor_id = actor_id;
    slot.have_entity = 1;
    slot.entity_id = entity_id;
    (void)queue_slot(&slot);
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

static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

/* Points *start at the word and returns the byte after it. */
static const char *take_word(const char *s, const char **start, size_t *n) {
    s = skip_ws(s);
    *start = s;
    *n = 0;
    while (s[*n] != '\0' && s[*n] != ' ' && s[*n] != '\t') {
        (*n)++;
    }
    return s + *n;
}

static void copy_cut(char *dst, size_t dst_n, const char *src, size_t n) {
    if (dst_n == 0) {
        return;
    }
    if (n >= dst_n) {
        n = dst_n - 1;
    }
    if (n != 0) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

/* Unsigned and at most 65535, so it fits SMALLINT UNSIGNED. */
static int fits_command(const char *s, size_t n, unsigned *out) {
    unsigned v = 0;
    size_t i;
    if (n == 0 || n > 5) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        unsigned d;
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
        d = (unsigned)(s[i] - '0');
        if (v > (65535u - d) / 10u) {
            return 0;
        }
        v = v * 10u + d;
    }
    *out = v;
    return 1;
}

/* Decimal object id. A non-digit or a value past uint64 leaves it unmatched. */
static int fits_u64(const char *s, uint64_t *out) {
    uint64_t v = 0;
    if (!s || *s == '\0') {
        return 0;
    }
    for (; *s != '\0'; s++) {
        unsigned d;
        if (*s < '0' || *s > '9') {
            return 0;
        }
        d = (unsigned)(*s - '0');
        if (v > (UINT64_MAX - d) / 10ull) {
            return 0;
        }
        v = v * 10ull + d;
    }
    *out = v;
    return 1;
}

static void split_line(const char *text, char *action, size_t action_n,
                       unsigned *command, int *have_command,
                       char *target, size_t target_n, int *have_target,
                       char *comment, size_t comment_n, int *have_comment);

/* 1 when the line names a decimal object id in the target word. */
static int target_object(const char *text, uint64_t *object_id) {
    char action[33];
    char target[33];
    char comment[256];
    unsigned command = 0;
    int have_command = 0;
    int have_target = 0;
    int have_comment = 0;

    split_line(text, action, sizeof action, &command, &have_command,
               target, sizeof target, &have_target,
               comment, sizeof comment, &have_comment);
    if (!have_target) {
        return 0;
    }
    return fits_u64(target, object_id);
}

/* First word is action. A second word that fits in command is the
 * code, and the next word is target. Otherwise both stay empty and
 * the rest of the line is the comment.
 */
static void split_line(const char *text, char *action, size_t action_n,
                       unsigned *command, int *have_command,
                       char *target, size_t target_n, int *have_target,
                       char *comment, size_t comment_n, int *have_comment) {
    const char *s = text ? text : "";
    const char *word;
    size_t n = 0;
    unsigned code = 0;

    *have_command = 0;
    *have_target = 0;
    *have_comment = 0;
    *command = 0;
    action[0] = '\0';
    if (target_n > 0) {
        target[0] = '\0';
    }
    if (comment_n > 0) {
        comment[0] = '\0';
    }
    s = take_word(s, &word, &n);
    copy_cut(action, action_n, word, n);
    if (*skip_ws(s) == '\0') {
        return;
    }
    {
        const char *after = take_word(s, &word, &n);
        if (fits_command(word, n, &code)) {
            *have_command = 1;
            *command = code;
            s = after;
            if (*skip_ws(s) == '\0') {
                return;
            }
            s = take_word(s, &word, &n);
            *have_target = 1;
            copy_cut(target, target_n, word, n);
            s = skip_ws(s);
            if (*s == '\0') {
                return;
            }
            *have_comment = 1;
            snprintf(comment, comment_n, "%s", s);
            return;
        }
    }
    s = skip_ws(s);
    if (*s == '\0') {
        return;
    }
    *have_comment = 1;
    snprintf(comment, comment_n, "%s", s);
}

static void bind_u32(MYSQL_BIND *b, uint32_t *value, my_bool *is_null) {
    memset(b, 0, sizeof *b);
    b->buffer_type = MYSQL_TYPE_LONG;
    b->buffer = value;
    b->is_unsigned = 1;
    b->is_null = is_null;
}

static int insert_row(MYSQL *db, uint64_t sim_tick, uint64_t generation,
                      const char *event_kind, long long agent_id, int known,
                      uint64_t caste_id, int have_caste,
                      uint64_t actor_id, int have_actor,
                      uint64_t entity_id, int have_entity,
                      const char *action, int have_command, unsigned command,
                      const char *target, int have_target,
                      int have_kind, uint32_t target_kind,
                      const char *comment, int have_comment,
                      const char *outcome, const struct log_slot *trace) {
    static const char sql[] =
        "INSERT INTO agent_log "
        "(sim_tick, generation, event_kind, agent_id, action, command, target, target_kind, comment, outcome, "
        "sketch_id, `cursor`, revision, resume_token, reject_reason, affordance_id, request_seq, "
        "world_version, agent_version, caste_id, actor_id, entity_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[22];
    unsigned long lens[10];
    my_bool agent_null;
    my_bool command_null;
    my_bool target_null;
    my_bool kind_null;
    my_bool comment_null;
    my_bool sketch_null;
    my_bool cursor_null;
    my_bool revision_null;
    my_bool token_null;
    my_bool reason_null;
    my_bool affordance_null;
    my_bool seq_null;
    my_bool world_null;
    my_bool agent_ver_null;
    my_bool caste_null;
    my_bool actor_null;
    my_bool entity_null;
    uint64_t tick;
    uint64_t gen;
    unsigned short code;
    uint32_t kind;
    uint32_t revision;
    uint64_t request_seq;
    uint64_t world_version;
    uint64_t agent_version;
    int have_sketch;
    int have_cursor_col;
    int have_revision;
    int have_token;
    int have_reason;
    int have_affordance;
    int have_seq;
    int have_versions;

    tick = sim_tick;
    gen = generation;
    code = (unsigned short)command;
    kind = target_kind;
    have_sketch = trace && trace->have_sketch_id;
    have_cursor_col = trace && trace->have_cursor;
    have_revision = trace && trace->have_revision;
    have_token = trace && trace->have_resume_token;
    have_reason = trace && trace->have_reject_reason;
    have_affordance = trace && trace->have_affordance_id;
    have_seq = trace && trace->have_request_seq;
    have_versions = trace && trace->have_versions;
    revision = have_revision ? trace->revision : 0;
    request_seq = have_seq ? trace->request_seq : 0;
    world_version = have_versions ? trace->world_version : 0;
    agent_version = have_versions ? trace->agent_version : 0;
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    agent_null = known ? 0 : 1;
    command_null = have_command ? 0 : 1;
    target_null = have_target ? 0 : 1;
    kind_null = have_kind ? 0 : 1;
    comment_null = have_comment ? 0 : 1;
    sketch_null = have_sketch ? 0 : 1;
    cursor_null = have_cursor_col ? 0 : 1;
    revision_null = have_revision ? 0 : 1;
    token_null = have_token ? 0 : 1;
    reason_null = have_reason ? 0 : 1;
    affordance_null = have_affordance ? 0 : 1;
    seq_null = have_seq ? 0 : 1;
    world_null = have_versions ? 0 : 1;
    agent_ver_null = have_versions ? 0 : 1;
    caste_null = have_caste ? 0 : 1;
    actor_null = have_actor ? 0 : 1;
    entity_null = have_entity ? 0 : 1;
    bind_u64(&b[0], &tick);
    bind_u64(&b[1], &gen);
    bind_str(&b[2], event_kind, &lens[0]);
    memset(&b[3], 0, sizeof b[3]);
    b[3].buffer_type = MYSQL_TYPE_LONGLONG;
    b[3].buffer = &agent_id;
    b[3].is_null = &agent_null;
    b[3].is_unsigned = 0;
    bind_str(&b[4], action, &lens[1]);
    memset(&b[5], 0, sizeof b[5]);
    b[5].buffer_type = MYSQL_TYPE_SHORT;
    b[5].buffer = &code;
    b[5].is_unsigned = 1;
    b[5].is_null = &command_null;
    bind_str(&b[6], have_target ? target : "", &lens[2]);
    b[6].is_null = &target_null;
    bind_u32(&b[7], &kind, &kind_null);
    bind_str(&b[8], have_comment ? comment : "", &lens[3]);
    b[8].is_null = &comment_null;
    bind_str(&b[9], outcome, &lens[4]);
    bind_str(&b[10], have_sketch ? trace->sketch_id : "", &lens[5]);
    b[10].is_null = &sketch_null;
    bind_str(&b[11], have_cursor_col ? trace->cursor : "", &lens[6]);
    b[11].is_null = &cursor_null;
    bind_u32(&b[12], &revision, &revision_null);
    bind_str(&b[13], have_token ? trace->resume_token : "", &lens[7]);
    b[13].is_null = &token_null;
    bind_str(&b[14], have_reason ? trace->reject_reason : "", &lens[8]);
    b[14].is_null = &reason_null;
    bind_str(&b[15], have_affordance ? trace->affordance_id : "", &lens[9]);
    b[15].is_null = &affordance_null;
    memset(&b[16], 0, sizeof b[16]);
    b[16].buffer_type = MYSQL_TYPE_LONGLONG;
    b[16].buffer = &request_seq;
    b[16].is_unsigned = 1;
    b[16].is_null = &seq_null;
    bind_u64(&b[17], &world_version);
    b[17].is_null = &world_null;
    bind_u64(&b[18], &agent_version);
    b[18].is_null = &agent_ver_null;
    bind_u64(&b[19], &caste_id);
    b[19].is_null = &caste_null;
    bind_u64(&b[20], &actor_id);
    b[20].is_null = &actor_null;
    bind_u64(&b[21], &entity_id);
    b[21].is_null = &entity_null;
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
    char target[33];
    char comment[256];
    unsigned command = 0;
    int have_command = 0;
    int have_target = 0;
    int have_comment = 0;
    split_line(slot->text, action, sizeof action, &command, &have_command,
               target, sizeof target, &have_target,
               comment, sizeof comment, &have_comment);
    return insert_row(db, slot->sim_tick, slot->generation, "think",
                      agent_id, known, slot->caste_id, slot->have_caste,
                      slot->actor_id, slot->have_actor, slot->entity_id, slot->have_entity,
                      action, have_command, command,
                      target, have_target, slot->have_target_kind, slot->target_kind,
                      comment, have_comment, "ok", slot);
}

static int insert_error(MYSQL *db, const char *event_kind,
                        uint64_t sim_tick, uint64_t generation,
                        uint64_t world_version, uint64_t agent_version, int have_versions,
                        long long agent_id, int known,
                        uint64_t caste_id, int have_caste,
                        uint64_t actor_id, int have_actor,
                        uint64_t entity_id, int have_entity,
                        const char *action, const char *target, int have_target,
                        const char *outcome, int have_outcome,
                        const char *comment, int have_comment) {
    static const char sql[] =
        "INSERT INTO agent_error_log "
        "(sim_tick, generation, world_version, agent_version, event_kind, agent_id, caste_id, "
        "actor_id, entity_id, action, target, outcome, comment) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[13];
    unsigned long lens[5];
    my_bool world_null;
    my_bool agent_ver_null;
    my_bool agent_null;
    my_bool caste_null;
    my_bool actor_null;
    my_bool entity_null;
    my_bool target_null;
    my_bool outcome_null;
    my_bool comment_null;
    uint64_t tick;
    uint64_t gen;
    uint64_t world;
    uint64_t agent_ver;
    uint64_t caste;
    uint64_t actor;
    uint64_t entity;

    tick = sim_tick;
    gen = generation;
    world = world_version;
    agent_ver = agent_version;
    caste = caste_id;
    actor = actor_id;
    entity = entity_id;
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    world_null = have_versions ? 0 : 1;
    agent_ver_null = have_versions ? 0 : 1;
    agent_null = known ? 0 : 1;
    caste_null = have_caste ? 0 : 1;
    actor_null = have_actor ? 0 : 1;
    entity_null = have_entity ? 0 : 1;
    target_null = have_target ? 0 : 1;
    outcome_null = have_outcome ? 0 : 1;
    comment_null = have_comment ? 0 : 1;
    bind_u64(&b[0], &tick);
    bind_u64(&b[1], &gen);
    bind_u64(&b[2], &world);
    b[2].is_null = &world_null;
    bind_u64(&b[3], &agent_ver);
    b[3].is_null = &agent_ver_null;
    bind_str(&b[4], event_kind, &lens[0]);
    memset(&b[5], 0, sizeof b[5]);
    b[5].buffer_type = MYSQL_TYPE_LONGLONG;
    b[5].buffer = &agent_id;
    b[5].is_null = &agent_null;
    b[5].is_unsigned = 0;
    bind_u64(&b[6], &caste);
    b[6].is_null = &caste_null;
    bind_u64(&b[7], &actor);
    b[7].is_null = &actor_null;
    bind_u64(&b[8], &entity);
    b[8].is_null = &entity_null;
    bind_str(&b[9], action, &lens[1]);
    bind_str(&b[10], have_target ? target : "", &lens[2]);
    b[10].is_null = &target_null;
    bind_str(&b[11], have_outcome ? outcome : "", &lens[3]);
    b[11].is_null = &outcome_null;
    bind_str(&b[12], have_comment ? comment : "", &lens[4]);
    b[12].is_null = &comment_null;
    if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0 ||
        mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
        worker_note("agent_error_log: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static int insert_error_slot(MYSQL *db, const struct log_slot *slot) {
    char action[33];
    char target[33];
    char comment[256];
    unsigned command = 0;
    int have_command = 0;
    int have_target = 0;
    int have_comment = 0;

    split_line(slot->text, action, sizeof action, &command, &have_command,
               target, sizeof target, &have_target,
               comment, sizeof comment, &have_comment);
    (void)command;
    (void)have_command;
    return insert_error(db, "think", slot->sim_tick, slot->generation,
                        slot->world_version, slot->agent_version, slot->have_versions,
                        slot->agent_id, slot->known, slot->caste_id, slot->have_caste,
                        slot->actor_id, slot->have_actor, slot->entity_id, slot->have_entity,
                        action, target, have_target, "", 0, comment, have_comment);
}

static int insert_drop(MYSQL *db, const struct drop_mark *mark) {
    return insert_error(db, "log_drop", mark->sim_tick, mark->generation,
                        mark->world_version, mark->agent_version, mark->have_versions,
                        mark->agent_id, mark->known, mark->caste_id, mark->have_caste,
                        mark->actor_id, mark->have_actor, mark->entity_id, mark->have_entity,
                        "drop", "", 0, "dropped", 1, "", 0);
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
            agent_id = slot.agent_id;
            known = slot.known;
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
                    if (mode == 2) {
                        inserted = insert_drop(db, &drop) == 0;
                    } else if (slot.error) {
                        inserted = insert_error_slot(db, &slot) == 0;
                    } else {
                        inserted = insert_log(db, &slot, agent_id, known) == 0;
                    }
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
