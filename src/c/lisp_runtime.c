#define _GNU_SOURCE

#include "myproject_lisp.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Filled in by the core's :callable-exports startup. The names match
   the alien names of the DEFINE-ALIEN-CALLABLE forms in image.lisp.
   They have to be global data symbols so SBCL can dlsym them and store
   the function pointers. */
__attribute__((visibility("default"), used))
int (*mp_lisp_add_impl)(int, int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_mul_impl)(int, int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_thread_add_impl)(int, int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_spawn_impl)(int, int, int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_join_impl)(int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_peak_impl)(void) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_pool_start_impl)(int, int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_post_task_impl)(unsigned long, int, int, int) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_poll_reply_impl)(unsigned long *, int *, int *) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_pool_stop_impl)(void) = 0;
__attribute__((visibility("default"), used))
int (*mp_lisp_gc_sample_impl)(unsigned long *, unsigned long *,
                             unsigned long *, unsigned long *,
                             unsigned long *, unsigned long *,
                             int *) = 0;

extern int initialize_lisp(int argc, char **argv, char **envp);
extern char **environ;

#ifndef MYPROJECT_SBCL_HOME
#define MYPROJECT_SBCL_HOME ""
#endif
#ifndef MYPROJECT_LISP_CORE_DEFAULT
#define MYPROJECT_LISP_CORE_DEFAULT ""
#endif

enum mp_op {
    MP_OP_ADD = 1,
    MP_OP_MUL = 2,
    MP_OP_THREAD_ADD = 3,
    MP_OP_SPAWN = 4,
    MP_OP_JOIN = 5,
    MP_OP_PEAK = 6,
    MP_OP_CALL = 7
};

struct mp_job {
    enum mp_op op;
    int a;
    int b;
    int c;
    int result;
    int status;
    int done;
    void (*fn)(void *);
    void *fn_arg;
    struct mp_job *next;
};

static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_cv = PTHREAD_COND_INITIALIZER;
static pthread_t lisp_thread;
static struct mp_job *q_head;
static struct mp_job *q_tail;
static int start_called;
static int lisp_ready;
static int lisp_failed;
static char core_path[PATH_MAX];
static char error_buf[512];

static void set_error(const char *msg) {
    snprintf(error_buf, sizeof error_buf, "%s", msg ? msg : "");
}

const char *myproject_lisp_last_error(void) {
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

    const char *env = getenv("MYPROJECT_LISP_CORE");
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
            const char suffix[] = "/myproject.core";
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

    if (readable(MYPROJECT_LISP_CORE_DEFAULT)) {
        snprintf(core_path, sizeof core_path, "%s", MYPROJECT_LISP_CORE_DEFAULT);
        return 0;
    }

    snprintf(error_buf, sizeof error_buf,
             "Could not find myproject.core. Pass a path, or set MYPROJECT_LISP_CORE.");
    return -1;
}

static int boot_lisp(void) {
    if (MYPROJECT_SBCL_HOME[0]) {
        setenv("SBCL_HOME", MYPROJECT_SBCL_HOME, 0);
    }

    char arg0[] = "myproject";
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
    if (!mp_lisp_add_impl || !mp_lisp_mul_impl || !mp_lisp_thread_add_impl
        || !mp_lisp_spawn_impl || !mp_lisp_join_impl || !mp_lisp_peak_impl
        || !mp_lisp_pool_start_impl || !mp_lisp_post_task_impl
        || !mp_lisp_poll_reply_impl || !mp_lisp_pool_stop_impl
        || !mp_lisp_gc_sample_impl) {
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
        struct mp_job *job = q_head;
        q_head = job->next;
        if (!q_head) {
            q_tail = NULL;
        }
        pthread_mutex_unlock(&qmu);

        int result = 0;
        int status = 0;
        switch (job->op) {
        case MP_OP_ADD:
            result = mp_lisp_add_impl(job->a, job->b);
            break;
        case MP_OP_MUL:
            result = mp_lisp_mul_impl(job->a, job->b);
            break;
        case MP_OP_THREAD_ADD:
            result = mp_lisp_thread_add_impl(job->a, job->b);
            break;
        case MP_OP_SPAWN:
            result = mp_lisp_spawn_impl(job->a, job->b, job->c);
            break;
        case MP_OP_JOIN:
            result = mp_lisp_join_impl(job->a);
            break;
        case MP_OP_PEAK:
            result = mp_lisp_peak_impl();
            break;
        case MP_OP_CALL:
            /* fn runs on this thread, which is the only thread that may
               enter Lisp. It must not call submit(): that waits for this
               same thread and deadlocks. The wire process does not use
               this path. */
            if (job->fn) {
                job->fn(job->fn_arg);
            } else {
                status = -1;
            }
            break;
        default:
            status = -1;
            break;
        }

        pthread_mutex_lock(&qmu);
        job->result = result;
        job->status = status;
        job->done = 1;
        pthread_cond_broadcast(&work_cv);
    }
    return NULL;
}

int myproject_lisp_start(const char *requested_core) {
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

/* Blocks until lisp-main finishes the job, including any stop-the-world
   GC that hits while the job runs. Dev entry only. The wire path uses
   mp_plane_try_send and does not call this. */
static int submit(enum mp_op op, int a, int b, int c, int *result) {
    if (!result) {
        set_error("result pointer is NULL");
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

    struct mp_job job;
    memset(&job, 0, sizeof job);
    job.op = op;
    job.a = a;
    job.b = b;
    job.c = c;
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
    int value = job.result;
    pthread_mutex_unlock(&qmu);

    if (status != 0) {
        set_error("Lisp callable rejected the request");
        return -1;
    }
    *result = value;
    return 0;
}

int myproject_lisp_add(int a, int b, int *result) {
    return submit(MP_OP_ADD, a, b, 0, result);
}

int myproject_lisp_mul(int a, int b, int *result) {
    return submit(MP_OP_MUL, a, b, 0, result);
}

int myproject_lisp_thread_add(int a, int b, int *result) {
    return submit(MP_OP_THREAD_ADD, a, b, 0, result);
}

int myproject_lisp_spawn(int a, int b, int cohort, int *id) {
    return submit(MP_OP_SPAWN, a, b, cohort, id);
}

int myproject_lisp_join(int id, int *result) {
    int status = submit(MP_OP_JOIN, id, 0, 0, result);
    if (status == 0 && result && *result < 0) {
        set_error("Lisp thread join failed");
        return -1;
    }
    return status;
}

int myproject_lisp_peak(int *count) {
    return submit(MP_OP_PEAK, 0, 0, 0, count);
}

int myproject_lisp_on_main(void (*fn)(void *), void *arg) {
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

    struct mp_job job;
    memset(&job, 0, sizeof job);
    job.op = MP_OP_CALL;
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
