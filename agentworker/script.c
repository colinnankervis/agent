/* Resolves the script after HELLO. C does not call load.
   A missing database falls back to the identity name. A row whose
   id does not match the HELLO account does not. */
#include "layer.h"
#include "log_line.h"

#include <mysql.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "login/login.h"

static char cnf_path[4096];
static char database[64];
static char core_path[4096];
static char script_path[4096];
static int script_told;

static void copy_cap(char *dst, size_t dst_n, const char *src) {
    size_t n;
    if (!dst || dst_n == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    n = strlen(src);
    if (n >= dst_n) {
        n = dst_n - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void agent_script_configure(const char *cnf, const char *db, const char *core) {
    copy_cap(cnf_path, sizeof cnf_path, cnf);
    copy_cap(database, sizeof database, db);
    copy_cap(core_path, sizeof core_path, core);
}

static int selector_ok(const char *s) {
    size_t i;
    size_t n;
    if (!s || !s[0]) {
        return 0;
    }
    n = strlen(s);
    if (n > 31) {
        return 0;
    }
    if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        char c = s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            continue;
        }
        return 0;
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
    if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) {
        return 0;
    }
    for (i = 1; i < n; i++) {
        char c = s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_') {
            continue;
        }
        return 0;
    }
    return 1;
}

static void table_unread(void) {
    if (!script_told) {
        worker_note("script: table was not read\n");
        script_told = 1;
    }
}

static int join_path(char *dst, size_t dst_n, const char *dir, const char *name) {
    size_t ld = strlen(dir);
    size_t ln = strlen(name);
    if (ld + 1 + ln + 1 > dst_n) {
        return -1;
    }
    memcpy(dst, dir, ld);
    dst[ld] = '/';
    memcpy(dst + ld + 1, name, ln + 1);
    return 0;
}

static int file_ok(const char *path) {
    return path && path[0] && access(path, R_OK) == 0;
}

static int find_script(const char *selector) {
    char name[64];
    char path[4096];
    size_t n;
    if (!selector_ok(selector)) {
        return -1;
    }
    n = strlen(selector);
    if (n + 5 + 1 > sizeof name) {
        return -1;
    }
    memcpy(name, selector, n);
    memcpy(name + n, ".lisp", 6);
    if (join_path(path, sizeof path, "scripts", name) == 0 && file_ok(path)) {
        copy_cap(script_path, sizeof script_path, path);
        return 0;
    }
    if (core_path[0]) {
        char dir[4096];
        char *slash;
        copy_cap(dir, sizeof dir, core_path);
        slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            char scripts[4096];
            char full[4096];
            *slash = '\0';
            if (join_path(scripts, sizeof scripts, dir, "scripts") == 0 &&
                join_path(full, sizeof full, scripts, name) == 0 && file_ok(full)) {
                copy_cap(script_path, sizeof script_path, full);
                return 0;
            }
        }
    }
    return -1;
}

static void bind_str(MYSQL_BIND *b, char *s, unsigned long *len) {
    memset(b, 0, sizeof *b);
    *len = (unsigned long)strlen(s);
    b->buffer_type = MYSQL_TYPE_STRING;
    b->buffer = s;
    b->buffer_length = *len;
    b->length = len;
}

static MYSQL *open_db(void) {
    MYSQL *db;
    unsigned int timeout = 2;
    if (!database[0] || !db_name_ok(database) || !cnf_path[0]) {
        table_unread();
        return NULL;
    }
    db = mysql_init(NULL);
    if (!db) {
        table_unread();
        return NULL;
    }
    mysql_options(db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, database, 0, NULL, 0)) {
        table_unread();
        mysql_close(db);
        return NULL;
    }
    mysql_autocommit(db, 1);
    mysql_set_character_set(db, "utf8mb4");
    return db;
}

static int query_one(MYSQL *db, const char *sql, const char *name, long long *id_out,
                     char *text_out, size_t text_n, int want_text) {
    MYSQL_STMT *st;
    MYSQL_BIND param;
    MYSQL_BIND out[2];
    unsigned long param_len = 0;
    unsigned long text_len = 0;
    long long id = 0;
    my_bool id_null = 0;
    my_bool text_null = 0;
    my_bool id_err = 0;
    my_bool text_err = 0;
    char text[64];
    int rc = -1;
    int fetched;

    st = mysql_stmt_init(db);
    if (!st || mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0) {
        if (st) {
            mysql_stmt_close(st);
        }
        return -1;
    }
    memset(&param, 0, sizeof param);
    bind_str(&param, (char *)name, &param_len);
    if (mysql_stmt_bind_param(st, &param) != 0 || mysql_stmt_execute(st) != 0) {
        mysql_stmt_close(st);
        return -1;
    }
    memset(out, 0, sizeof out);
    memset(text, 0, sizeof text);
    out[0].buffer_type = MYSQL_TYPE_LONGLONG;
    out[0].buffer = &id;
    out[0].is_null = &id_null;
    out[0].error = &id_err;
    out[0].is_unsigned = 1;
    if (want_text) {
        out[1].buffer_type = MYSQL_TYPE_STRING;
        out[1].buffer = text;
        out[1].buffer_length = sizeof text - 1;
        out[1].length = &text_len;
        out[1].is_null = &text_null;
        out[1].error = &text_err;
    }
    if (mysql_stmt_bind_result(st, out) != 0 || mysql_stmt_store_result(st) != 0) {
        mysql_stmt_close(st);
        return -1;
    }
    fetched = mysql_stmt_fetch(st);
    if (fetched == 0 && !id_null && !id_err) {
        *id_out = id;
        if (want_text && text_out && text_n > 0 && !text_null && !text_err) {
            copy_cap(text_out, text_n, text);
        }
        rc = 0;
    } else if (fetched == MYSQL_NO_DATA) {
        rc = 1;
    }
    mysql_stmt_close(st);
    return rc;
}

static int load_selector(const char *selector, long long agent_id, int known) {
    if (find_script(selector) != 0) {
        worker_note("script: %s.lisp was not found\n", selector);
        agent_log_set_agent(0, 0);
        return 1;
    }
    agent_log_set_agent(agent_id, known);
    return 0;
}

static int resolve_agent(MYSQL *db, const char *identity, uint64_t account) {
    long long id = 0;
    char config_name[64];
    int rc;
    static const char sql[] = "SELECT id, config_name FROM agent WHERE agent_name = ?";
    memset(config_name, 0, sizeof config_name);
    rc = query_one(db, sql, identity, &id, config_name, sizeof config_name, 1);
    if (rc < 0) {
        table_unread();
        return load_selector(identity, 0, 0);
    }
    if (rc == 1) {
        return load_selector(identity, 0, 0);
    }
    if ((uint64_t)id != account - PROTO_AGENT_ACTOR_BASE) {
        worker_note("script: row id does not match HELLO\n");
        agent_log_set_agent(0, 0);
        return 1;
    }
    return load_selector(config_name, id, 1);
}

static int resolve_family(MYSQL *db, const char *identity, uint64_t account) {
    long long family_id = 0;
    int rc;
    static const char family_sql[] = "SELECT id FROM family WHERE family_name = ?";
    static const char actor_sql[] =
        "SELECT id, caste FROM family_actor WHERE family_id = ? ORDER BY id";
    MYSQL_STMT *st;
    MYSQL_BIND param;
    MYSQL_BIND out[2];
    unsigned long param_len = 0;
    long long fam_param;
    my_bool fam_null = 0;
    char caste[64];
    long long actor_id = 0;
    unsigned long caste_len = 0;
    my_bool id_null = 0;
    my_bool caste_null = 0;
    my_bool id_err = 0;
    my_bool caste_err = 0;
    int rows = 0;
    char first[64];
    long long first_id = 0;

    rc = query_one(db, family_sql, identity, &family_id, NULL, 0, 0);
    if (rc < 0) {
        table_unread();
        return load_selector(identity, 0, 0);
    }
    if (rc == 1) {
        return load_selector(identity, 0, 0);
    }
    if ((uint64_t)family_id != account - PROTO_FAMILY_ACTOR_BASE) {
        worker_note("script: row id does not match HELLO\n");
        agent_log_set_agent(0, 0);
        return 1;
    }
    st = mysql_stmt_init(db);
    if (!st || mysql_stmt_prepare(st, actor_sql, (unsigned long)strlen(actor_sql)) != 0) {
        if (st) {
            mysql_stmt_close(st);
        }
        table_unread();
        return load_selector(identity, 0, 0);
    }
    fam_param = family_id;
    memset(&param, 0, sizeof param);
    param.buffer_type = MYSQL_TYPE_LONGLONG;
    param.buffer = &fam_param;
    param.is_unsigned = 1;
    (void)param_len;
    (void)fam_null;
    if (mysql_stmt_bind_param(st, &param) != 0 || mysql_stmt_execute(st) != 0) {
        mysql_stmt_close(st);
        table_unread();
        return load_selector(identity, 0, 0);
    }
    memset(out, 0, sizeof out);
    memset(caste, 0, sizeof caste);
    memset(first, 0, sizeof first);
    out[0].buffer_type = MYSQL_TYPE_LONGLONG;
    out[0].buffer = &actor_id;
    out[0].is_null = &id_null;
    out[0].error = &id_err;
    out[0].is_unsigned = 1;
    out[1].buffer_type = MYSQL_TYPE_STRING;
    out[1].buffer = caste;
    out[1].buffer_length = sizeof caste - 1;
    out[1].length = &caste_len;
    out[1].is_null = &caste_null;
    out[1].error = &caste_err;
    if (mysql_stmt_bind_result(st, out) != 0 || mysql_stmt_store_result(st) != 0) {
        mysql_stmt_close(st);
        table_unread();
        return load_selector(identity, 0, 0);
    }
    while (mysql_stmt_fetch(st) == 0) {
        if (id_null || id_err || caste_null || caste_err) {
            continue;
        }
        if (rows == 0) {
            copy_cap(first, sizeof first, caste);
            first_id = actor_id;
        }
        rows++;
        if (rows > 16) {
            break;
        }
        memset(caste, 0, sizeof caste);
    }
    mysql_stmt_close(st);
    if (rows == 0) {
        return 1;
    }
    if (rows > 1) {
        worker_note("demux deferred\n");
    }
    return load_selector(first, first_id, 1);
}

int agent_script_resolve(const char *identity, uint64_t account, int login_type) {
    MYSQL *db;
    int rc;
    script_path[0] = '\0';
    if (!identity || !selector_ok(identity)) {
        agent_log_set_agent(0, 0);
        return 1;
    }
    db = open_db();
    if (!db) {
        return load_selector(identity, 0, 0);
    }
    if (login_type == PROTO_LOGIN_AGENT_FAMILY) {
        rc = resolve_family(db, identity, account);
    } else {
        rc = resolve_agent(db, identity, account);
    }
    mysql_close(db);
    return rc;
}

static int load_slot;
static int load_caste;
static char load_identity[32];
static int clear_pending;
static int clear_slot_id;

void agent_load_set(int slot, int caste, const char *identity) {
    load_slot = slot;
    load_caste = caste;
    snprintf(load_identity, sizeof load_identity, "%s", identity ? identity : "");
}

int agent_load_slot(void) {
    return load_slot;
}

int agent_load_caste(void) {
    return load_caste;
}

int agent_load_identity(char *dst, int dst_len) {
    size_t n;
    if (!dst || dst_len < 2) {
        return 1;
    }
    n = strlen(load_identity);
    if ((int)n >= dst_len) {
        return 1;
    }
    memcpy(dst, load_identity, n + 1);
    return load_identity[0] ? 0 : 1;
}

void agent_request_clear(int slot) {
    clear_pending = 1;
    clear_slot_id = slot;
}

int agent_take_clear(int *slot) {
    if (!clear_pending) {
        return 1;
    }
    clear_pending = 0;
    if (slot) {
        *slot = clear_slot_id;
    }
    return 0;
}

int agent_script_prepare(const char *selector) {
    script_path[0] = '\0';
    if (find_script(selector) != 0) {
        worker_note("script: %s.lisp was not found\n", selector ? selector : "");
        return 1;
    }
    return 0;
}

int agent_script_path(char *dst, int dst_len) {
    size_t n;
    if (!dst || dst_len < 2 || !script_path[0]) {
        return 1;
    }
    n = strlen(script_path);
    if ((int)n >= dst_len) {
        return 1;
    }
    memcpy(dst, script_path, n + 1);
    return 0;
}
