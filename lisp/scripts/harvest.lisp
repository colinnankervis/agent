;;;; Deer and hall. One command per published generation, round-robin
;;;; across admitted bodies. Designations 10 and 20 are the ruleset5
;;;; names for this scene. The path is the C-layer's.
(in-package #:agent-lisp)

(defvar *harvest-defs* nil
  "True once the bodies in the DEFS block have been compiled.
A second load of this file must not compile them again. Compiling the
alien definitions twice in this image loses an SBCL GC invariant.")

(defun install-harvest-defs ()
  ;; The fasl is the program. make fasl SCRIPT=harvest builds it. This
  ;; image only loads the sibling file.
  (let ((fasl (make-pathname :type "fasl" :defaults *load-pathname*)))
    (unless (probe-file fasl)
      (error "compiled harvest was not beside the script (~A)" fasl))
    (load fasl :verbose nil :print nil)))

(unless *harvest-defs*
  (setf *harvest-defs* t)
  (install-harvest-defs))

#|SCRIPT-BODY
(defvar *grid* (make-array 100 :element-type '(unsigned-byte 8) :initial-element 0))
(defvar *objs* (make-array (* 128 32) :element-type '(unsigned-byte 8) :initial-element 0))
(defvar *cargo* (make-array 8 :element-type '(unsigned-byte 64) :initial-element 0))
(defvar *seen* 0)

;; Persisted across thinks: cursor, revision, bindings, retry-count,
;; resume-token. No stack is saved. Bindings are freshly consed so a
;; setf does not mutate a quoted constant.
(defvar *sketch*
  (list :sketch-id "haul/gather-and-deliver"
        :cursor 'locate-source
        :revision 1
        :bindings (list (cons '?store nil)
                        (cons '?source nil)
                        (cons '?resource 'food))
        :retry-count 0
        :resume-token "haul/gather-and-deliver:1:locate-source"))

(defvar *body-actor* 0)

(defun sketch-cursor ()
  (getf *sketch* :cursor))

(defmacro on-heap (&body body)
  ;; The think runs in an arena that is rewound when it returns. A resume
  ;; token or request consed there is gone on the next think.
  `(sb-vm::without-arena ,@body))

(defun (setf sketch-cursor) (new)
  (setf (getf *sketch* :cursor) new)
  (setf (getf *sketch* :resume-token)
        (on-heap
          (format nil "~A:~D:~D:~(~A~)"
                  (getf *sketch* :sketch-id)
                  (getf *sketch* :revision)
                  *body-actor*
                  new)))
  new)

(defun sketch-binding (name)
  (cdr (assoc name (getf *sketch* :bindings))))

(defun (setf sketch-binding) (value name)
  (let ((cell (assoc name (getf *sketch* :bindings))))
    (if cell
        (setf (cdr cell) value)
        (on-heap
          (setf (getf *sketch* :bindings)
                (acons name value (getf *sketch* :bindings)))))
    value))

(defvar *last-applied* nil)
(defvar *outstanding* nil)
(defvar *request-seq* 0)
(defvar *narrate-alien* nil)

;; A second load of this file must not drop rows that are already thinking.
(defvar *rows* (make-hash-table :test 'equal))

(defstruct harvest-body
  actor
  sketch
  outstanding
  request-seq)

(defstruct harvest-row
  slot
  caste
  identity
  grid
  objs
  cargo
  seen
  last-applied
  bodies
  turn)

(defun fresh-sketch ()
  (list :sketch-id "haul/gather-and-deliver"
        :cursor 'locate-source
        :revision 1
        :bindings (list (cons '?store nil)
                        (cons '?source nil)
                        (cons '?resource 'food))
        :retry-count 0
        :resume-token "haul/gather-and-deliver:1:locate-source"))

(defun ensure-row (slot identity caste)
  (let ((key (list slot identity caste)))
    (or (gethash key *rows*)
        (setf (gethash key *rows*)
              (make-harvest-row
               :slot slot
               :caste caste
               :identity identity
               :grid (make-array 100 :element-type '(unsigned-byte 8) :initial-element 0)
               :objs (make-array (* 128 32) :element-type '(unsigned-byte 8) :initial-element 0)
               :cargo (make-array 8 :element-type '(unsigned-byte 64) :initial-element 0)
               :seen 0
               :last-applied nil
               :bodies (make-hash-table :test 'eql)
               :turn 0)))))

(defun ensure-body (row actor)
  (or (gethash actor (harvest-row-bodies row))
      (on-heap
        (setf (gethash actor (harvest-row-bodies row))
              (make-harvest-body :actor actor
                                 :sketch (fresh-sketch)
                                 :outstanding nil
                                 :request-seq 0)))))

(defun drop-gone (row admission)
  (let ((drop nil))
    (maphash (lambda (actor body)
               (declare (ignore body))
               (unless (member actor admission)
                 (push actor drop)))
             (harvest-row-bodies row))
    (on-heap
      (dolist (actor drop)
        (remhash actor (harvest-row-bodies row))))))

(defun find-row (slot caste)
  (maphash (lambda (key row)
             (declare (ignore key))
             (when (and (eql (harvest-row-slot row) slot)
                        (eql (harvest-row-caste row) caste))
               (return-from find-row row)))
           *rows*)
  nil)

(defun clear-slot (slot)
  (let ((drop nil))
    (maphash (lambda (key row)
               (declare (ignore row))
               (when (eql (first key) slot)
                 (push key drop)))
             *rows*)
    (dolist (key drop)
      (remhash key *rows*))))

(defun apply-view (gen)
  ;; A later snapshot is a newer generation. Equality would skip every
  ;; think after the first and the unit would never harvest.
  (if (or (null *last-applied*) (>= gen *last-applied*))
      (progn (setf *last-applied* gen) t)
      (progn
        (%agent-log 1 "request-full")
        nil)))

(defun cursor-name (cursor)
  (string-downcase (if (symbolp cursor) (symbol-name cursor) (string cursor))))

(handler-case
    (progn
      (sb-alien:define-alien-routine ("agent_log_narrate" %agent-log-narrate) sb-alien:int
        (level sb-alien:int)
        (text sb-alien:c-string)
        (sketch-id sb-alien:c-string)
        (cursor sb-alien:c-string)
        (revision (sb-alien:unsigned 32))
        (have-revision sb-alien:int)
        (resume-token sb-alien:c-string)
        (reject-reason sb-alien:c-string)
        (affordance-id sb-alien:c-string)
        (request-seq (sb-alien:unsigned 64))
        (have-request-seq sb-alien:int))
      (sb-alien:define-alien-routine ("agent_command_move_to_token" %move-to-token) sb-alien:int
        (object-id (sb-alien:unsigned 64))
        (token sb-alien:c-string))
      (sb-alien:define-alien-routine ("agent_command_harvest_token" %harvest-token) sb-alien:int
        (object-id (sb-alien:unsigned 64))
        (token sb-alien:c-string))
      (sb-alien:define-alien-routine ("agent_command_deposit_token" %deposit-token) sb-alien:int
        (object-id (sb-alien:unsigned 64))
        (token sb-alien:c-string))
      (sb-alien:define-alien-routine ("agent_map_copy_slot" %map-copy-slot) sb-alien:int
        (slot sb-alien:int)
        (dst (* sb-alien:unsigned-char))
        (dst-len sb-alien:int)
        (width (* sb-alien:int))
        (height (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_view_objects_slot" %view-objects-slot) sb-alien:int
        (slot sb-alien:int)
        (dst (* sb-alien:unsigned-char))
        (cap sb-alien:int)
        (count (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_roster_count_slot" %roster-count-slot) sb-alien:int
        (slot sb-alien:int)
        (count (* sb-alien:int)))
      (sb-alien:define-alien-routine ("agent_roster_at_slot" %roster-at-slot) sb-alien:int
        (slot sb-alien:int)
        (index sb-alien:int)
        (actor-id (* (sb-alien:unsigned 64)))
        (object-id (* (sb-alien:unsigned 64))))
      (sb-alien:define-alien-routine ("agent_self_actor_slot" %self-actor-slot) sb-alien:int
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (x (* sb-alien:int))
        (y (* sb-alien:int))
        (carrying (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_view_cargo_slot" %view-cargo-slot) sb-alien:int
        (slot sb-alien:int)
        (object-ids (* (sb-alien:unsigned 64)))
        (cap sb-alien:int)
        (count (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_view_versions_slot" %view-versions-slot) sb-alien:void
        (slot sb-alien:int)
        (world-version (* (sb-alien:unsigned 64)))
        (agent-version (* (sb-alien:unsigned 64))))
      (sb-alien:define-alien-routine ("agent_view_clock_slot" %view-clock-slot) sb-alien:void
        (slot sb-alien:int)
        (sim-tick (* (sb-alien:unsigned 64)))
        (generation (* (sb-alien:unsigned 64))))
      (sb-alien:define-alien-routine ("agent_command_capability_actor_slot" %command-capability-actor-slot) sb-alien:int
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (text sb-alien:c-string)
        (affordance sb-alien:c-string)
        (target (sb-alien:unsigned 64))
        (token sb-alien:c-string))
      (sb-alien:define-alien-routine ("agent_echo_take_slot" %echo-take-slot) sb-alien:int
        (slot sb-alien:int)
        (dst (* char))
        (dst-len sb-alien:int)
        (token-len (* sb-alien:int))
        (kind (* sb-alien:int))
        (code (* sb-alien:int))
        (world-version (* (sb-alien:unsigned 64)))
        (agent-version (* (sb-alien:unsigned 64))))
      (setf *narrate-alien* t))
  (error ()
    (setf *narrate-alien* nil)))

(defun make-request (capability target)
  (on-heap
    (sb-alien:with-alien ((world (sb-alien:unsigned 64) 0)
                          (agent (sb-alien:unsigned 64) 0))
      (%view-versions-slot *think-slot* (sb-alien:addr world) (sb-alien:addr agent))
      (list :capability capability
            :target target
            :generation *seen*
            :world-version world
            :agent-version agent
            :resume-token (getf *sketch* :resume-token)
            :sketch-id (getf *sketch* :sketch-id)
            :cursor (cursor-name (sketch-cursor))
            :request-seq (incf *request-seq*)))))

(defun narrate-line (text request reject-reason)
  ;; A null c-string faults. An empty string is what the logger stores as NULL.
  (let ((sketch-id (or (and request (getf request :sketch-id))
                       (getf *sketch* :sketch-id)
                       ""))
        (cursor (cursor-name (or (and request (getf request :cursor))
                                 (sketch-cursor))))
        (token (or (and request (getf request :resume-token))
                   (getf *sketch* :resume-token)
                   ""))
        (seq (if request (getf request :request-seq) 0))
        (body (or text "")))
    (handler-case
        (if *narrate-alien*
            (%agent-log-narrate 1 body sketch-id cursor
                                (or (getf *sketch* :revision) 0) 1
                                token (or reject-reason "") ""
                                (or seq 0) (if request 1 0))
            (%agent-log 1 body))
      (error ()
        (ignore-errors (%agent-log 1 body))))))

(defun format-capability (request account)
  (sb-alien:with-alien ((tick (sb-alien:unsigned 64) 0)
                        (generation (sb-alien:unsigned 64) 0)
                        (world (sb-alien:unsigned 64) 0)
                        (agent (sb-alien:unsigned 64) 0))
    (%view-clock-slot *think-slot* (sb-alien:addr tick) (sb-alien:addr generation))
    (%view-versions-slot *think-slot* (sb-alien:addr world) (sb-alien:addr agent))
    (let ((tick tick)
          (world world)
          (agent agent)
          (ignored generation))
      (declare (ignore ignored))
      (format nil
            "(:capability-request :schema-version 1 :sim-tick ~D :seq ~D :agent-id ~D :world-version ~D :agent-version ~D :expiry ~D :affordance-id ~A :arguments (:target ~D) :preconditions () :constraints () :resume-token ~S :sketch-id ~S :cursor ~S)"
            tick
            (or (getf request :request-seq) 0)
            account
            world
            agent
            (+ tick 8)
            (getf request :capability)
            (getf request :target)
            (or (getf request :resume-token) "")
            (or (getf request :sketch-id) "")
            (or (getf request :cursor) "")))))

(defun send-capability (request account)
  (%command-capability-actor-slot *think-slot* account
                                  (format-capability request account)
                                  (getf request :capability)
                                  (getf request :target)
                                  (getf request :resume-token)))

(defun note-request (capability target)
  (setf *outstanding* (make-request capability target))
  (narrate-line
   (format nil "request ~A ~D gen ~D world ~D agent ~D token ~A"
           capability target
           (getf *outstanding* :generation)
           (getf *outstanding* :world-version)
           (getf *outstanding* :agent-version)
           (getf *outstanding* :resume-token))
   *outstanding* nil)
  *outstanding*)

(defun note-reject (reason new-source)
  (let ((token (if *outstanding*
                   (getf *outstanding* :resume-token)
                   (getf *sketch* :resume-token)))
        (req *outstanding*))
    (narrate-line
     (format nil "reject ~A token ~A rebound-to ~D"
             reason token (or new-source 0))
     req reason)
    (setf *outstanding* nil)))

(defun note-done ()
  (setf *outstanding* nil))

(defun drain-echoes (row)
  ;; A matching echo is one body's in-flight request. The cursor stays put.
  ;; A token matches at most one body. Any other token is ignored.
  (let ((buf (make-array 65 :element-type '(unsigned-byte 8) :initial-element 0)))
    (sb-alien:with-alien ((token-len sb-alien:int 0)
                          (kind sb-alien:int 0)
                          (code sb-alien:int 0)
                          (world (sb-alien:unsigned 64) 0)
                          (agent (sb-alien:unsigned 64) 0))
      (loop
        (setf token-len 0 kind 0 code 0 world 0 agent 0)
        (let ((n (sb-sys:with-pinned-objects (buf)
                   (%echo-take-slot *think-slot* (sb-sys:vector-sap buf) (length buf)
                               (sb-alien:addr token-len)
                               (sb-alien:addr kind)
                               (sb-alien:addr code)
                               (sb-alien:addr world)
                               (sb-alien:addr agent)))))
          (unless (= n 1)
            (return))
          (when (and (plusp token-len)
                     (<= token-len 64)
                     (or (= kind 1) (= kind 2)))
            (let ((echo (map 'string #'code-char (subseq buf 0 token-len))))
              (maphash
               (lambda (actor body)
                 (declare (ignore actor))
                 (let* ((out (harvest-body-outstanding body))
                        (want (and out (getf out :resume-token))))
                   (when (and (stringp want) (string= echo want))
                     (cond ((= kind 1)
                            (let ((ow (or (getf out :world-version) 0))
                                  (oa (or (getf out :agent-version) 0)))
                              (when (or (< world ow) (< agent oa))
                                nil)))
                           ((and (= kind 2) (= code 6))
                            nil)
                           (t
                            nil))
                     (return-from drain-echoes nil))))
               (harvest-row-bodies row)))))))))

(defun le-bytes (buf index nbytes)
  (let ((n 0))
    (dotimes (k nbytes n)
      (setf n (logior n (ash (aref buf (+ index k)) (* k 8)))))))

(defun le-s32 (buf index)
  (let ((n (le-bytes buf index 4)))
    (if (logbitp 31 n)
        (- n (ash 1 32))
        n)))

(defun chebyshev (x0 y0 x1 y1)
  (max (abs (- x0 x1)) (abs (- y0 y1))))

(defun object-at (index)
  (let ((base (* index 32)))
    (values (le-bytes *objs* base 8)
            (le-s32 *objs* (+ base 8))
            (le-s32 *objs* (+ base 12))
            (le-bytes *objs* (+ base 16) 4)
            (le-bytes *objs* (+ base 24) 8))))

(defun drive-cursor (log-idle sx sy carrying ccount deer-id deer-x deer-y hall-id hall-x hall-y)
  (let ((verb "idle")
        (id nil)
        (rc 0)
        (guard 0))
    ;; A pure cursor change falls through. At most one command.
    (loop
      (incf guard)
      (when (> guard 8)
        (setf verb "idle" rc 2)
        (return))
      (case (sketch-cursor)
        (locate-source
         (cond ((and (> carrying 0) (sketch-binding '?store))
                (setf (sketch-cursor) 'request-return))
               ((sketch-binding '?source)
                (setf (sketch-cursor) 'request-travel))
               (t
                (setf verb "idle" rc 2)
                (return))))
        (request-travel
         (cond ((null (sketch-binding '?source))
                (note-reject "target-invalidated" 0)
                (incf (getf *sketch* :retry-count))
                (setf (sketch-cursor) 'locate-source)
                (setf verb "idle" rc 2)
                (return))
               ((<= (chebyshev sx sy deer-x deer-y) 1)
                (note-done)
                (setf (sketch-cursor) 'acquire))
               (t
                (setf verb "move-to" id deer-id)
                (note-request "move-to" deer-id)
                (setf rc (send-capability *outstanding* *body-actor*))
                (when (= rc 2)
                  (note-reject "no-route" deer-id))
                (return))))
        (acquire
         (cond ((null (sketch-binding '?source))
                (note-reject "target-invalidated" 0)
                (incf (getf *sketch* :retry-count))
                (setf (sketch-cursor) 'locate-source)
                (setf verb "idle" rc 2)
                (return))
               ((> (chebyshev sx sy deer-x deer-y) 1)
                (setf (sketch-cursor) 'request-travel))
               (t
                (setf verb "harvest" id deer-id)
                (note-request "harvest" deer-id)
                (setf rc (send-capability *outstanding* *body-actor*))
                (cond ((= rc 0)
                       (note-done)
                       (setf (sketch-cursor) 'request-return))
                      ((= rc 4)
                       (note-reject "unknown" (or (sketch-binding '?source) 0))
                       (incf (getf *sketch* :retry-count))
                       (setf (sketch-cursor) 'locate-source)))
                (return))))
        (request-return
         (cond ((null (sketch-binding '?store))
                (when *outstanding*
                  (note-reject "target-invalidated" 0))
                (setf verb "idle" rc 2)
                (return))
               ((zerop carrying)
                (setf (sketch-cursor) 'locate-source))
               ((> (chebyshev sx sy hall-x hall-y) 1)
                (setf verb "move-to" id hall-id)
                (note-request "move-to" hall-id)
                (setf rc (send-capability *outstanding* *body-actor*))
                (when (= rc 2)
                  (note-reject "no-route" hall-id))
                (return))
               (t
                (note-done)
                (setf (sketch-cursor) 'deposit))))
        (deposit
         (cond ((or (zerop carrying) (zerop ccount))
                (setf (sketch-cursor) 'evaluate-goal)
                (setf verb "idle" rc (if (zerop carrying) 2 4))
                (return))
               ((null (sketch-binding '?store))
                (when *outstanding*
                  (note-reject "target-invalidated" 0))
                (setf verb "idle" rc 2)
                (return))
               ((> (chebyshev sx sy hall-x hall-y) 1)
                ;; No return: this think must issue the walk. The next
                ;; think does not run until the view generation changes.
                (setf (sketch-cursor) 'request-return))
               (t
                (setf verb "deposit" id (aref *cargo* 0))
                (note-request "deposit" (aref *cargo* 0))
                (setf rc (send-capability *outstanding* *body-actor*))
                (when (= rc 4)
                  (note-reject "unknown" (or (sketch-binding '?store) 0))
                  (incf (getf *sketch* :retry-count))
                  (setf (sketch-cursor) 'locate-source))
                (return))))
        (evaluate-goal
         (setf (sketch-cursor)
               (if (> carrying 0) 'request-return 'locate-source)))
        (t
         (setf verb "idle" rc 2)
         (return))))
    (cond (id
           (%agent-log 1 (format nil "~A ~D ~D ~D" verb rc id *body-actor*))
           t)
          (log-idle
           (%agent-log 1 (format nil "~A ~D" verb rc))
           nil)
          (t nil))))

(defun call-body (row actor sx sy carrying log-idle ccount
                  deer-id deer-x deer-y hall-id hall-x hall-y)
  (let* ((body (ensure-body row actor))
         (*sketch* (harvest-body-sketch body))
         (*outstanding* (harvest-body-outstanding body))
         (*request-seq* (harvest-body-request-seq body))
         (*body-actor* actor))
    (setf (sketch-binding '?source) deer-id)
    (setf (sketch-binding '?store) hall-id)
    (let ((sent (drive-cursor log-idle sx sy carrying ccount
                              deer-id deer-x deer-y hall-id hall-x hall-y)))
      (setf (harvest-body-sketch body) *sketch*
            (harvest-body-outstanding body) *outstanding*
            (harvest-body-request-seq body) *request-seq*)
      sent)))

(declaim (notinline lisp-int))
(defun lisp-int (value)
  ;; A separate call so an alien integer does not become the derived
  ;; type of the list or hash that stores the actor id.
  (declare (optimize (speed 0) (safety 1) (compilation-speed 3)))
  (the integer (+ (the integer value) 0)))

(defun read-admission (row)
  (let ((roster-n nil)
        (admission nil))
    (sb-alien:with-alien ((n sb-alien:int 0))
      (if (= 1 (%roster-count-slot *think-slot* (sb-alien:addr n)))
          (setf roster-n :bad)
          (setf roster-n (lisp-int n))))
    (when (eq roster-n :bad)
      (return-from read-admission :bad))
    (dotimes (i roster-n)
      (sb-alien:with-alien ((actor (sb-alien:unsigned 64) 0)
                            (object (sb-alien:unsigned 64) 0))
        (when (zerop (%roster-at-slot *think-slot* i
                                      (sb-alien:addr actor)
                                      (sb-alien:addr object)))
          (let ((id (lisp-int actor)))
            (ensure-body row id)
            (push id admission)))))
    (nreverse admission)))

(defun ready-bodies (admission)
  (let ((ready nil))
    (dolist (actor admission)
      (sb-alien:with-alien ((sx sb-alien:int 0)
                            (sy sb-alien:int 0)
                            (carrying sb-alien:int 0)
                            (agen (sb-alien:unsigned 32) 0))
        (when (zerop (%self-actor-slot *think-slot* actor
                                       (sb-alien:addr sx)
                                       (sb-alien:addr sy)
                                       (sb-alien:addr carrying)
                                       (sb-alien:addr agen)))
          (push (list actor (lisp-int sx) (lisp-int sy) (lisp-int carrying)) ready))))
    (nreverse ready)))

(defun scene-targets (count)
  (let ((deer-id nil)
        (deer-x 0)
        (deer-y 0)
        (hall-id nil)
        (hall-x 0)
        (hall-y 0))
    (dotimes (i count)
      (multiple-value-bind (id x y designation actor) (object-at i)
        (declare (ignore actor))
        (cond ((= designation 10)
               (setf deer-id id deer-x x deer-y y))
              ((= designation 20)
               (setf hall-id id hall-x x hall-y y)))))
    (values deer-id deer-x deer-y hall-id hall-x hall-y)))

(defun run-ready (row ready ccount deer-id deer-x deer-y hall-id hall-x hall-y)
  (let ((nready (length ready)))
    (if (= nready 1)
        (destructuring-bind (actor sx sy carrying) (first ready)
          (call-body row actor sx sy carrying t ccount
                     deer-id deer-x deer-y hall-id hall-x hall-y))
        (let ((start (mod (harvest-row-turn row) nready)))
          (loop for k below nready
                for idx = (mod (+ start k) nready)
                for entry = (nth idx ready)
                do (destructuring-bind (actor sx sy carrying) entry
                     (when (call-body row actor sx sy carrying nil ccount
                                      deer-id deer-x deer-y hall-id hall-x hall-y)
                       (setf (harvest-row-turn row) (mod (1+ idx) nready))
                       (return))))))))

(defun harvest-think (row)
  (sb-alien:with-alien ((w sb-alien:int 0)
                        (h sb-alien:int 0)
                        (gen (sb-alien:unsigned 32) 0)
                        (count sb-alien:int 0)
                        (ccount sb-alien:int 0))
    (setf gen *seen*)
    (let ((rc (sb-sys:with-pinned-objects (*grid*)
                (%map-copy-slot *think-slot* (sb-sys:vector-sap *grid*) (length *grid*)
                           (sb-alien:addr w) (sb-alien:addr h) (sb-alien:addr gen)))))
      (when (= rc 1)
        (return-from harvest-think nil))
      (setf *seen* (lisp-int gen)))
    (unless (apply-view *seen*)
      (return-from harvest-think nil))
    (let ((admission (read-admission row)))
      (when (or (eq admission :bad) (null admission))
        (%agent-log 1 "self-missing")
        (return-from harvest-think nil))
      (drop-gone row admission)
      (let ((ready (ready-bodies admission)))
        (drain-echoes row)
        (when (= 1 (sb-sys:with-pinned-objects (*objs*)
                    (%view-objects-slot *think-slot* (sb-sys:vector-sap *objs*) 128
                                   (sb-alien:addr count) (sb-alien:addr gen))))
          (return-from harvest-think nil))
        (sb-sys:with-pinned-objects (*cargo*)
          (%view-cargo-slot *think-slot* (sb-sys:vector-sap *cargo*) 8
                       (sb-alien:addr ccount) (sb-alien:addr gen)))
        (when (null ready)
          (return-from harvest-think nil))
        (multiple-value-bind (deer-id deer-x deer-y hall-id hall-x hall-y)
            (scene-targets (lisp-int count))
          (run-ready row ready (lisp-int ccount)
                     deer-id deer-x deer-y hall-id hall-x hall-y))))))

(defun harvest-dispatch ()
  ;; No registered row means this think does not send.
  (let ((row (find-row *think-slot* *think-caste*)))
    (unless row
      (return-from harvest-dispatch nil))
    (let ((*grid* (harvest-row-grid row))
          (*objs* (harvest-row-objs row))
          (*cargo* (harvest-row-cargo row))
          (*seen* (harvest-row-seen row))
          (*last-applied* (harvest-row-last-applied row)))
      (harvest-think row)
      (setf (harvest-row-seen row) *seen*
            (harvest-row-last-applied row) *last-applied*))))

(sb-alien:define-alien-routine ("agent_load_slot" %load-slot) sb-alien:int)
(sb-alien:define-alien-routine ("agent_load_caste" %load-caste) sb-alien:int)
(sb-alien:define-alien-routine ("agent_load_identity" %load-identity) sb-alien:int
  (dst (* char))
  (dst-len sb-alien:int))

(defun load-identity-string ()
  (sb-alien:with-alien ((buf (array char 64)))
    (setf (sb-alien:deref buf 0) 0)
    (if (zerop (%load-identity (sb-alien:cast buf (* char)) 64))
        (copy-seq (sb-alien:cast buf sb-alien:c-string))
        "")))

SCRIPT-BODY|#
(let ((slot (%load-slot))
      (caste (%load-caste))
      (identity (load-identity-string)))
  (ensure-row slot identity caste))
(setf *agent-think* #'harvest-dispatch)
(setf *slot-clear* #'clear-slot)
