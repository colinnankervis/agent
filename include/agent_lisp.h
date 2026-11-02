/* C API for the agent process that embeds one SBCL image.
 *
 * Lisp stays in that process. The worker starts the image, then runs
 * one ingress function on lisp-main. Ingress calls the pool exports
 * the core installed: start, post, poll, stop, and a GC sample. Those
 * are the agent's own door. C does not call an arbitrary Lisp routine,
 * and the supervisor does not link this runtime. See lisp_plane.h.
 *
 * agent_lisp_on_main blocks until fn returns, including a
 * stop-the-world GC. fn runs on the pthread that called
 * initialize_lisp. That pthread is not a Lisp thread after
 * initialize_lisp returns. The worker enters one alien callable
 * for the whole ingress loop and calls the pool exports from
 * inside it. fn must not call agent_lisp_on_main again.
 * Do not call any of these from a socket, logger, or timer thread.
 */
#ifndef AGENT_LISP_H
#define AGENT_LISP_H

#ifdef __cplusplus
extern "C" {
#endif

/* 0 on success. core_path may be NULL to search beside the executable,
   then AGENT_LISP_CORE, then the path baked in at build time. */
int agent_lisp_start(const char *core_path);

const char *agent_lisp_last_error(void);

/* Run fn on lisp-main and block until it returns. The worker process
   uses this once, as its ingress loop. The host never calls it. */
int agent_lisp_on_main(void (*fn)(void *), void *arg);

#ifdef __cplusplus
}
#endif

#endif
