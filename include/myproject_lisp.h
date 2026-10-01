// C API for one embedded SBCL image.
//
// This is the dev setup: one host thread owns one image. Production
// traffic does not come through these blocking calls. See lisp_plane.h.
//
// myproject_lisp_start boots the runtime on a dedicated thread. That
// thread is SBCL's main Lisp thread. Every later call is queued to it.
// A pthread created outside SBCL cannot run Lisp, so C/C++ code must
// use these functions rather than the raw exports. The queue blocks
// the caller until Lisp returns, which includes a stop-the-world GC.
// Do not call it from a wire, NIC, book, or timer thread.
#ifndef MYPROJECT_LISP_H
#define MYPROJECT_LISP_H

#ifdef __cplusplus
extern "C" {
#endif

/* 0 on success. core_path may be NULL to search beside the executable,
   then MYPROJECT_LISP_CORE, then the path baked in at build time. */
int myproject_lisp_start(const char *core_path);

const char *myproject_lisp_last_error(void);

/* Each returns 0 and writes *result, or -1 and sets last_error. */
int myproject_lisp_add(int a, int b, int *result);
int myproject_lisp_mul(int a, int b, int *result);

/* Same sum, computed on a fresh SBCL thread and joined before return. */
int myproject_lisp_thread_add(int a, int b, int *result);

/* Start an independent SBCL thread and return its id without joining.
   cohort is the arrival count to wait for. That count starts at 0 when
   the core boots and only increases. Pass 1 to run as soon as this
   thread has started. For a group of N, spawn all N with cohort N
   before joining any of them. The threads share one heap and one core. */
int myproject_lisp_spawn(int a, int b, int cohort, int *id);
int myproject_lisp_join(int id, int *result);

/* Highest number of spawned workers that were in flight at once.
   Dev probe. The production scheduler is the capped pool in the
   multi-process plane, not one thread per call. */
int myproject_lisp_peak(int *count);

/* Run fn on the SBCL main thread and block until it returns.
   Exclusive: the worker process uses this once, as its ingress loop.
   The wire process never calls it. fn may call the alien exports;
   it must not call myproject_lisp_add or the other blocking entries,
   or it will deadlock waiting for itself. */
int myproject_lisp_on_main(void (*fn)(void *), void *arg);

#ifdef __cplusplus
}
#endif

#endif
