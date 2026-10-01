// C API for the agent process that embeds one SBCL image.
//
// Lisp stays in that process. The worker starts the image, then runs
// one ingress function on lisp-main. Ingress calls the pool exports
// the core installed: start, post, poll, stop, and a GC sample. Those
// are the agent's own door. C does not call an arbitrary Lisp routine,
// and the supervisor does not link this runtime. See lisp_plane.h.
//
// myproject_lisp_on_main blocks until fn returns, including a
// stop-the-world GC. fn runs on lisp-main and may call the pool
// exports directly. It must not call myproject_lisp_on_main again.
// Do not call any of these from a wire, NIC, book, or timer thread.
#ifndef MYPROJECT_LISP_H
#define MYPROJECT_LISP_H

#ifdef __cplusplus
extern "C" {
#endif

/* 0 on success. core_path may be NULL to search beside the executable,
   then MYPROJECT_LISP_CORE, then the path baked in at build time. */
int myproject_lisp_start(const char *core_path);

const char *myproject_lisp_last_error(void);

/* Run fn on lisp-main and block until it returns. The worker process
   uses this once, as its ingress loop. The wire process never calls it. */
int myproject_lisp_on_main(void (*fn)(void *), void *arg);

#ifdef __cplusplus
}
#endif

#endif
