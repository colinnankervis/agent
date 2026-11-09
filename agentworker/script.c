/* Stores the script path for one loaded slot. The key file name is
   not the script name. This file does not open the database. */
#include "layer.h"
#include "log_line.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char core_path[4096];
static char script_path[4096];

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
    (void)cnf;
    (void)db;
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
