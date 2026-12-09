#include "agent.h"
#include "agent_lisp.h"
#include "lisp_plane.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Filled in by the core's :callable-exports startup. The names match
   the alien names of the pool DEFINE-ALIEN-CALLABLE forms in image.lisp.
   They have to be global data symbols so SBCL can dlsym them and store
   the function pointers. Ingress on lisp-main is the only caller. */
__attribute__((visibility("default"), used))
int (*agent_lisp_pool_start_impl)(int, int) = 0;

/* Lisp resolves these with dlsym. A direct reference keeps the aliens
   in the link and puts the symbols in the dynamic table. */
extern void agent_view_clock(uint64_t *sim_tick, uint64_t *generation);

__attribute__((used))
static void *agent_c_entries[] = {
    (void *)agent_map_copy,
    (void *)agent_view_objects,
    (void *)agent_self,
    (void *)agent_view_cargo,
    (void *)agent_command_move_to,
    (void *)agent_command_move_to_token,
    (void *)agent_command_harvest,
    (void *)agent_command_harvest_token,
    (void *)agent_command_deposit,
    (void *)agent_command_deposit_token,
    (void *)agent_echo_take,
    (void *)agent_view_versions,
    (void *)agent_view_clock,
    (void *)agent_command_capability_actor,
    (void *)agent_log,
    (void *)agent_log_narrate,
    (void *)agent_log_error,
    (void *)agent_worker_note,
    (void *)agent_script_path,
    (void *)agent_map_copy_slot,
    (void *)agent_view_objects_slot,
    (void *)agent_view_cargo_slot,
    (void *)agent_roster_count_slot,
    (void *)agent_roster_at_slot,
    (void *)agent_self_actor_slot,
    (void *)agent_command_move_to_token_slot,
    (void *)agent_command_harvest_token_slot,
    (void *)agent_command_deposit_token_slot,
    (void *)agent_command_capability_actor_slot,
    (void *)agent_echo_take_slot,
    (void *)agent_view_versions_slot,
    (void *)agent_view_clock_slot,
    (void *)agent_map_copy_actor_slot,
    (void *)agent_view_objects_actor_slot,
    (void *)agent_view_cargo_actor_slot,
    (void *)agent_view_versions_actor_slot,
    (void *)agent_view_clock_actor_slot,
    (void *)agent_command_flush,
    (void *)agent_command_flush_slot,
    (void *)agent_load_slot,
    (void *)agent_load_caste,
    (void *)agent_load_identity,
    (void *)agent_take_clear,
    (void *)agent_pin_self,
    (void *)agent_acquire_target,
    (void *)agent_find_nearest,
    (void *)agent_inspect,
    (void *)agent_inspect_slot,
    (void *)agent_desire_bind,
    (void *)agent_inspect_request_bind
};
__attribute__((visibility("default"), used))
int (*agent_lisp_handle_start_impl)(void) = 0;
__attribute__((visibility("default"), used))
int (*agent_lisp_enter_impl)(void) = 0;
__attribute__((visibility("default"), used))
int (*agent_lisp_post_task_impl)(unsigned long, int, int, int) = 0;
__attribute__((visibility("default"), used))
int (*agent_lisp_poll_reply_impl)(unsigned long *, int *, int *) = 0;
__attribute__((visibility("default"), used))
int (*agent_lisp_pool_stop_impl)(void) = 0;
__attribute__((visibility("default"), used))
int (*agent_lisp_gc_sample_impl)(unsigned long *, unsigned long *,
                             unsigned long *, unsigned long *,
                             unsigned long *, unsigned long *,
                             int *) = 0;

extern int initialize_lisp(int argc, char **argv, char **envp);
extern char **environ;

#ifndef AGENT_SBCL_HOME
#define AGENT_SBCL_HOME ""
#endif
#ifndef AGENT_LISP_CORE_DEFAULT
#define AGENT_LISP_CORE_DEFAULT ""
#endif

struct agent_job {
    int status;
    int done;
    void (*fn)(void *);
    void *fn_arg;
    struct agent_job *next;
};

static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_cv = PTHREAD_COND_INITIALIZER;
static pthread_t lisp_thread;
static struct agent_job *q_head;
static struct agent_job *q_tail;
static int start_called;
static int lisp_ready;
static int lisp_failed;
static char core_path[PATH_MAX];
static char error_buf[512];

static void set_error(const char *msg) {
    snprintf(error_buf, sizeof error_buf, "%s", msg ? msg : "");
}

const char *agent_lisp_last_error(void) {
    return error_buf;
}

static int readable(const char *path) {
    return path && path[0] && access(path, R_OK) == 0;
}

static int resolve_core(const char *requested) {
    if (requested && requested[0]) {
        if (!readable(requested)) {
            snprintf(error_buf, sizeof error_buf, "Lisp core is not readable: %s", requested);
            return -1;
        }
        snprintf(core_path, sizeof core_path, "%s", requested);
        return 0;
    }

    const char *env = getenv("AGENT_LISP_CORE");
    if (readable(env)) {
        snprintf(core_path, sizeof core_path, "%s", env);
        return 0;
    }

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            const char suffix[] = "/agent.core";
            size_t elen = strlen(exe);
            if (elen + sizeof suffix <= sizeof core_path) {
                char beside[PATH_MAX];
                memcpy(beside, exe, elen);
                memcpy(beside + elen, suffix, sizeof suffix);
                if (readable(beside)) {
                    memcpy(core_path, beside, elen + sizeof suffix);
                    return 0;
                }
            }
        }
    }

    if (readable(AGENT_LISP_CORE_DEFAULT)) {
        snprintf(core_path, sizeof core_path, "%s", AGENT_LISP_CORE_DEFAULT);
        return 0;
    }

    snprintf(error_buf, sizeof error_buf,
             "Could not find agent.core. Pass a path, or set AGENT_LISP_CORE.");
    return -1;
}

static int boot_lisp(void) {
    if (AGENT_SBCL_HOME[0]) {
        setenv("SBCL_HOME", AGENT_SBCL_HOME, 0);
    }

    char arg0[] = "agent";
    char opt_core[] = "--core";
    char opt_noinform[] = "--noinform";
    char opt_nodebug[] = "--disable-debugger";
    char *argv[] = {
        arg0,
        opt_core,
        core_path,
        opt_noinform,
        opt_nodebug,
        NULL
    };
    int rc = initialize_lisp(5, argv, environ);
    if (rc != 0) {
        snprintf(error_buf, sizeof error_buf, "initialize_lisp returned %d", rc);
        return -1;
    }
    if (!agent_lisp_pool_start_impl || !agent_lisp_post_task_impl
        || !agent_lisp_poll_reply_impl || !agent_lisp_pool_stop_impl
        || !agent_lisp_gc_sample_impl || !agent_lisp_handle_start_impl
        || !agent_lisp_enter_impl) {
        set_error("Lisp runtime returned without installing callable exports");
        return -1;
    }
    return 0;
}

static void *lisp_thread_main(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "lisp-main");

    int rc = boot_lisp();

    pthread_mutex_lock(&qmu);
    lisp_failed = rc;
    lisp_ready = 1;
    pthread_cond_broadcast(&work_cv);
    if (rc != 0) {
        pthread_mutex_unlock(&qmu);
        return NULL;
    }

    for (;;) {
        while (!q_head) {
            pthread_cond_wait(&work_cv, &qmu);
        }
        struct agent_job *job = q_head;
        q_head = job->next;
        if (!q_head) {
            q_tail = NULL;
        }
        pthread_mutex_unlock(&qmu);

        /* fn runs on this thread, which is the only thread that may
           enter Lisp. It calls the pool exports directly. It must not
           call agent_lisp_on_main: that waits for this same thread
           and deadlocks. The wire process does not use this path. */
        int status = 0;
        if (job->fn) {
            job->fn(job->fn_arg);
        } else {
            status = -1;
        }

        pthread_mutex_lock(&qmu);
        job->status = status;
        job->done = 1;
        pthread_cond_broadcast(&work_cv);
    }
    return NULL;
}

int agent_lisp_start(const char *requested_core) {
    pthread_mutex_lock(&qmu);
    if (start_called) {
        while (!lisp_ready) {
            pthread_cond_wait(&work_cv, &qmu);
        }
        int rc = lisp_failed;
        pthread_mutex_unlock(&qmu);
        return rc;
    }

    if (resolve_core(requested_core) != 0) {
        pthread_mutex_unlock(&qmu);
        return -1;
    }

    start_called = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    /* SBCL uses this thread's stack as the Lisp control stack. */
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    int create_rc = pthread_create(&lisp_thread, &attr, lisp_thread_main, NULL);
    pthread_attr_destroy(&attr);
    if (create_rc != 0) {
        start_called = 0;
        snprintf(error_buf, sizeof error_buf, "pthread_create failed: %s", strerror(create_rc));
        pthread_mutex_unlock(&qmu);
        return -1;
    }

    while (!lisp_ready) {
        pthread_cond_wait(&work_cv, &qmu);
    }
    int rc = lisp_failed;
    pthread_mutex_unlock(&qmu);
    return rc;
}

int agent_lisp_on_main(void (*fn)(void *), void *arg) {
    if (!fn) {
        set_error("on_main function is NULL");
        return -1;
    }

    pthread_mutex_lock(&qmu);
    if (!lisp_ready || lisp_failed) {
        pthread_mutex_unlock(&qmu);
        if (!error_buf[0]) {
            set_error("Lisp runtime is not started");
        }
        return -1;
    }

    struct agent_job job;
    memset(&job, 0, sizeof job);
    job.fn = fn;
    job.fn_arg = arg;
    if (q_tail) {
        q_tail->next = &job;
    } else {
        q_head = &job;
    }
    q_tail = &job;
    pthread_cond_signal(&work_cv);

    while (!job.done) {
        pthread_cond_wait(&work_cv, &qmu);
    }
    int status = job.status;
    pthread_mutex_unlock(&qmu);
    return status;
}
