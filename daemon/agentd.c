/* Game-agnostic parent of one lisp_plane_host per game name.
   No SBCL, no rings, no view socket. Audit is the only MariaDB work. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mysql.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "log_line.h"

#define GAME_MAX 64
#define AUDIT_CAP 16
#define LOG_DIR "/var/log/gamed"

struct audit_row {
    char actor[32];
    char target[64];
    char action[32];
    char outcome[32];
};

struct game_slot {
    char name[32];
    pid_t pid;
    int expect_exit;
    int drop;
    int restart;
    int backoff_ms;
    int64_t next_spawn_ms;
};

static char config_path[PATH_MAX];
static char cnf_path[PATH_MAX];
static char host_path[PATH_MAX];
static char worker_path[PATH_MAX];
static char core_path[PATH_MAX];
static char game_root[PATH_MAX];
static char pid_path[PATH_MAX];
static const char *user_name;
static int opt_config;
static int opt_cnf;
static int opt_host;
static int opt_worker;
static int opt_core;
static int opt_root;
static int opt_pid;
static int daemon_mode;
static int pid_fd = -1;
static int signal_fd = -1;
static int shutting_down;
static int kill_fast;
static int reload_req;

static struct game_slot games[GAME_MAX];
static int ngames;

static char env_path[PATH_MAX];
static char env_sbcl[PATH_MAX];
static char env_core[PATH_MAX + 32];
static char env_worker[PATH_MAX + 32];
static char *child_env[5];

static pthread_mutex_t audit_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t audit_cv = PTHREAD_COND_INITIALIZER;
static struct audit_row audit_q[AUDIT_CAP];
static uint32_t audit_head;
static uint32_t audit_count;
static int audit_stop;
static pthread_t audit_thread;
static int audit_up;
static int audit_told;
static int64_t audit_give_up_ms;

__attribute__((format(printf, 1, 2)))
static void note(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_linev(stderr, "agentd", fmt, ap);
    va_end(ap);
}

static void die(const char *msg) {
    note("%s\n", msg);
    exit(1);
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
    if (n > 31 || !isalpha((unsigned char)s[0])) {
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
    note(
        "usage: agentd [--foreground] [--daemon] [--pidfile PATH] [--user NAME]\n"
        "             [--config PATH] [--cnf PATH] [--host PATH] [--worker PATH]\n"
        "             [--core PATH] [--game-root PATH]\n");
}

static void parse_args(int argc, char **argv) {
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--foreground") == 0) {
            daemon_mode = 0;
        } else if (strcmp(argv[i], "--daemon") == 0) {
            daemon_mode = 1;
        } else if (strcmp(argv[i], "--pidfile") == 0 && i + 1 < argc) {
            copy_str(pid_path, sizeof pid_path, argv[++i]);
            opt_pid = 1;
        } else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc) {
            user_name = argv[++i];
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            copy_str(config_path, sizeof config_path, argv[++i]);
            opt_config = 1;
        } else if (strcmp(argv[i], "--cnf") == 0 && i + 1 < argc) {
            copy_str(cnf_path, sizeof cnf_path, argv[++i]);
            opt_cnf = 1;
        } else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            copy_str(host_path, sizeof host_path, argv[++i]);
            opt_host = 1;
        } else if (strcmp(argv[i], "--worker") == 0 && i + 1 < argc) {
            copy_str(worker_path, sizeof worker_path, argv[++i]);
            opt_worker = 1;
        } else if (strcmp(argv[i], "--core") == 0 && i + 1 < argc) {
            copy_str(core_path, sizeof core_path, argv[++i]);
            opt_core = 1;
        } else if (strcmp(argv[i], "--game-root") == 0 && i + 1 < argc) {
            copy_str(game_root, sizeof game_root, argv[++i]);
            opt_root = 1;
        } else {
            usage();
            exit(2);
        }
    }
}

static int read_games(const char *path, struct game_slot *out, int *nout) {
    FILE *fp;
    char line[256];
    int n = 0;
    fp = fopen(path, "r");
    if (!fp) {
        note("cannot read %s: %s\n", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof line, fp)) {
        char *hash = strchr(line, '#');
        char *p;
        char *start;
        size_t len;
        int i;
        if (hash) {
            *hash = '\0';
        }
        p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0' || *p == '\n' || *p == '\r') {
            continue;
        }
        start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            p++;
        }
        *p = '\0';
        if (strchr(start, '/') || strcmp(start, ".") == 0 || strcmp(start, "..") == 0 ||
            !name_ok(start)) {
            note("bad game name in %s\n", path);
            fclose(fp);
            return -1;
        }
        len = strlen(start);
        (void)len;
        for (i = 0; i < n; i++) {
            if (strcmp(out[i].name, start) == 0) {
                note("duplicate game %s in %s\n", start, path);
                fclose(fp);
                return -1;
            }
        }
        if (n >= GAME_MAX) {
            note("too many games in %s\n", path);
            fclose(fp);
            return -1;
        }
        memset(&out[n], 0, sizeof out[n]);
        copy_str(out[n].name, sizeof out[n].name, start);
        out[n].backoff_ms = 1000;
        n++;
    }
    fclose(fp);
    if (n == 0) {
        note("no games in %s\n", path);
        return -1;
    }
    *nout = n;
    return 0;
}

static int log_dir_ready(void) {
    struct stat st;
    if (stat(LOG_DIR, &st) != 0) {
        return 0;
    }
    return S_ISDIR(st.st_mode);
}

static int is_pipe(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return 0;
    }
    return S_ISFIFO(st.st_mode);
}

static void line_buffer_stdio(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
}

static void take_stdio(int fd) {
    if (fd < 0) {
        return;
    }
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO) {
        close(fd);
    }
    line_buffer_stdio();
}

static int open_log_file(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        note("log file %s: %s\n", path, strerror(errno));
    }
    return fd;
}

static void attach_agent_log(void) {
    int fd = open_log_file(LOG_DIR "/agent.log");
    if (fd >= 0) {
        take_stdio(fd);
    }
}

static void discard_output(void) {
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) {
        return;
    }
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO) {
        close(fd);
    }
}

static void become_daemon(void) {
    if (!daemon_mode) {
        if (!isatty(STDERR_FILENO) && !is_pipe(STDERR_FILENO) && log_dir_ready()) {
            attach_agent_log();
        } else {
            line_buffer_stdio();
        }
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        die("fork failed");
    }
    if (pid > 0) {
        log_line(stdout, "agentd", "pid %ld\n", (long)pid);
        fflush(stdout);
        _exit(0);
    }
    if (setsid() < 0) {
        die("setsid failed");
    }
    if (chdir("/") != 0) {
        die("chdir failed");
    }
    int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        if (fd > STDERR_FILENO) {
            close(fd);
        }
    }
    if (log_dir_ready()) {
        attach_agent_log();
        return;
    }
    note("no %s; stderr to /dev/null\n", LOG_DIR);
    discard_output();
}

static int drop_user(void) {
    struct passwd *pw;
    if (!user_name || geteuid() != 0) {
        return 0;
    }
    pw = getpwnam(user_name);
    if (!pw) {
        return -1;
    }
    if (setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0) {
        return -1;
    }
    return 0;
}

static void raise_nofile(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return;
    }
    if (rl.rlim_cur >= 4096) {
        return;
    }
    rl.rlim_cur = rl.rlim_max < 4096 ? rl.rlim_max : 4096;
    setrlimit(RLIMIT_NOFILE, &rl);
}

static int take_pidfile(void) {
    char buf[32];
    int n;
    if (!opt_pid) {
        return 0;
    }
    pid_fd = open(pid_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (pid_fd < 0) {
        note("pid file: %s\n", strerror(errno));
        return -1;
    }
    if (flock(pid_fd, LOCK_EX | LOCK_NB) != 0) {
        note("pid file is locked\n");
        return -1;
    }
    if (ftruncate(pid_fd, 0) != 0) {
        return -1;
    }
    n = snprintf(buf, sizeof buf, "%ld\n", (long)getpid());
    if (write(pid_fd, buf, (size_t)n) != n) {
        return -1;
    }
    return 0;
}

static void clear_pidfile(void) {
    if (pid_fd < 0) {
        return;
    }
    unlink(pid_path);
    close(pid_fd);
    pid_fd = -1;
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
        die("signalfd failed");
    }
}

static void note_audit(const char *target, const char *action, const char *outcome) {
    struct audit_row row;
    memset(&row, 0, sizeof row);
    copy_str(row.actor, sizeof row.actor, "agent");
    copy_str(row.target, sizeof row.target, target ? target : "");
    copy_str(row.action, sizeof row.action, action);
    copy_str(row.outcome, sizeof row.outcome, outcome);
    pthread_mutex_lock(&audit_mu);
    if (audit_count >= AUDIT_CAP) {
        pthread_mutex_unlock(&audit_mu);
        note("operator audit was not logged\n");
        return;
    }
    audit_q[(audit_head + audit_count) % AUDIT_CAP] = row;
    audit_count++;
    pthread_cond_signal(&audit_cv);
    pthread_mutex_unlock(&audit_mu);
}

static void bind_str(MYSQL_BIND *b, char *s, unsigned long *len) {
    memset(b, 0, sizeof *b);
    *len = (unsigned long)strlen(s);
    b->buffer_type = MYSQL_TYPE_STRING;
    b->buffer = s;
    b->buffer_length = *len;
    b->length = len;
}

static MYSQL *connect_db(void) {
    MYSQL *db;
    unsigned int timeout = 2;
    db = mysql_init(NULL);
    if (!db) {
        return NULL;
    }
    mysql_options(db, MYSQL_READ_DEFAULT_FILE, cnf_path);
    mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    if (!mysql_real_connect(db, NULL, NULL, NULL, "core", 0, NULL, 0)) {
        if (!audit_told) {
            note("operator_audit: %s\n", mysql_error(db));
            audit_told = 1;
        }
        mysql_close(db);
        return NULL;
    }
    mysql_autocommit(db, 1);
    mysql_set_character_set(db, "utf8mb4");
    return db;
}

static int insert_audit(MYSQL *db, const struct audit_row *row) {
    static const char sql[] =
        "INSERT INTO core.operator_audit (actor, target, action, outcome) VALUES (?,?,?,?)";
    MYSQL_STMT *st;
    MYSQL_BIND b[4];
    unsigned long lens[4];
    st = mysql_stmt_init(db);
    if (!st) {
        return -1;
    }
    bind_str(&b[0], (char *)row->actor, &lens[0]);
    bind_str(&b[1], (char *)row->target, &lens[1]);
    bind_str(&b[2], (char *)row->action, &lens[2]);
    bind_str(&b[3], (char *)row->outcome, &lens[3]);
    if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0 ||
        mysql_stmt_bind_param(st, b) != 0 ||
        mysql_stmt_execute(st) != 0) {
        note("operator_audit: %s\n", mysql_stmt_error(st));
        mysql_stmt_close(st);
        return -1;
    }
    mysql_stmt_close(st);
    return 0;
}

static void *audit_main(void *unused) {
    MYSQL *db = NULL;
    (void)unused;
    pthread_setname_np(pthread_self(), "agent-audit");
    for (;;) {
        struct audit_row row;
        int have = 0;
        int stop;
        pthread_mutex_lock(&audit_mu);
        while (audit_count == 0 && !audit_stop) {
            if (!db) {
                pthread_mutex_unlock(&audit_mu);
                db = connect_db();
                pthread_mutex_lock(&audit_mu);
                if (audit_count == 0 && !audit_stop) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_sec += 2;
                    pthread_cond_timedwait(&audit_cv, &audit_mu, &ts);
                }
                continue;
            }
            pthread_cond_wait(&audit_cv, &audit_mu);
        }
        stop = audit_stop;
        if (audit_count > 0) {
            row = audit_q[audit_head];
            have = 1;
        }
        pthread_mutex_unlock(&audit_mu);
        if (!have) {
            if (stop) {
                break;
            }
            continue;
        }
        if (!db) {
            db = connect_db();
        }
        if (!db || insert_audit(db, &row) != 0) {
            int64_t now;
            if (db) {
                mysql_close(db);
                db = NULL;
            }
            now = mono_ms();
            pthread_mutex_lock(&audit_mu);
            stop = audit_stop;
            pthread_mutex_unlock(&audit_mu);
            /* Shutdown has a short flush. A dead server must not pin the process. */
            if (stop && now >= audit_give_up_ms) {
                pthread_mutex_lock(&audit_mu);
                if (audit_count > 0) {
                    audit_head = (audit_head + 1) % AUDIT_CAP;
                    audit_count--;
                }
                stop = audit_stop && audit_count == 0;
                pthread_mutex_unlock(&audit_mu);
                if (stop) {
                    break;
                }
                continue;
            }
            struct timespec ts = {0, 200 * 1000 * 1000};
            nanosleep(&ts, NULL);
            continue;
        }
        pthread_mutex_lock(&audit_mu);
        if (audit_count > 0) {
            audit_head = (audit_head + 1) % AUDIT_CAP;
            audit_count--;
        }
        stop = audit_stop && audit_count == 0;
        pthread_mutex_unlock(&audit_mu);
        if (stop) {
            break;
        }
    }
    if (db) {
        mysql_close(db);
    }
    return NULL;
}

static void audit_start(void) {
    if (pthread_create(&audit_thread, NULL, audit_main, NULL) == 0) {
        audit_up = 1;
    }
}

static void audit_join(void) {
    int64_t deadline;
    if (!audit_up) {
        return;
    }
    deadline = mono_ms() + 2000;
    pthread_mutex_lock(&audit_mu);
    audit_stop = 1;
    audit_give_up_ms = deadline;
    pthread_cond_signal(&audit_cv);
    pthread_mutex_unlock(&audit_mu);
    while (mono_ms() < deadline) {
        pthread_mutex_lock(&audit_mu);
        int left = audit_count;
        pthread_mutex_unlock(&audit_mu);
        if (left == 0) {
            break;
        }
        struct timespec ts = {0, 50 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    pthread_join(audit_thread, NULL);
    audit_up = 0;
}

static void init_child_env(void) {
    const char *path = getenv("PATH");
    const char *home = getenv("SBCL_HOME");
    if (!path || !path[0]) {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    if (!home || !home[0]) {
        home = AGENT_SBCL_HOME;
    }
    snprintf(env_path, sizeof env_path, "PATH=%s", path);
    snprintf(env_sbcl, sizeof env_sbcl, "SBCL_HOME=%s", home ? home : "");
    snprintf(env_core, sizeof env_core, "AGENT_LISP_CORE=%s", core_path);
    snprintf(env_worker, sizeof env_worker, "AGENT_LISP_WORKER=%s", worker_path);
    child_env[0] = env_path;
    child_env[1] = env_sbcl;
    child_env[2] = env_core;
    child_env[3] = env_worker;
    child_env[4] = NULL;
}

static void spawn_attr(posix_spawnattr_t *attr) {
    sigset_t def;
    sigset_t mask;
    posix_spawnattr_init(attr);
    sigemptyset(&def);
    sigaddset(&def, SIGHUP);
    sigaddset(&def, SIGTERM);
    sigaddset(&def, SIGINT);
    sigaddset(&def, SIGCHLD);
    sigemptyset(&mask);
    posix_spawnattr_setsigdefault(attr, &def);
    posix_spawnattr_setsigmask(attr, &mask);
    posix_spawnattr_setflags(attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
}

static int host_log_fd(const char *name) {
    char path[160];
    struct stat st;
    if (!log_dir_ready() || isatty(STDERR_FILENO)) {
        return -1;
    }
    if (fstat(STDERR_FILENO, &st) == 0 && S_ISFIFO(st.st_mode)) {
        /* The plan attaches a host log when stderr is not a terminal. */
    }
    snprintf(path, sizeof path, LOG_DIR "/agent.%s.log", name);
    return open_log_file(path);
}

static void spawn_host(struct game_slot *g) {
    char dir[PATH_MAX];
    char *argv[16];
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    pid_t pid = 0;
    int log_fd;
    int rc;
    struct stat st;

    if (strlen(game_root) + 1 + strlen(g->name) + strlen("/agent") >= sizeof dir) {
        note("game path is too long\n");
        note_audit(g->name, "start-host", "spawn-failed");
        return;
    }
    memcpy(dir, game_root, strlen(game_root));
    dir[strlen(game_root)] = '/';
    memcpy(dir + strlen(game_root) + 1, g->name, strlen(g->name));
    memcpy(dir + strlen(game_root) + 1 + strlen(g->name), "/agent", strlen("/agent") + 1);
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        note("directory missing: %s\n", dir);
        note_audit(g->name, "start-host", "spawn-failed");
        g->next_spawn_ms = mono_ms() + g->backoff_ms;
        if (g->backoff_ms < 30000) {
            g->backoff_ms *= 2;
        }
        return;
    }
    argv[0] = host_path;
    argv[1] = "--game";
    argv[2] = g->name;
    argv[3] = "--cnf";
    argv[4] = cnf_path;
    argv[5] = "--core";
    argv[6] = core_path;
    argv[7] = "--worker";
    argv[8] = worker_path;
    argv[9] = "--game-root";
    argv[10] = game_root;
    argv[11] = NULL;
    log_fd = host_log_fd(g->name);
    posix_spawn_file_actions_init(&fa);
    rc = posix_spawn_file_actions_addchdir_np(&fa, dir);
    if (log_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, log_fd, STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&fa, log_fd, STDERR_FILENO);
        posix_spawn_file_actions_addclose(&fa, log_fd);
    }
    spawn_attr(&attr);
    if (rc == 0) {
        rc = posix_spawn(&pid, host_path, &fa, &attr, (char *const *)argv,
                         (char *const *)child_env);
    }
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (log_fd >= 0) {
        close(log_fd);
    }
    if (rc != 0) {
        note("posix_spawn %s: %s\n", host_path, strerror(rc));
        note_audit(g->name, "start-host", "spawn-failed");
        g->pid = -1;
        g->next_spawn_ms = mono_ms() + g->backoff_ms;
        if (g->backoff_ms < 30000) {
            g->backoff_ms *= 2;
            if (g->backoff_ms > 30000) {
                g->backoff_ms = 30000;
            }
        }
        return;
    }
    g->pid = pid;
    g->backoff_ms = 1000;
    g->next_spawn_ms = 0;
    note_audit(g->name, "start-host", "ok");
    note("start-host %s pid %ld\n", g->name, (long)pid);
}

static int find_name(struct game_slot *list, int n, const char *name) {
    int i;
    for (i = 0; i < n; i++) {
        if (strcmp(list[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void apply_reload(void) {
    struct game_slot fresh[GAME_MAX];
    int nfresh = 0;
    int i;
    if (read_games(config_path, fresh, &nfresh) != 0) {
        note("SIGHUP kept the previous game list\n");
        reload_req = 0;
        return;
    }
    for (i = 0; i < ngames; i++) {
        if (find_name(fresh, nfresh, games[i].name) < 0) {
            games[i].drop = 1;
            games[i].restart = 0;
            games[i].expect_exit = 1;
            if (games[i].pid > 0) {
                kill(games[i].pid, SIGTERM);
            }
        } else {
            games[i].restart = 1;
            games[i].drop = 0;
            games[i].expect_exit = 1;
            if (games[i].pid > 0) {
                kill(games[i].pid, SIGTERM);
            } else {
                games[i].restart = 0;
                games[i].expect_exit = 0;
                games[i].next_spawn_ms = mono_ms();
            }
        }
    }
    for (i = 0; i < nfresh; i++) {
        if (find_name(games, ngames, fresh[i].name) >= 0) {
            continue;
        }
        if (ngames >= GAME_MAX) {
            break;
        }
        games[ngames] = fresh[i];
        games[ngames].next_spawn_ms = mono_ms();
        ngames++;
    }
    reload_req = 0;
}

static void reap_hosts(void) {
    for (;;) {
        int status = 0;
        pid_t got = waitpid(-1, &status, WNOHANG);
        int i;
        if (got <= 0) {
            return;
        }
        for (i = 0; i < ngames; i++) {
            if (games[i].pid != got) {
                continue;
            }
            games[i].pid = -1;
            if (games[i].expect_exit || shutting_down) {
                note_audit(games[i].name, "stop-host", "ok");
                games[i].expect_exit = 0;
                if (games[i].drop) {
                    games[i] = games[ngames - 1];
                    ngames--;
                    i--;
                    continue;
                }
                if (games[i].restart) {
                    games[i].restart = 0;
                    games[i].next_spawn_ms = mono_ms();
                    games[i].backoff_ms = 1000;
                }
                continue;
            }
            note("host %s exited status %d\n", games[i].name, status);
            games[i].next_spawn_ms = mono_ms() + games[i].backoff_ms;
            if (games[i].backoff_ms < 30000) {
                games[i].backoff_ms *= 2;
                if (games[i].backoff_ms > 30000) {
                    games[i].backoff_ms = 30000;
                }
            }
        }
    }
}

static void stop_hosts(void) {
    int i;
    int64_t deadline;
    int sig = SIGTERM;
    for (i = 0; i < ngames; i++) {
        games[i].expect_exit = 1;
        games[i].restart = 0;
        if (games[i].pid > 0) {
            kill(games[i].pid, SIGTERM);
        }
    }
    deadline = mono_ms() + 10000;
    while (mono_ms() < deadline) {
        int alive = 0;
        reap_hosts();
        if (kill_fast) {
            break;
        }
        for (i = 0; i < ngames; i++) {
            if (games[i].pid > 0) {
                alive = 1;
            }
        }
        if (!alive) {
            return;
        }
        {
            struct pollfd pfd;
            pfd.fd = signal_fd;
            pfd.events = POLLIN;
            poll(&pfd, 1, 50);
            if (pfd.revents) {
                struct signalfd_siginfo info;
                while (read(signal_fd, &info, sizeof info) == (ssize_t)sizeof info) {
                    if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) {
                        kill_fast = 1;
                    }
                }
            }
        }
    }
    if (kill_fast) {
        sig = SIGKILL;
    }
    for (i = 0; i < ngames; i++) {
        if (games[i].pid > 0) {
            kill(games[i].pid, sig);
            note_audit(games[i].name, "stop-host", "kill");
        }
    }
    deadline = mono_ms() + 2000;
    while (mono_ms() < deadline) {
        int alive = 0;
        reap_hosts();
        for (i = 0; i < ngames; i++) {
            if (games[i].pid > 0) {
                alive = 1;
            }
        }
        if (!alive) {
            return;
        }
        struct timespec ts = {0, 50 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

static void drain_signals(void) {
    for (;;) {
        struct signalfd_siginfo info;
        ssize_t n = read(signal_fd, &info, sizeof info);
        if (n != (ssize_t)sizeof info) {
            return;
        }
        if (info.ssi_signo == SIGCHLD) {
            reap_hosts();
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
    note_audit("agent", "startup", "ok");
    while (!shutting_down) {
        struct pollfd pfd;
        int i;
        int64_t now;
        if (reload_req) {
            apply_reload();
        }
        pfd.fd = signal_fd;
        pfd.events = POLLIN;
        poll(&pfd, 1, 200);
        drain_signals();
        if (shutting_down) {
            break;
        }
        reap_hosts();
        now = mono_ms();
        for (i = 0; i < ngames; i++) {
            if (games[i].pid <= 0 && !games[i].expect_exit && !games[i].drop &&
                games[i].next_spawn_ms <= now) {
                spawn_host(&games[i]);
            }
        }
    }
}

int main(int argc, char **argv) {
    struct stat st;
    const char *env;

    copy_str(config_path, sizeof config_path, "/etc/gamed/agent.conf");
    copy_str(cnf_path, sizeof cnf_path, "/etc/gamed/agent.cnf");
    copy_str(game_root, sizeof game_root, "/home/gamed");
    parse_args(argc, argv);
    if (!opt_config) {
        env = getenv("AGENT_CONFIG");
        if (env && env[0]) {
            copy_str(config_path, sizeof config_path, env);
        }
    }
    if (!opt_cnf) {
        env = getenv("AGENT_CNF");
        if (env && env[0]) {
            copy_str(cnf_path, sizeof cnf_path, env);
        }
    }
    if (!opt_root) {
        env = getenv("AGENT_GAME_ROOT");
        if (env && env[0]) {
            copy_str(game_root, sizeof game_root, env);
        }
    }
    resolve_bin(host_path, sizeof host_path, opt_host, "AGENT_HOST",
                "/lisp_plane_host", AGENT_HOST_DEFAULT, 1);
    resolve_bin(worker_path, sizeof worker_path, opt_worker, "AGENT_LISP_WORKER",
                "/lisp_worker", AGENT_LISP_WORKER_DEFAULT, 1);
    resolve_bin(core_path, sizeof core_path, opt_core, "AGENT_LISP_CORE",
                "/agent.core", AGENT_LISP_CORE_DEFAULT, 0);
    if (read_games(config_path, games, &ngames) != 0) {
        return 1;
    }
    if (stat(cnf_path, &st) != 0 || !S_ISREG(st.st_mode) || access(cnf_path, R_OK) != 0) {
        note("credential file is not readable\n");
        return 1;
    }
    if (access(host_path, X_OK) != 0 || access(worker_path, X_OK) != 0 ||
        access(core_path, R_OK) != 0) {
        note("missing host, worker, or core\n");
        return 1;
    }
    umask(027);
    raise_nofile();
    become_daemon();
    if (drop_user() != 0) {
        die("drop user failed");
    }
    arm_signals();
    if (take_pidfile() != 0) {
        return 1;
    }
    init_child_env();
    audit_start();
    control_loop();
    stop_hosts();
    audit_join();
    clear_pidfile();
    if (signal_fd >= 0) {
        close(signal_fd);
    }
    return 0;
}
