/* One SBCL image in this process. The host owns the rings and is the
   only publisher. lisp-main is the ingress: it moves POD slots onto
   the mailbox and moves replies back. START is handled here, not on
   the pool, because the slot's name does not fit the mailbox.
   See the do-not list in include/lisp_plane.h. */

#include "lisp_plane_internal.h"
#include "agent_lisp.h"
#include "layer.h"
#include "log_line.h"

#include <pthread.h>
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
extern int (*agent_lisp_handle_start_impl)(void);
extern int (*agent_lisp_enter_impl)(void);

/* Set on lisp-main just before the long-lived callable. */
static struct serve_ctx *serve_slot;

/* The logger, the socket thread, and lisp-main block these. One thread
   accepts them and exits the process, so a host SIGTERM or a terminal
   SIGINT is reapable while an insert retry is still inside the client. */
static void block_term(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

static void *term_main(void *unused) {
    sigset_t set;
    int sig = SIGTERM;
    (void)unused;
    pthread_setname_np(pthread_self(), "worker-term");
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    if (sigwait(&set, &sig) != 0) {
        sig = SIGTERM;
    }
    _exit(128 + sig);
}

struct serve_ctx {
    struct plane_region *region;
    int pool_size;
    int cpu;
    int pool_cpu;
    int failed;
    int start_done;
    int phase1;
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

static void enqueue_reply(struct serve_ctx *ctx, const struct plane_msg *msg) {
    if (ctx->hold_n >= 32) {
        return;
    }
    ctx->hold[ctx->hold_n++] = *msg;
}

static void handle_start(struct serve_ctx *ctx, struct plane_control *control,
                         const struct plane_msg *msg) {
    char name[32];
    int layer_rc;
    int lisp_rc = 1;
    struct plane_msg reply;
    memcpy(name, msg->name, sizeof name);
    name[31] = '\0';
    agent_load_set(0, 0, name);
    layer_rc = agent_layer_on_start(msg->a, name);
    if (layer_rc < 0) {
        ctx->failed = 1;
        plane_control_store_state(control, PLANE_STATE_DEAD);
        return;
    }
    if (agent_lisp_handle_start_impl) {
        lisp_rc = agent_lisp_handle_start_impl();
    }
    memset(&reply, 0, sizeof reply);
    reply.id = msg->id;
    reply.op = PLANE_OP_START;
    reply.a = msg->a;
    reply.status = (layer_rc == 0 && lisp_rc == 0) ? 0 : 1;
    enqueue_reply(ctx, &reply);
}

static void reply_status(struct serve_ctx *ctx, const struct plane_msg *msg, int status) {
    struct plane_msg reply;
    memset(&reply, 0, sizeof reply);
    reply.id = msg->id;
    reply.op = msg->op;
    reply.a = msg->a;
    reply.status = status;
    enqueue_reply(ctx, &reply);
}

static void handle_load(struct serve_ctx *ctx, const struct plane_msg *msg) {
    char name[32];
    int rc;
    int lisp_rc;
    memcpy(name, msg->name, sizeof name);
    name[31] = '\0';
    ctx->phase1 = 1;
    agent_load_set(msg->a, msg->b, name);
    rc = agent_layer_on_load(msg->a, msg->b, name);
    if (rc == 0) {
        lisp_rc = 1;
        if (agent_lisp_handle_start_impl) {
            lisp_rc = agent_lisp_handle_start_impl();
        }
        if (lisp_rc == 0) {
            agent_layer_mark_ready(msg->a);
        } else {
            rc = 1;
        }
    }
    reply_status(ctx, msg, rc);
}

static void handle_clear(struct serve_ctx *ctx, const struct plane_msg *msg) {
    int unload = 0;
    int rc = agent_layer_clear_begin(msg->a, &unload);
    if (rc == 0 && unload) {
        agent_request_clear(msg->a);
        if (agent_lisp_handle_start_impl) {
            (void)agent_lisp_handle_start_impl();
        }
    }
    if (rc == 0) {
        agent_layer_clear_finish(msg->a);
    }
    reply_status(ctx, msg, rc == 0 ? 0 : 3);
}

static uint32_t pump_inbound(struct serve_ctx *ctx, struct plane_control *control) {
    struct plane_msg batch[32];
    uint32_t got = 0;
    uint32_t accepted = 0;
    uint32_t i;
    if (plane_ring_peek(plane_region_inbound(ctx->region), batch, 32, &got) != 0 || got == 0) {
        return 0;
    }
    for (i = 0; i < got; i++) {
        if (batch[i].op == PLANE_OP_START) {
            if (!ctx->start_done) {
                handle_start(ctx, control, &batch[i]);
                ctx->start_done = 1;
            }
            accepted = i + 1;
            if (ctx->failed) {
                break;
            }
            continue;
        }
        if (batch[i].op == PLANE_OP_LOAD) {
            handle_load(ctx, &batch[i]);
            accepted = i + 1;
            continue;
        }
        if (batch[i].op == PLANE_OP_CLEAR) {
            handle_clear(ctx, &batch[i]);
            accepted = i + 1;
            continue;
        }
        if (!ctx->start_done && !ctx->phase1) {
            break;
        }
        /* 1 means the mailbox is full. Leave the rest in the ring. */
        if (agent_lisp_post_task_impl(batch[i].id, batch[i].op, batch[i].a, batch[i].b) != 0) {
            break;
        }
        accepted = i + 1;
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
    uint32_t accepted = pump_inbound(ctx, plane_region_control(ctx->region));
    uint32_t held = ctx->hold_n;
    write_hold(ctx);
    pull_replies(ctx);
    write_hold(ctx);
    if (accepted > 0 || ctx->hold_n != held) {
        *progress = 1;
    }
}

static void serve(void *arg);

/* initialize_lisp unregisters this pthread on the way out. Calling an
   alien callable after that attaches and detaches per call. The attach
   loses the gencgc open-region invariant once the pool is allocating.
   agent_lisp_enter_impl stays on the stack for this whole function, so
   post, poll, and the script load see a live Lisp thread. */
void agent_serve_loop(void) {
    serve(serve_slot);
}

static void enter_serve(void *arg) {
    serve_slot = arg;
    if (!agent_lisp_enter_impl) {
        serve_slot->failed = 1;
        return;
    }
    agent_lisp_enter_impl();
}

static void serve(void *arg) {
    struct serve_ctx *ctx = arg;
    struct plane_control *control = plane_region_control(ctx->region);
    int pinned;
    /* initialize_lisp may have unblocked these on this thread. Block
       them again before the pool inherits the mask. worker-term is
       the thread that accepts them. */
    block_term();
    pinned = agent_pin_self(ctx->cpu);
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
    agent_layer_shutdown();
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
    pthread_t term_thread;
    /* If the supervisor dies, the kernel delivers SIGTERM. A leftover
       SBCL image should not outlive the wire process. Block TERM and
       INT before any other thread exists, then let worker-term accept
       them. */
    block_term();
    if (pthread_create(&term_thread, NULL, term_main, NULL) != 0) {
        return 1;
    }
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
    const char *cnf = arg_value(argc, argv, "--cnf");
    const char *game = arg_value(argc, argv, "--game");
    const char *database = arg_value(argc, argv, "--database");
    const char *conn_s = arg_value(argc, argv, "--connections");
    const char *slots_s = arg_value(argc, argv, "--slots");
    int phase1 = 0;
    if (game && game[0]) {
        log_set_game(game);
    }
    if (conn_s || slots_s) {
        int conns = conn_s ? atoi(conn_s) : 1;
        int slots = slots_s ? atoi(slots_s) : conns;
        if (conns < 1 || conns > PLANE_POOL_MAX || slots < 1 || slots > conns) {
            worker_note("agentworker: bad --connections or --slots\n");
            return 2;
        }
        agent_layer_set_limits(conns, slots);
        phase1 = 1;
    }
    if (!fd_s || !core || !pool_s || !cpu_s || !pool_cpu_s) {
        worker_note("usage: agentworker --index N --fd N --core PATH --pool N --cpu N --pool-cpu N [--connections N --slots N] [--cnf PATH --game NAME --database NAME]\n");
        return 2;
    }
    agent_ruleset_announce();
    agent_layer_configure(cnf, game, database, core);

    struct plane_region *region = plane_region_from_fd(atoi(fd_s));
    if (!region) {
        return 1;
    }
    if (agent_lisp_start(core) != 0) {
        worker_note("lisp worker %s: %s\n", index_s ? index_s : "?",
                agent_lisp_last_error());
        plane_control_store_state(plane_region_control(region), PLANE_STATE_DEAD);
        plane_region_close(region);
        return 1;
    }
    /* This thread waits out the image. GC signals stay on Lisp threads. */
    agent_block_signals();

    struct serve_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.region = region;
    ctx.pool_size = atoi(pool_s);
    ctx.cpu = atoi(cpu_s);
    ctx.pool_cpu = atoi(pool_cpu_s);
    ctx.phase1 = phase1;
    int rc = agent_lisp_on_main(enter_serve, &ctx);
    plane_region_close(region);
    if (rc != 0 || ctx.failed) {
        return 1;
    }
    return 0;
}
