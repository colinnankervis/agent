;;;; Application image.
;;;;
;;;; The dev host embeds one image and calls the add/mul/spawn exports on
;;;; the thread that ran initialize_lisp. That is one heap and one
;;;; stop-the-world GC. It is not the production concurrency model.
;;;;
;;;; Production is lisp_worker: one process per image, a capped sb-thread
;;;; pool, and a bounded mailbox. C++ talks to the process through the
;;;; shared-memory rings in lisp_plane.h. The wire thread never calls
;;;; these exports.
;;;;
;;;; Do not:
;;;; - Start an sb-thread per order, request, or tick. The pool size is
;;;;   capped. One thread per feed, book, or strategy is a real pattern.
;;;;   One thread per request is not.
;;;; - Raise the pool because SBCL has no GIL. Measure the GC counters
;;;;   the worker publishes before adding a thread. Scale with processes.
;;;; - compile, load, or eval on the tick path. Use compile-off-tick,
;;;;   which is serialized and errors when *in-tick* is bound.
;;;; - Put a mutable Lisp object on the mailbox and share it across
;;;;   workers. Tasks and replies are unboxed slots in preallocated cells.
;;;; - Cons inside the per-tick arena and store that object. The arena is
;;;;   rewound after the task. Only the integer result escapes.
;;;; - Treat the spawn/join exports as the scheduler. They exist so the
;;;;   dev host can show that several SBCL threads run at once.

(defpackage #:myproject-lisp
  (:use #:cl)
  (:export #:save-image
           #:compile-off-tick))

(in-package #:myproject-lisp)

(defconstant +pool-max+ 8
  "Keep this equal to MP_LISP_POOL_MAX. One image does not get a large pool.")
(defconstant +mailbox-cap+ 1024)
(defconstant +mailbox-mask+ (1- +mailbox-cap+))

(defvar *task-lock* nil)
(defvar *task-cv* nil)
(defvar *reply-lock* nil)
(defvar *reply-space* nil)
(defvar *compile-gate* nil)
(defvar *gc-lock* nil)
(defvar *task-cells* nil)
(defvar *reply-cells* nil)
(defvar *task-head* 0)
(defvar *task-tail* 0)
(defvar *reply-head* 0)
(defvar *reply-tail* 0)
(defvar *stop* nil)
(defvar *threads* nil)
(defvar *workers-ready* 0)
(defvar *in-tick* nil)
(defvar *gc-prev-real* 0)
(defvar *gc-last-ns* 0)
(defvar *gc-max-ns* 0)
(defvar *gc-count* 0)
(defvar *bytes-base* nil)

(defstruct (mp-cell (:constructor make-mp-cell))
  (id 0 :type (unsigned-byte 64))
  (op 0 :type fixnum)
  (a 0 :type fixnum)
  (b 0 :type fixnum)
  (status 0 :type fixnum)
  (result 0 :type fixnum))

;; atomic-incf accepts structure slots, not specials. Word-sized so the
;; workers can bump the counters without taking the mailbox lock.
(defstruct (mp-counters (:constructor make-mp-counters))
  (tasks 0 :type sb-ext:word)
  (mailbox-full 0 :type sb-ext:word)
  (arenas 0 :type sb-ext:word))

(defvar *counters* nil)

(sb-alien:define-alien-routine ("myproject_pin_self" %pin-self) sb-alien:int
  (cpu sb-alien:int))

(defun note-gc ()
  ;; Runs on SBCL's finalizer thread, after a collection. Stay off the
  ;; allocator here. Counters are sampled later by the ingress thread.
  (let ((lock *gc-lock*))
    (when lock
      (sb-thread:with-mutex (lock)
        (let* ((now sb-ext:*gc-real-time*)
               (delta (max 0 (- now *gc-prev-real*)))
               (ns (* delta 1000)))
          (setf *gc-prev-real* now)
          (incf *gc-count*)
          (setf *gc-last-ns* ns)
          (when (> ns *gc-max-ns*)
            (setf *gc-max-ns* ns)))))))

(push #'note-gc sb-ext:*after-gc-hooks*)

(defun ensure-runtime ()
  (unless *counters*
    (setf *counters* (make-mp-counters)))
  (unless *task-lock*
    (setf *task-lock* (sb-thread:make-mutex :name "mp-tasks")
          *task-cv* (sb-thread:make-waitqueue :name "mp-tasks")
          *reply-lock* (sb-thread:make-mutex :name "mp-replies")
          *reply-space* (sb-thread:make-waitqueue :name "mp-reply-space")
          *compile-gate* (sb-thread:make-mutex :name "mp-compile")
          *gc-lock* (sb-thread:make-mutex :name "mp-gc")))
  (unless *task-cells*
    (setf *task-cells* (make-array +mailbox-cap+)
          *reply-cells* (make-array +mailbox-cap+))
    (dotimes (i +mailbox-cap+)
      (setf (svref *task-cells* i) (make-mp-cell)
            (svref *reply-cells* i) (make-mp-cell)))))

(defun clamp-pool (n)
  (min +pool-max+ (max 1 (if (numberp n) (floor n) 1))))

(defun compile-off-tick (definition)
  "Compile one definition. Serialized. Errors if called from a tick.
The tick path is native code that was compiled before the burst. This
function is the control plane, and SBCL's compiler lock is process-wide,
so two images compile independently and two callers in one image do not."
  (when *in-tick*
    (error "compile/load is serialized and is not allowed on the tick path"))
  (ensure-runtime)
  (sb-thread:with-mutex (*compile-gate*)
    (compile nil definition)))

(defun mailbox-post (id op a b)
  (ensure-runtime)
  (sb-thread:with-mutex (*task-lock*)
    (when *stop*
      (return-from mailbox-post -1))
    (when (>= (- *task-tail* *task-head*) +mailbox-cap+)
      (sb-ext:atomic-incf (mp-counters-mailbox-full *counters*))
      (return-from mailbox-post 1))
    (let ((cell (svref *task-cells* (logand *task-tail* +mailbox-mask+))))
      (setf (mp-cell-id cell) id
            (mp-cell-op cell) op
            (mp-cell-a cell) a
            (mp-cell-b cell) b)
      (incf *task-tail*))
    (sb-thread:condition-broadcast *task-cv*))
  0)

(defun take-task ()
  (sb-thread:with-mutex (*task-lock*)
    (loop
      (when (> *task-tail* *task-head*)
        (let* ((cell (svref *task-cells* (logand *task-head* +mailbox-mask+)))
               (id (mp-cell-id cell))
               (op (mp-cell-op cell))
               (a (mp-cell-a cell))
               (b (mp-cell-b cell)))
          (incf *task-head*)
          (return (values id op a b t))))
      (when *stop*
        (return (values 0 0 0 0 nil)))
      (sb-thread:condition-wait *task-cv* *task-lock*))))

(defun push-reply (id status result)
  (sb-thread:with-mutex (*reply-lock*)
    (loop
      (when (< (- *reply-tail* *reply-head*) +mailbox-cap+)
        (let ((cell (svref *reply-cells* (logand *reply-tail* +mailbox-mask+))))
          (setf (mp-cell-id cell) id
                (mp-cell-status cell) status
                (mp-cell-result cell) result)
          (incf *reply-tail*))
        (return t))
      (when *stop*
        (return nil))
      (sb-thread:condition-wait *reply-space* *reply-lock*))))

(defun poll-reply ()
  (sb-thread:with-mutex (*reply-lock*)
    (if (> *reply-tail* *reply-head*)
        (let* ((cell (svref *reply-cells* (logand *reply-head* +mailbox-mask+)))
               (id (mp-cell-id cell))
               (status (mp-cell-status cell))
               (result (mp-cell-result cell)))
          (incf *reply-head*)
          (sb-thread:condition-broadcast *reply-space*)
          (values id status result t))
        (values 0 0 0 nil))))

(defun call-dispatch (op a b)
  (declare (fixnum op a b))
  (cond ((= op 1) (values (+ a b) 0))
        ((= op 2) (values (* a b) 0))
        (t (values 0 -1))))

(defun fit-i32 (value status)
  (if (and (zerop status) (typep value '(signed-byte 32)))
      (values value 0)
      (values 0 (if (zerop status) -1 status))))

(defun make-tick-arena ()
  #+arena-allocator
  (handler-case
      (let ((arena (sb-vm:new-arena (* 1024 1024))))
        (if (sb-vm:arena-p arena) arena nil))
    (error () nil))
  #-arena-allocator
  nil)

(defun run-task (arena op a b)
  ;; *in-tick* is thread-local once bound. compile-off-tick sees it and
  ;; refuses. The integer result is copied out before the arena rewinds.
  (let ((*in-tick* t)
        (result 0)
        (status 0))
    (handler-case
        (progn
          #+arena-allocator
          (if (sb-vm:arena-p arena)
              (progn
                (sb-vm:with-arena (arena)
                  (multiple-value-bind (value st) (call-dispatch op a b)
                    (multiple-value-setq (result status) (fit-i32 value st))))
                (sb-vm:rewind-arena arena))
              (multiple-value-bind (value st) (call-dispatch op a b)
                (multiple-value-setq (result status) (fit-i32 value st))))
          #-arena-allocator
          (multiple-value-bind (value st) (call-dispatch op a b)
            (multiple-value-setq (result status) (fit-i32 value st))))
      (error ()
        (setf result 0 status -1)))
    (values result status)))

(defun worker-loop (cpu)
  (when (>= cpu 0)
    (%pin-self cpu))
  (let ((arena (make-tick-arena)))
    (when arena
      (sb-ext:atomic-incf (mp-counters-arenas *counters*))
      ;; First touch charges the thread-local arena buffer. Do it before
      ;; the baseline so the burst's byte count is the work itself.
      #+arena-allocator
      (when (sb-vm:arena-p arena)
        (sb-vm:with-arena (arena)
          nil)
        (sb-vm:rewind-arena arena)))
    ;; Arenas exist before the baseline, so bytes_since_ready is the
    ;; work that happens after the pool is up.
    (sb-thread:with-mutex (*task-lock*)
      (incf *workers-ready*)
      (sb-thread:condition-broadcast *task-cv*))
    (unwind-protect
         (loop
           (multiple-value-bind (id op a b ok) (take-task)
             (unless ok
               (return))
             (multiple-value-bind (result status) (run-task arena op a b)
               (push-reply id status result)
               (sb-ext:atomic-incf (mp-counters-tasks *counters*)))))
      #+arena-allocator
      (when (sb-vm:arena-p arena)
        (sb-vm:destroy-arena arena)))))

(defun start-pool (pool-size cpu-base)
  (when *threads*
    (error "Lisp pool is already running in this image"))
  (ensure-runtime)
  (let ((n (clamp-pool pool-size)))
    (setf *stop* nil
          *task-head* 0
          *task-tail* 0
          *reply-head* 0
          *reply-tail* 0
          (mp-counters-tasks *counters*) 0
          (mp-counters-mailbox-full *counters*) 0
          (mp-counters-arenas *counters*) 0
          *workers-ready* 0
          *bytes-base* nil)
    (sb-thread:with-mutex (*gc-lock*)
      (setf *gc-prev-real* sb-ext:*gc-real-time*
            *gc-last-ns* 0
            *gc-max-ns* 0
            *gc-count* 0))
    (let ((*in-tick* t)
          (tripped nil))
      (handler-case (compile-off-tick '(lambda () 0))
        (error () (setf tripped t)))
      (unless tripped
        (error "compile gate stayed open on a tick")))
    (let ((*compile-verbose* nil)
          (*compile-print* nil))
      (compile-off-tick '(lambda (x) (declare (fixnum x)) x)))
    (dotimes (i n)
      (let ((cpu (if (minusp cpu-base) -1 (+ cpu-base i)))
            (ordinal i))
        (push (sb-thread:make-thread
               (lambda () (worker-loop cpu))
               :name (format nil "mp-pool-~D" ordinal))
              *threads*)))
    (sb-thread:with-mutex (*task-lock*)
      (loop while (< *workers-ready* n)
            do (sb-thread:condition-wait *task-cv* *task-lock*)))
    (setf *bytes-base* (sb-ext:get-bytes-consed))
    n))

(defun stop-pool ()
  (unless *task-lock*
    (return-from stop-pool 0))
  (setf *stop* t)
  (sb-thread:with-mutex (*task-lock*)
    (sb-thread:condition-broadcast *task-cv*))
  (sb-thread:with-mutex (*reply-lock*)
    (sb-thread:condition-broadcast *reply-space*))
  (dolist (thread *threads*)
    (sb-thread:join-thread thread))
  (setf *threads* nil)
  0)

(defun clamp-u64 (n)
  (cond ((not (integerp n)) 0)
        ((minusp n) 0)
        ((> n #.(1- (ash 1 64))) #.(1- (ash 1 64)))
        (t n)))

(sb-alien:define-alien-callable mp-lisp-pool-start-impl sb-alien:int
    ((pool-size sb-alien:int)
     (cpu-base sb-alien:int))
  (handler-case
      (progn (start-pool pool-size cpu-base) 0)
    (error (condition)
      (format *error-output* "[lisp plane] pool start failed: ~A~%" condition)
      (finish-output *error-output*)
      -1)))

(sb-alien:define-alien-callable mp-lisp-post-task-impl sb-alien:int
    ((id sb-alien:unsigned-long)
     (op sb-alien:int)
     (a sb-alien:int)
     (b sb-alien:int))
  (mailbox-post id op a b))

(sb-alien:define-alien-callable mp-lisp-poll-reply-impl sb-alien:int
    ((id (sb-alien:* sb-alien:unsigned-long))
     (status (sb-alien:* sb-alien:int))
     (result (sb-alien:* sb-alien:int)))
  (multiple-value-bind (rid st res ok) (poll-reply)
    (cond (ok
           (setf (sb-alien:deref id) rid
                 (sb-alien:deref status) st
                 (sb-alien:deref result) res)
           1)
          (t 0))))

(sb-alien:define-alien-callable mp-lisp-pool-stop-impl sb-alien:int
    ()
  (stop-pool))

(sb-alien:define-alien-callable mp-lisp-gc-sample-impl sb-alien:int
    ((last-ns (sb-alien:* sb-alien:unsigned-long))
     (max-ns (sb-alien:* sb-alien:unsigned-long))
     (gc-count (sb-alien:* sb-alien:unsigned-long))
     (bytes (sb-alien:* sb-alien:unsigned-long))
     (tasks (sb-alien:* sb-alien:unsigned-long))
     (mailbox-full (sb-alien:* sb-alien:unsigned-long))
     (arenas (sb-alien:* sb-alien:int)))
  (if (not *gc-lock*)
      -1
      (let (last max count)
        (sb-thread:with-mutex (*gc-lock*)
          (setf last *gc-last-ns*
                max *gc-max-ns*
                count *gc-count*))
        (setf (sb-alien:deref last-ns) (clamp-u64 last)
              (sb-alien:deref max-ns) (clamp-u64 max)
              (sb-alien:deref gc-count) (clamp-u64 count)
              (sb-alien:deref bytes) (clamp-u64
                                         (let* ((now (sb-ext:get-bytes-consed))
                                                (base (or *bytes-base* now)))
                                           (- now base)))
              (sb-alien:deref tasks) (clamp-u64 (mp-counters-tasks *counters*))
              (sb-alien:deref mailbox-full) (clamp-u64 (mp-counters-mailbox-full *counters*))
              (sb-alien:deref arenas) (if (plusp (mp-counters-arenas *counters*)) 1 0))
        0)))

(sb-alien:define-alien-callable mp-lisp-add-impl sb-alien:int
    ((a sb-alien:int)
     (b sb-alien:int))
  (+ a b))

(sb-alien:define-alien-callable mp-lisp-mul-impl sb-alien:int
    ((a sb-alien:int)
     (b sb-alien:int))
  (* a b))

(sb-alien:define-alien-callable mp-lisp-thread-add-impl sb-alien:int
    ((a sb-alien:int)
     (b sb-alien:int))
  (let ((worker (sb-thread:make-thread
                 (lambda ()
                   (format t "[lisp thread ~A] ~D + ~D~%"
                           sb-thread:*current-thread* a b)
                   (finish-output)
                   (+ a b))
                 :name "myproject-worker")))
    (sb-thread:join-thread worker)))

;;; Dev probe only. Each call creates one SBCL thread. Do not use this
;;; as the production scheduler; the pool above is fixed-size.
(defvar *worker-lock* (sb-thread:make-mutex :name "myproject-workers"))
(defvar *worker-arrived* (sb-thread:make-waitqueue :name "myproject-arrived"))
(defvar *in-flight* 0)
(defvar *arrived* 0)
(defvar *peak-in-flight* 0)
(defvar *next-worker-id* 0)
(defvar *workers* (make-hash-table))

(defun note-arrival (cohort)
  ;; *arrived* only increases. Waiting on *in-flight* would deadlock if a
  ;; fast sibling finished and decremented before the others woke up.
  (sb-thread:with-mutex (*worker-lock*)
    (incf *in-flight*)
    (incf *arrived*)
    (setf *peak-in-flight* (max *peak-in-flight* *in-flight*))
    (sb-thread:condition-broadcast *worker-arrived*)
    (loop while (< *arrived* cohort)
          do (sb-thread:condition-wait *worker-arrived* *worker-lock*))))

(defun note-exit ()
  (sb-thread:with-mutex (*worker-lock*)
    (decf *in-flight*)))

(sb-alien:define-alien-callable mp-lisp-spawn-impl sb-alien:int
    ((a sb-alien:int)
     (b sb-alien:int)
     (cohort sb-alien:int))
  (let* ((cohort (max cohort 1))
         (id (sb-thread:with-mutex (*worker-lock*) (incf *next-worker-id*)))
         (thread (sb-thread:make-thread
                  (lambda ()
                    (format t "[lisp thread ~A] in cohort of ~D, ~D + ~D~%"
                            sb-thread:*current-thread* cohort a b)
                    (finish-output)
                    (note-arrival cohort)
                    (unwind-protect (+ a b)
                      (note-exit)))
                  :name (format nil "myproject-worker-~D" id))))
    (setf (gethash id *workers*) thread)
    id))

(sb-alien:define-alien-callable mp-lisp-join-impl sb-alien:int
    ((id sb-alien:int))
  (let ((thread (gethash id *workers*)))
    (cond
      ((null thread) -1)
      (t
       (remhash id *workers*)
       (handler-case (sb-thread:join-thread thread)
         (error (condition)
           (format *error-output* "[lisp] join ~D failed: ~A~%" id condition)
           (finish-output *error-output*)
           -1))))))

(sb-alien:define-alien-callable mp-lisp-peak-impl sb-alien:int
    ()
  *peak-in-flight*)

(defun save-image (path)
  "Write the core the C host passes to initialize_lisp."
  (sb-ext:save-lisp-and-die
   path
   :callable-exports '(mp-lisp-add-impl
                       mp-lisp-mul-impl
                       mp-lisp-thread-add-impl
                       mp-lisp-spawn-impl
                       mp-lisp-join-impl
                       mp-lisp-peak-impl
                       mp-lisp-pool-start-impl
                       mp-lisp-post-task-impl
                       mp-lisp-poll-reply-impl
                       mp-lisp-pool-stop-impl
                       mp-lisp-gc-sample-impl)))
