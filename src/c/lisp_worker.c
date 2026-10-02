#define _GNU_SOURCE

/* One SBCL image in this process. The parent C++ process owns the wire
   and only shares the rings. Do not initialize Lisp in the parent, and
   do not let a raw pthread in this process call the alien exports.
   lisp-main is the ingress: it moves POD slots onto the mailbox and
   moves replies back. Strategy work runs on the capped pool.

   See the do-not list in include/lisp_plane.h. */

#include "lisp_plane_internal.h"
#include "agent_lisp.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

extern int (*agent_lisp_pool_start_impl)(int, int);
extern int (*agent_lisp_post_task_impl)(unsigned long, int, int, int);
extern int (*agent_lisp_poll_reply_impl)(unsigned long *, int *, int *);
extern int (*agent_lisp_pool_stop_impl)(void);
extern int (*agent_lisp_gc_sample_impl)(unsigned long *, unsigned long *,
                                    unsigned long *, unsigned long *,
                                    unsigned long *, unsigned long *,
                                    int *);

struct serve_ctx {
    struct plane_region *region;
    int pool_size;
    int cpu;
    int pool_cpu;
    int failed;
    struct plane_msg hold[32];
    uint32_t hold_n;
};

static void publish_sample(struct plane_control *control) {
    unsigned long last = 0, max_ns = 0, count = 0, bytes = 0, tasks = 0, full = 0;
    int arenas = 0;
    if (!agent_lisp_gc_sample_impl) {
        return;
    }
    if (agent_lisp_gc_sample_impl(&last, &max_ns, &count, &bytes, &tasks, &full, &arenas) != 0) {
        return;
    }
    plane_control_set_sample(control, last, max_ns, count, bytes, tasks, full, arenas);
}

static uint32_t pump_inbound(struct serve_ctx *ctx) {
    struct plane_msg batch[32];
    uint32_t got = 0;
    if (plane_ring_peek(plane_region_inbound(ctx->region), batch, 32, &got) != 0 || got == 0) {
        return 0;
    }
    uint32_t accepted = 0;
    for (uint32_t i = 0; i < got; i++) {
        /* 1 means the mailbox is full. Leave the rest in the ring so the
           C++ producer observes backpressure instead of a silent drop. */
        int rc = agent_lisp_post_task_impl(batch[i].id, batch[i].op, batch[i].a, batch[i].b);
        if (rc != 0) {
            break;
        }
        accepted++;
    }
    if (accepted > 0) {
        plane_ring_commit(plane_region_inbound(ctx->region), accepted);
    }
    return accepted;
}

static void write_hold(struct serve_ctx *ctx) {
    if (ctx->hold_n == 0) {
        return;
    }
    uint32_t wrote = 0;
    int rc = plane_ring_write(plane_region_outbound(ctx->region), ctx->hold, ctx->hold_n, &wrote);
    if (rc == -3) {
        ctx->failed = 1;
        return;
    }
    if (wrote > 0 && wrote < ctx->hold_n) {
        memmove(ctx->hold, ctx->hold + wrote,
                (ctx->hold_n - wrote) * sizeof(struct plane_msg));
    }
    if (wrote > 0) {
        ctx->hold_n -= wrote;
    }
}

static void pull_replies(struct serve_ctx *ctx) {
    while (ctx->hold_n < 32) {
        unsigned long id = 0;
        int status = 0;
        int result = 0;
        if (!agent_lisp_poll_reply_impl(&id, &status, &result)) {
            break;
        }
        struct plane_msg *msg = &ctx->hold[ctx->hold_n++];
        memset(msg, 0, sizeof *msg);
        msg->id = id;
        msg->status = status;
        msg->result = result;
    }
}

static void pump(struct serve_ctx *ctx, int *progress) {
    uint32_t accepted = pump_inbound(ctx);
    uint32_t held = ctx->hold_n;
    write_hold(ctx);
    pull_replies(ctx);
    write_hold(ctx);
    if (accepted > 0 || ctx->hold_n != held) {
        *progress = 1;
    }
}

static void serve(void *arg) {
    struct serve_ctx *ctx = arg;
    struct plane_control *control = plane_region_control(ctx->region);
    int pinned = agent_pin_self(ctx->cpu);
    /* Published before READY, so the parent's acquire load of the state
       sees the cpu this ingress thread actually got. */
    plane_control_set_pin(control, ctx->cpu, pinned);

    if (!agent_lisp_pool_start_impl
        || agent_lisp_pool_start_impl(ctx->pool_size, ctx->pool_cpu) != 0) {
        ctx->failed = 1;
        plane_control_store_state(control, PLANE_STATE_DEAD);
        return;
    }
    publish_sample(control);
    if (plane_control_cas_state(control, PLANE_STATE_INIT, PLANE_STATE_READY) != 0) {
        agent_lisp_pool_stop_impl();
        plane_control_store_state(control, PLANE_STATE_DEAD);
        ctx->failed = 1;
        return;
    }

    int spins = 0;
    unsigned loops = 0;
    while (plane_control_state(control) == PLANE_STATE_READY && !ctx->failed) {
        int progress = 0;
        pump(ctx, &progress);
        if ((++loops & 63u) == 0u) {
            publish_sample(control);
        }
        if (progress) {
            spins = 0;
            continue;
        }
        /* Idle ingress, not the wire. A short sleep keeps a dev box from
           spinning a core while strategies are quiet. */
        if (spins++ < 64) {
#if defined(__x86_64__)
            __asm__ __volatile__("pause");
#endif
        } else {
            spins = 0;
            struct timespec ts = {0, 50 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }

    if (agent_lisp_pool_stop_impl) {
        agent_lisp_pool_stop_impl();
    }
    for (int i = 0; i < 8; i++) {
        pull_replies(ctx);
        write_hold(ctx);
    }
    publish_sample(control);
    plane_control_store_state(control, PLANE_STATE_DEAD);
}

static const char *arg_value(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], flag) == 0) {
            return argv[i + 1];
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    /* If the supervisor dies, the kernel delivers SIGTERM. A leftover
       SBCL image should not outlive the wire process. */
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) {
        return 1;
    }

    const char *index_s = arg_value(argc, argv, "--index");
    const char *fd_s = arg_value(argc, argv, "--fd");
    const char *core = arg_value(argc, argv, "--core");
    const char *pool_s = arg_value(argc, argv, "--pool");
    const char *cpu_s = arg_value(argc, argv, "--cpu");
    const char *pool_cpu_s = arg_value(argc, argv, "--pool-cpu");
    if (!fd_s || !core || !pool_s || !cpu_s || !pool_cpu_s) {
        fprintf(stderr, "usage: lisp_worker --index N --fd N --core PATH --pool N --cpu N --pool-cpu N\n");
        return 2;
    }

    struct plane_region *region = plane_region_from_fd(atoi(fd_s));
    if (!region) {
        return 1;
    }
    if (agent_lisp_start(core) != 0) {
        fprintf(stderr, "lisp worker %s: %s\n", index_s ? index_s : "?",
                agent_lisp_last_error());
        plane_control_store_state(plane_region_control(region), PLANE_STATE_DEAD);
        plane_region_close(region);
        return 1;
    }

    struct serve_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.region = region;
    ctx.pool_size = atoi(pool_s);
    ctx.cpu = atoi(cpu_s);
    ctx.pool_cpu = atoi(pool_cpu_s);
    int rc = agent_lisp_on_main(serve, &ctx);
    plane_region_close(region);
    if (rc != 0 || ctx.failed) {
        return 1;
    }
    return 0;
}
