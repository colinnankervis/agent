;;;; Application image for one agentworker process.
;;;;
;;;; Lisp stays in this process. lisp-main is ingress: it starts the
;;;; capped pool and moves a POD THINK onto the mailbox for that slot.
;;;; Pool thread i reads only mailbox i. Pool threads call C (the view
;;;; aliens, agent_pin_self).
;;;; START, LOAD, and CLEAR are not pool tasks. lisp-main calls
;;;; agent_lisp_handle_start_impl, which loads one script or runs
;;;; *slot-clear*. Opcodes 3 and 4 are refused if they reach the pool.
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
(defconstant +slot-mail-cap+ 64
  "Tasks for one slot. The reply ring stays larger.")
(defconstant +slot-mail-mask+ (1- +slot-mail-cap+))
(defconstant +reply-cap+ 1024)
(defconstant +reply-mask+ (1- +reply-cap+))

(defvar *task-lock* nil)
(defvar *task-cv* nil)
(defvar *reply-lock* nil)
(defvar *reply-space* nil)
(defvar *compile-gate* nil)
(defvar *gc-lock* nil)
(defvar *reply-cells* nil)
(defvar *reply-head* 0)
(defvar *reply-tail* 0)
(defvar *mails* nil)
(defvar *pool-n* 0)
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
(defvar *think-slot* 0)
(defvar *think-caste* 0)
(defvar *slot-clear* nil)

(defstruct (agent-cell (:constructor make-agent-cell))
  (id 0 :type (unsigned-byte 64))
  (op 0 :type fixnum)
  (a 0 :type fixnum)
  (b 0 :type fixnum)
  (status 0 :type fixnum)
  (result 0 :type fixnum))

;; One mailbox per pool thread. Thread i reads only mailbox i.
(defstruct (agent-mail (:constructor make-agent-mail))
  lock
  cv
  cells
  (head 0 :type fixnum)
  (tail 0 :type fixnum))

;; atomic-incf accepts structure slots, not specials. Word-sized so the
;; workers can bump the counters without taking the mailbox lock.
(defstruct (agent-counters (:constructor make-agent-counters))
  (tasks 0 :type sb-ext:word)
  (mailbox-full 0 :type sb-ext:word)
  (arenas 0 :type sb-ext:word))

(defvar *counters* nil)
(defvar *slot-busy* nil)
(defvar *think-max* nil)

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
  (unless *slot-busy*
    (setf *slot-busy* (make-array +pool-max+ :initial-element 0)))
  (unless *think-max*
    (setf *think-max* (make-array +pool-max+ :initial-element nil)))
  (unless *task-lock*
    (setf *task-lock* (sb-thread:make-mutex :name "agent-tasks")
          *task-cv* (sb-thread:make-waitqueue :name "agent-tasks")
          *reply-lock* (sb-thread:make-mutex :name "agent-replies")
          *reply-space* (sb-thread:make-waitqueue :name "agent-reply-space")
          *compile-gate* (sb-thread:make-mutex :name "agent-compile")
          *gc-lock* (sb-thread:make-mutex :name "agent-gc")))
  (unless *reply-cells*
    (setf *reply-cells* (make-array +reply-cap+))
    (dotimes (i +reply-cap+)
      (setf (svref *reply-cells* i) (make-agent-cell))))
  (unless *mails*
    (setf *mails* (make-array +pool-max+))
    (dotimes (i +pool-max+)
      (let ((mail (make-agent-mail
                   :lock (sb-thread:make-mutex :name (format nil "agent-mail-~D" i))
                   :cv (sb-thread:make-waitqueue :name (format nil "agent-mail-~D" i))
                   :cells (make-array +slot-mail-cap+))))
        (dotimes (k +slot-mail-cap+)
          (setf (svref (agent-mail-cells mail) k) (make-agent-cell)))
        (setf (svref *mails* i) mail)))))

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

(sb-alien:define-alien-routine ("agent_log_error" %agent-log-error) sb-alien:int
  (text sb-alien:c-string))

(sb-alien:define-alien-routine ("agent_worker_note" %worker-note) sb-alien:void
  (text sb-alien:c-string))

(sb-alien:define-alien-routine ("agent_alien_slot_set" %alien-slot-set) sb-alien:void
  (slot sb-alien:int))

(defun slot-busy-set (slot value)
  (let ((mail (svref *mails* slot)))
    (sb-thread:with-mutex ((agent-mail-lock mail))
      (setf (svref *slot-busy* slot) value))))

(defun note-think-max (slot ms)
  ;; "wcet slot N M" keeps the slot in the comment. An integer second
  ;; word would be parsed as a command and dropped on agent_error_log.
  (when (and (>= slot 0) (< slot +pool-max+))
    (let ((prev (svref *think-max* slot)))
      (when (or (null prev) (> ms prev))
        (setf (svref *think-max* slot) ms)
        (%alien-slot-set slot)
        (%agent-log-error (format nil "wcet slot ~D ~D" slot ms))))))

(defun mailbox-post (id op a b)
  ;; Slot a is the mailbox index. Out of range drops the task so the
  ;; ring advances. Return 1 only when a non-think must stay on the ring.
  ;; Return 2 when a THINK is discarded: the ring moves on, and the
  ;; ingress loop does not drain an inspect request for it.
  (ensure-runtime)
  (let ((slot a))
    (unless (and (>= slot 0) (< slot *pool-n*))
      (return-from mailbox-post 0))
    (let ((mail (svref *mails* slot)))
      (sb-thread:with-mutex ((agent-mail-lock mail))
        (when *stop*
          (return-from mailbox-post -1))
        (when (>= (- (agent-mail-tail mail) (agent-mail-head mail)) +slot-mail-cap+)
          (sb-ext:atomic-incf (agent-counters-mailbox-full *counters*))
          (return-from mailbox-post (if (= op 1) 2 1)))
        (when (and (= op 1) (plusp (svref *slot-busy* slot)))
          (return-from mailbox-post 2))
        (let ((cell (svref (agent-mail-cells mail)
                           (logand (agent-mail-tail mail) +slot-mail-mask+))))
          (setf (agent-cell-id cell) id
                (agent-cell-op cell) op
                (agent-cell-a cell) a
                (agent-cell-b cell) b)
          (incf (agent-mail-tail mail)))
        (sb-thread:condition-broadcast (agent-mail-cv mail)))))
  0)

(defun take-task (mail)
  (sb-thread:with-mutex ((agent-mail-lock mail))
    (loop
      (when (> (agent-mail-tail mail) (agent-mail-head mail))
        (let* ((cell (svref (agent-mail-cells mail)
                            (logand (agent-mail-head mail) +slot-mail-mask+)))
               (id (agent-cell-id cell))
               (op (agent-cell-op cell))
               (a (agent-cell-a cell))
               (b (agent-cell-b cell)))
          (incf (agent-mail-head mail))
          (return (values id op a b t))))
      (when *stop*
        (return (values 0 0 0 0 nil)))
      (sb-thread:condition-wait (agent-mail-cv mail) (agent-mail-lock mail)))))

(defun push-reply (id status result)
  (sb-thread:with-mutex (*reply-lock*)
    (loop
      (when (< (- *reply-tail* *reply-head*) +reply-cap+)
        (let ((cell (svref *reply-cells* (logand *reply-tail* +reply-mask+))))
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
        (let* ((cell (svref *reply-cells* (logand *reply-head* +reply-mask+)))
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

(sb-alien:define-alien-routine ("agent_acquire_target" %acquire-target) sb-alien:int
  (designation (sb-alien:unsigned 32))
  (object-id (* (sb-alien:unsigned 64)))
  (x (* sb-alien:int))
  (y (* sb-alien:int)))

(sb-alien:define-alien-routine ("agent_find_nearest" %find-nearest) sb-alien:int
  (designation (sb-alien:unsigned 32))
  (from-x sb-alien:int)
  (from-y sb-alien:int)
  (object-id (* (sb-alien:unsigned 64)))
  (x (* sb-alien:int))
  (y (* sb-alien:int)))

(defun acquire-target (designation)
  "Entity id, x, and y, or nil. The C layer chooses the set."
  (sb-alien:with-alien ((id (sb-alien:unsigned 64))
                        (x sb-alien:int)
                        (y sb-alien:int))
    (if (zerop (%acquire-target designation (sb-alien:addr id)
                                 (sb-alien:addr x) (sb-alien:addr y)))
        (values id x y)
        nil)))

(defun find-nearest (designation from-x from-y)
  "Entity id, x, and y of the nearest match, or nil."
  (sb-alien:with-alien ((id (sb-alien:unsigned 64))
                        (x sb-alien:int)
                        (y sb-alien:int))
    (if (zerop (%find-nearest designation from-x from-y (sb-alien:addr id)
                               (sb-alien:addr x) (sb-alien:addr y)))
        (values id x y)
        nil)))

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

(sb-alien:define-alien-routine ("agent_take_clear" %take-clear) sb-alien:int
  (slot (* sb-alien:int)))

;; initialize_lisp returns only after it unregisters the calling
;; pthread. C enters this once and stays inside it for the ingress
;; loop, so later alien calls run on a live Lisp thread.
(sb-alien:define-alien-routine ("agent_serve_loop" %serve-loop) sb-alien:void)

(defun call-dispatch (op a b)
  ;; THINK is opcode 1. The script registers a zero-argument *agent-think*.
  ;; LOAD (3) and CLEAR (4) stay on lisp-main. If one reaches the pool,
  ;; refuse it and do not load or clear.
  (declare (fixnum op a b))
  (cond ((= op 1)
         (let ((*think-slot* a)
               (*think-caste* b)
               (fn *agent-think*))
           (when fn
             (funcall fn)))
         (values 0 0))
        ((or (= op 3) (= op 4))
         (values 0 -1))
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

(defun think-ms (t0)
  (let* ((units internal-time-units-per-second)
         (delta (max 0 (- (get-internal-real-time) t0))))
    (floor (* delta 1000) units)))

(defun run-task (arena op a b)
  ;; *in-tick* is thread-local once bound. compile-off-tick sees it and
  ;; refuses. The integer result is copied out before the arena rewinds.
  ;; The third value is the script duration in milliseconds, or nil.
  (let ((*in-tick* t)
        (result 0)
        (status 0)
        (t0 (when (= op 1) (get-internal-real-time))))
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
    (values result status (when t0 (think-ms t0)))))

(defun worker-loop (ordinal cpu)
  (when (>= cpu 0)
    (%pin-self cpu))
  (let ((arena (make-tick-arena))
        (mail (svref *mails* ordinal)))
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
           (multiple-value-bind (id op a b ok) (take-task mail)
             (unless ok
               (return))
             (when (= op 1)
               (slot-busy-set a 1))
             (multiple-value-bind (result status ms)
                 (unwind-protect (run-task arena op a b)
                   (when (= op 1)
                     (slot-busy-set a 0)))
               (push-reply id status result)
               (sb-ext:atomic-incf (agent-counters-tasks *counters*))
               (when ms
                 (note-think-max a ms)))))
      #+arena-allocator
      (when (sb-vm:arena-p arena)
        (sb-vm:destroy-arena arena)))))

(defun start-pool (pool-size cpu-base)
  (when *threads*
    (error "Lisp pool is already running in this image"))
  (ensure-runtime)
  (let ((n (clamp-pool pool-size)))
    (setf *stop* nil
          *pool-n* n
          *reply-head* 0
          *reply-tail* 0)
    (dotimes (i +pool-max+)
      (let ((mail (svref *mails* i)))
        (setf (agent-mail-head mail) 0
              (agent-mail-tail mail) 0)))
    (setf (agent-counters-tasks *counters*) 0
          (agent-counters-mailbox-full *counters*) 0
          (agent-counters-arenas *counters*) 0
          *workers-ready* 0
          *bytes-base* nil)
    (dotimes (i +pool-max+)
      (setf (svref *slot-busy* i) 0
            (svref *think-max* i) nil))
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
               (lambda () (worker-loop ordinal cpu))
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
  (when *mails*
    (dotimes (i +pool-max+)
      (let ((mail (svref *mails* i)))
        (sb-thread:with-mutex ((agent-mail-lock mail))
          (sb-thread:condition-broadcast (agent-mail-cv mail))))))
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
      (%worker-note (format nil "[lisp plane] pool start failed: ~A" condition))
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
  ;; A pending clear reuses this callable. Lisp unloads that slot and
  ;; does not load. *in-tick* is unbound on lisp-main, so load-off-tick
  ;; is allowed on the load path and refused on the tick path.
  (handler-case
      (sb-alien:with-alien ((slot sb-alien:int)
                            (buf (array char 4096)))
        (setf slot -1)
        (cond ((zerop (%take-clear (sb-alien:addr slot)))
               (let ((fn *slot-clear*))
                 (when fn
                   (funcall fn slot)))
               0)
              (t
               (setf (sb-alien:deref buf 0) 0)
               (let ((rc (%script-path (sb-alien:cast buf (* char)) 4096)))
                 (cond ((/= rc 0) 1)
                       (t
                        (load-off-tick (copy-seq (sb-alien:cast buf sb-alien:c-string)))
                        0))))))
    (error (condition)
      (%worker-note (format nil "[lisp worker] script load failed: ~A" condition))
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
  "Write the core agentworker passes to initialize_lisp."
  (sb-ext:save-lisp-and-die
   path
   :callable-exports '(agent-lisp-pool-start-impl
                       agent-lisp-post-task-impl
                       agent-lisp-poll-reply-impl
                       agent-lisp-pool-stop-impl
                       agent-lisp-gc-sample-impl
                       agent-lisp-handle-start-impl
                       agent-lisp-enter-impl)))
