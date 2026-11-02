;;;; Application image for one lisp_worker process.
;;;;
;;;; Lisp stays in this process. lisp-main is ingress: it starts the
;;;; capped pool and moves POD messages between the ring and the mailbox.
;;;; Pool threads call C (the view aliens, agent_pin_self).
;;;; START is not a pool task. lisp-main calls
;;;; agent_lisp_handle_start_impl, which loads one script.
;;;; C does not call an arbitrary Lisp function. The supervisor never
;;;; links this image; it exchanges rings with the worker process.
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

(defpackage #:agent-lisp
  (:use #:cl)
  (:export #:save-image
           #:compile-off-tick))

(in-package #:agent-lisp)

(defconstant +pool-max+ 8
  "Keep this equal to PLANE_POOL_MAX. One image does not get a large pool.")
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
(defvar *agent-think* nil)

(defstruct (agent-cell (:constructor make-agent-cell))
  (id 0 :type (unsigned-byte 64))
  (op 0 :type fixnum)
  (a 0 :type fixnum)
  (b 0 :type fixnum)
  (status 0 :type fixnum)
  (result 0 :type fixnum))

;; atomic-incf accepts structure slots, not specials. Word-sized so the
;; workers can bump the counters without taking the mailbox lock.
(defstruct (agent-counters (:constructor make-agent-counters))
  (tasks 0 :type sb-ext:word)
  (mailbox-full 0 :type sb-ext:word)
  (arenas 0 :type sb-ext:word))

(defvar *counters* nil)

(sb-alien:define-alien-routine ("agent_pin_self" %pin-self) sb-alien:int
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
    (setf *counters* (make-agent-counters)))
  (unless *task-lock*
    (setf *task-lock* (sb-thread:make-mutex :name "agent-tasks")
          *task-cv* (sb-thread:make-waitqueue :name "agent-tasks")
          *reply-lock* (sb-thread:make-mutex :name "agent-replies")
          *reply-space* (sb-thread:make-waitqueue :name "agent-reply-space")
          *compile-gate* (sb-thread:make-mutex :name "agent-compile")
          *gc-lock* (sb-thread:make-mutex :name "agent-gc")))
  (unless *task-cells*
    (setf *task-cells* (make-array +mailbox-cap+)
          *reply-cells* (make-array +mailbox-cap+))
    (dotimes (i +mailbox-cap+)
      (setf (svref *task-cells* i) (make-agent-cell)
            (svref *reply-cells* i) (make-agent-cell)))))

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

(defun load-off-tick (path)
  "Load one file on lisp-main. The tick path is refused."
  (when *in-tick*
    (error "compile/load is serialized and is not allowed on the tick path"))
  (ensure-runtime)
  (sb-thread:with-mutex (*compile-gate*)
    (load path)))

(defun mailbox-post (id op a b)
  (ensure-runtime)
  (sb-thread:with-mutex (*task-lock*)
    (when *stop*
      (return-from mailbox-post -1))
    (when (>= (- *task-tail* *task-head*) +mailbox-cap+)
      (sb-ext:atomic-incf (agent-counters-mailbox-full *counters*))
      (return-from mailbox-post 1))
    (let ((cell (svref *task-cells* (logand *task-tail* +mailbox-mask+))))
      (setf (agent-cell-id cell) id
            (agent-cell-op cell) op
            (agent-cell-a cell) a
            (agent-cell-b cell) b)
      (incf *task-tail*))
    (sb-thread:condition-broadcast *task-cv*))
  0)

(defun take-task ()
  (sb-thread:with-mutex (*task-lock*)
    (loop
      (when (> *task-tail* *task-head*)
        (let* ((cell (svref *task-cells* (logand *task-head* +mailbox-mask+)))
               (id (agent-cell-id cell))
               (op (agent-cell-op cell))
               (a (agent-cell-a cell))
               (b (agent-cell-b cell)))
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
          (setf (agent-cell-id cell) id
                (agent-cell-status cell) status
                (agent-cell-result cell) result)
          (incf *reply-tail*))
        (return t))
      (when *stop*
        (return nil))
      (sb-thread:condition-wait *reply-space* *reply-lock*))))

(defun poll-reply ()
  (sb-thread:with-mutex (*reply-lock*)
    (if (> *reply-tail* *reply-head*)
        (let* ((cell (svref *reply-cells* (logand *reply-head* +mailbox-mask+)))
               (id (agent-cell-id cell))
               (status (agent-cell-status cell))
               (result (agent-cell-result cell)))
          (incf *reply-head*)
          (sb-thread:condition-broadcast *reply-space*)
          (values id status result t))
        (values 0 0 0 nil))))

(sb-alien:define-alien-routine ("agent_map_copy" %map-copy) sb-alien:int
  (dst (* sb-alien:unsigned-char))
  (dst-len sb-alien:int)
  (width (* sb-alien:int))
  (height (* sb-alien:int))
  (generation (* (sb-alien:unsigned 32))))

(sb-alien:define-alien-routine ("agent_view_objects" %view-objects) sb-alien:int
  (dst (* sb-alien:unsigned-char))
  (cap sb-alien:int)
  (count (* sb-alien:int))
  (generation (* (sb-alien:unsigned 32))))

(sb-alien:define-alien-routine ("agent_self" %self) sb-alien:int
  (x (* sb-alien:int))
  (y (* sb-alien:int))
  (actor-id (* (sb-alien:unsigned 64)))
  (carrying (* sb-alien:int))
  (generation (* (sb-alien:unsigned 32))))

(sb-alien:define-alien-routine ("agent_view_cargo" %view-cargo) sb-alien:int
  (object-ids (* (sb-alien:unsigned 64)))
  (cap sb-alien:int)
  (count (* sb-alien:int))
  (generation (* (sb-alien:unsigned 32))))

(sb-alien:define-alien-routine ("agent_command_move_to" %move-to) sb-alien:int
  (object-id (sb-alien:unsigned 64)))

(sb-alien:define-alien-routine ("agent_command_harvest" %harvest) sb-alien:int
  (object-id (sb-alien:unsigned 64)))

(sb-alien:define-alien-routine ("agent_command_deposit" %deposit) sb-alien:int
  (object-id (sb-alien:unsigned 64)))

(sb-alien:define-alien-routine ("agent_log" %agent-log) sb-alien:int
  (level sb-alien:int)
  (text sb-alien:c-string))

(sb-alien:define-alien-routine ("agent_script_path" %script-path) sb-alien:int
  (dst (* char))
  (dst-len sb-alien:int))

;; initialize_lisp returns only after it unregisters the calling
;; pthread. C enters this once and stays inside it for the ingress
;; loop, so later alien calls run on a live Lisp thread.
(sb-alien:define-alien-routine ("agent_serve_loop" %serve-loop) sb-alien:void)

(defun call-dispatch (op a b)
  ;; THINK is opcode 1. The script registers *agent-think*.
  (declare (fixnum op a b)
           (ignore a b))
  (cond ((= op 1)
         (let ((fn *agent-think*))
           (when fn
             (funcall fn)))
         (values 0 0))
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
      (sb-ext:atomic-incf (agent-counters-arenas *counters*))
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
               (sb-ext:atomic-incf (agent-counters-tasks *counters*)))))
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
          (agent-counters-tasks *counters*) 0
          (agent-counters-mailbox-full *counters*) 0
          (agent-counters-arenas *counters*) 0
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
               :name (format nil "agent-pool-~D" ordinal))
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

(sb-alien:define-alien-callable agent-lisp-pool-start-impl sb-alien:int
    ((pool-size sb-alien:int)
     (cpu-base sb-alien:int))
  (handler-case
      (progn (start-pool pool-size cpu-base) 0)
    (error (condition)
      (format *error-output* "[lisp plane] pool start failed: ~A~%" condition)
      (finish-output *error-output*)
      -1)))

(sb-alien:define-alien-callable agent-lisp-post-task-impl sb-alien:int
    ((id sb-alien:unsigned-long)
     (op sb-alien:int)
     (a sb-alien:int)
     (b sb-alien:int))
  (mailbox-post id op a b))

(sb-alien:define-alien-callable agent-lisp-poll-reply-impl sb-alien:int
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

(sb-alien:define-alien-callable agent-lisp-pool-stop-impl sb-alien:int
    ()
  (stop-pool))

(sb-alien:define-alien-callable agent-lisp-enter-impl sb-alien:int
    ()
  (%serve-loop)
  0)

(sb-alien:define-alien-callable agent-lisp-handle-start-impl sb-alien:int
    ()
  (handler-case
      (sb-alien:with-alien ((buf (array char 4096)))
        (setf (sb-alien:deref buf 0) 0)
        (let ((rc (%script-path (sb-alien:cast buf (* char)) 4096)))
          (cond ((/= rc 0) 1)
                (t
                 (load-off-tick (copy-seq (sb-alien:cast buf sb-alien:c-string)))
                 0))))
    (error (condition)
      (format *error-output* "[lisp worker] script load failed: ~A~%" condition)
      (finish-output *error-output*)
      1)))

(sb-alien:define-alien-callable agent-lisp-gc-sample-impl sb-alien:int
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
              (sb-alien:deref tasks) (clamp-u64 (agent-counters-tasks *counters*))
              (sb-alien:deref mailbox-full) (clamp-u64 (agent-counters-mailbox-full *counters*))
              (sb-alien:deref arenas) (if (plusp (agent-counters-arenas *counters*)) 1 0))
        0)))

(defun save-image (path)
  "Write the core lisp_worker passes to initialize_lisp."
  (sb-ext:save-lisp-and-die
   path
   :callable-exports '(agent-lisp-pool-start-impl
                       agent-lisp-post-task-impl
                       agent-lisp-poll-reply-impl
                       agent-lisp-pool-stop-impl
                       agent-lisp-gc-sample-impl
                       agent-lisp-handle-start-impl
                       agent-lisp-enter-impl)))
