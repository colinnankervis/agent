;;;; Deer and hall. One command per actor per generation. Every admitted
;;;; body is visited, up to the spawn cap. A send that does not stage
;;;; does not hold that body. Designations 51 and 20 are the ruleset6
;;;; names for this scene. Goals come from find-nearest at this body's
;;;; cell. The C layer uses the belief map when the connection has one.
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
(defvar *body-object* 0)
(defvar *last-verb* nil)
(defvar *last-target* nil)
(defvar *last-cursor* nil)
(defvar *last-rc* nil)
(defvar *last-reason* "")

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
(defvar *echo-body* nil)
(defvar *request-seq* 0)
(defvar *narrate-alien* nil)

;; A second load of this file must not drop rows that are already thinking.
(defvar *rows* (make-hash-table :test 'equal))

(defstruct harvest-body
  actor
  object
  sketch
  outstanding
  request-seq
  last-verb
  last-target
  last-cursor
  last-rc
  last-reason
  grid
  objs
  cargo
  seen
  echo-code)

(defstruct harvest-row
  slot
  caste
  identity
  last-applied
  roster-empty
  bodies)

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
               :last-applied nil
               :bodies (make-hash-table :test 'eql))))))

(defun ensure-body (row actor)
  (or (gethash actor (harvest-row-bodies row))
      (on-heap
        (setf (gethash actor (harvest-row-bodies row))
              (make-harvest-body :actor actor
                                 :sketch (fresh-sketch)
                                 :outstanding nil
                                 :request-seq 0
                                 :grid (make-array 100 :element-type '(unsigned-byte 8)
                                                   :initial-element 0)
                                 :objs (make-array (* 128 32) :element-type '(unsigned-byte 8)
                                                   :initial-element 0)
                                 :cargo (make-array 8 :element-type '(unsigned-byte 64)
                                                    :initial-element 0)
                                 :seen 0)))))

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
        (%agent-log-error "request-full")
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
        (have-request-seq sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (have-actor sb-alien:int)
        (entity-id (sb-alien:unsigned 64))
        (have-entity sb-alien:int))
      (sb-alien:define-alien-routine ("agent_log_error" %agent-log-error) sb-alien:int
        (text sb-alien:c-string))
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
      (sb-alien:define-alien-routine ("agent_map_copy_actor_slot" %map-copy-actor-slot) sb-alien:int
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (dst (* sb-alien:unsigned-char))
        (dst-len sb-alien:int)
        (width (* sb-alien:int))
        (height (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_view_objects_actor_slot" %view-objects-actor-slot) sb-alien:int
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (dst (* sb-alien:unsigned-char))
        (cap sb-alien:int)
        (count (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_view_cargo_actor_slot" %view-cargo-actor-slot) sb-alien:int
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (object-ids (* (sb-alien:unsigned 64)))
        (cap sb-alien:int)
        (count (* sb-alien:int))
        (generation (* (sb-alien:unsigned 32))))
      (sb-alien:define-alien-routine ("agent_view_versions_actor_slot" %view-versions-actor-slot) sb-alien:void
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (world-version (* (sb-alien:unsigned 64)))
        (agent-version (* (sb-alien:unsigned 64))))
      (sb-alien:define-alien-routine ("agent_view_clock_actor_slot" %view-clock-actor-slot) sb-alien:void
        (slot sb-alien:int)
        (actor-id (sb-alien:unsigned 64))
        (sim-tick (* (sb-alien:unsigned 64)))
        (generation (* (sb-alien:unsigned 64))))
      (sb-alien:define-alien-routine ("agent_command_flush_slot" %command-flush-slot) sb-alien:int
        (slot sb-alien:int))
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
      (sb-alien:define-alien-routine ("agent_find_nearest_slot" %find-nearest-slot) sb-alien:int
        (slot sb-alien:int)
        (designation (sb-alien:unsigned 32))
        (from-x sb-alien:int)
        (from-y sb-alien:int)
        (required (sb-alien:unsigned 32))
        (object-id (* (sb-alien:unsigned 64)))
        (x (* sb-alien:int))
        (y (* sb-alien:int)))
      (sb-alien:define-alien-routine ("agent_find_open_slot" %find-open-slot) sb-alien:int
        (slot sb-alien:int)
        (designation (sb-alien:unsigned 32))
        (from-x sb-alien:int)
        (from-y sb-alien:int)
        (object-id (* (sb-alien:unsigned 64)))
        (x (* sb-alien:int))
        (y (* sb-alien:int)))
      (setf *narrate-alien* t))
  (error ()
    (setf *narrate-alien* nil)))

(defun make-request (capability target)
  (on-heap
    (sb-alien:with-alien ((world (sb-alien:unsigned 64) 0)
                          (agent (sb-alien:unsigned 64) 0))
      (%view-versions-actor-slot *think-slot* *body-actor*
                                (sb-alien:addr world) (sb-alien:addr agent))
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
  ;; The mind and the body are columns. The text does not carry the unit id.
  (let ((sketch-id (or (and request (getf request :sketch-id))
                       (getf *sketch* :sketch-id)
                       ""))
        (cursor (cursor-name (or (and request (getf request :cursor))
                                 (sketch-cursor))))
        (token (or (and request (getf request :resume-token))
                   (getf *sketch* :resume-token)
                   ""))
        (affordance (or (and request (getf request :capability)) ""))
        (seq (if request (getf request :request-seq) 0))
        (body (or text "")))
    (handler-case
        (if *narrate-alien*
            (%agent-log-narrate 1 body sketch-id cursor
                                (or (getf *sketch* :revision) 0) 1
                                token (or reject-reason "") affordance
                                (or seq 0) (if request 1 0)
                                *body-actor* (if (plusp *body-actor*) 1 0)
                                *body-object* (if (plusp *body-object*) 1 0))
            (%agent-log 1 body))
      (error ()
        (ignore-errors (%agent-log 1 body))))))

(defun format-capability (request account)
  (sb-alien:with-alien ((tick (sb-alien:unsigned 64) 0)
                        (generation (sb-alien:unsigned 64) 0)
                        (world (sb-alien:unsigned 64) 0)
                        (agent (sb-alien:unsigned 64) 0))
    (%view-clock-actor-slot *think-slot* *body-actor*
                            (sb-alien:addr tick) (sb-alien:addr generation))
    (%view-versions-actor-slot *think-slot* *body-actor*
                               (sb-alien:addr world) (sb-alien:addr agent))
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
            ;; A busy second runs about a dozen sim ticks after this
            ;; stamp. The request has to still be inside that burst.
            (+ tick 24)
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
  *outstanding*)

(defun note-reject (reason new-source)
  (declare (ignore reason new-source))
  (setf *outstanding* nil))

(defun success-row (verb rc)
  (and (member verb '("harvest" "deposit") :test #'string=)
       (eql rc 0)))

(defun note-decision (verb rc target reason)
  ;; One row when the tuple changes. A second harvest or deposit of the
  ;; same body still writes: the meat id is a new world result.
  (let* ((cursor (sketch-cursor))
         (reason (or reason ""))
         (same (and (equal verb *last-verb*)
                    (eql rc *last-rc*)
                    (eql target *last-target*)
                    (equal cursor *last-cursor*)
                    (equal reason *last-reason*))))
    (setf *last-verb* verb
          *last-rc* rc
          *last-target* target
          *last-cursor* cursor
          *last-reason* reason)
    (when (and same (not (success-row verb rc)))
      (return-from note-decision nil))
    ;; The echo that freed this body is recorded on the next
    ;; harvest or deposit send. The remainder lands in comment.
    (let ((echo (and (success-row verb rc)
                     target
                     *echo-body*
                     (harvest-body-echo-code *echo-body*))))
      (when echo
        (setf (harvest-body-echo-code *echo-body*) nil))
      (narrate-line (cond ((and target echo)
                           (format nil "~A ~D ~D echo ~D" verb rc target echo))
                          (target
                           (format nil "~A ~D ~D" verb rc target))
                          (t
                           (format nil "~A ~D" verb rc)))
                    *outstanding*
                    (if (string= reason "") nil reason)))))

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
              (block matched
                (maphash
                 (lambda (actor body)
                   (declare (ignore actor))
                   (let* ((out (harvest-body-outstanding body))
                          (want (and out (getf out :resume-token))))
                     (when (and (stringp want) (string= echo want))
                       ;; A RESULT older than the request is ignored.
                       ;; Any other echo frees that actor to send again.
                       (let* ((ow (or (getf out :world-version) 0))
                              (oa (or (getf out :agent-version) 0))
                              (stale (and (= kind 1)
                                          (or (< world ow) (< agent oa)))))
                         (unless stale
                           ;; A result frees the body to send again.
                           ;; It does not add or remove a remembered object.
                           (setf (harvest-body-echo-code body) code)
                           (setf (harvest-body-outstanding body) nil)))
                       (return-from matched nil))))
                 (harvest-row-bodies row))))))))))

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
  (declare (ignore log-idle))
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
               ((> carrying 0)
                (setf verb "idle" rc 2)
                (return))
               ((sketch-binding '?source)
                (setf (sketch-cursor) 'request-travel))
               (t
                (setf verb "idle" rc 2)
                (return))))
        (request-travel
         (cond ((null (sketch-binding '?source))
                (note-decision "reject" 2 nil "target-invalidated")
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
                ;; 0 is staged and waits for its echo. 1 is already in
                ;; range, so this think continues into the verb.
                (note-decision "move-to" rc id (if (= rc 2) "no-route" nil))
                (cond ((= rc 1)
                       (note-done)
                       (setf (sketch-cursor) 'acquire))
                      (t
                       (cond ((= rc 2)
                              (note-reject "no-route" deer-id))
                             ((/= rc 0)
                              (note-done)))
                       (return))))))
        (acquire
         (cond ((null (sketch-binding '?source))
                (note-decision "reject" 2 nil "target-invalidated")
                (note-reject "target-invalidated" 0)
                (incf (getf *sketch* :retry-count))
                (setf (sketch-cursor) 'locate-source)
                (setf verb "idle" rc 2)
                (return))
               (t
                (setf verb "harvest" id deer-id)
                (note-request "harvest" deer-id)
                (setf rc (send-capability *outstanding* *body-actor*))
                (note-decision "harvest" rc id (if (= rc 4) "unknown" nil))
                (cond ((= rc 0)
                       (setf (sketch-cursor) 'request-return))
                      ((= rc 4)
                       (note-reject "unknown" (or (sketch-binding '?source) 0))
                       (incf (getf *sketch* :retry-count))
                       (setf (sketch-cursor) 'locate-source))
                      (t
                       (note-done)))
                (return))))
        (request-return
         ;; Empty pack first. The harvest echo can arrive before the
         ;; meat, and a hall with no remembered pack is not a store.
         ;; Either case used to reject and stay on this cursor.
         (cond ((zerop carrying)
                (setf (sketch-cursor) 'locate-source))
               ((null (sketch-binding '?store))
                (setf (sketch-cursor) 'locate-source))
               ((> (chebyshev sx sy hall-x hall-y) 1)
                (setf verb "move-to" id hall-id)
                (note-request "move-to" hall-id)
                (setf rc (send-capability *outstanding* *body-actor*))
                (note-decision "move-to" rc id (if (= rc 2) "no-route" nil))
                (cond ((= rc 1)
                       (note-done)
                       (setf (sketch-cursor) 'deposit))
                      (t
                       (cond ((= rc 2)
                              (note-reject "no-route" hall-id))
                             ((/= rc 0)
                              (note-done)))
                       (return))))
               (t
                (note-done)
                (setf (sketch-cursor) 'deposit))))
        (deposit
         (cond ((or (zerop carrying) (zerop ccount))
                (setf (sketch-cursor) 'evaluate-goal)
                (setf verb "idle" rc (if (zerop carrying) 2 4))
                (return))
               ((null (sketch-binding '?store))
                (note-decision "reject" 2 nil "target-invalidated")
                (note-reject "target-invalidated" 0)
                (setf verb "idle" rc 2)
                (return))
               (t
                (setf verb "deposit" id (aref *cargo* 0))
                (note-request "deposit" (aref *cargo* 0))
                (setf rc (send-capability *outstanding* *body-actor*))
                (note-decision "deposit" rc id (if (= rc 4) "unknown" nil))
                (cond ((= rc 4)
                       (note-reject "unknown" (or (sketch-binding '?store) 0))
                       (incf (getf *sketch* :retry-count))
                       (setf (sketch-cursor) 'locate-source))
                      ((/= rc 0)
                       (note-done)))
                (return))))
        (evaluate-goal
         (setf (sketch-cursor)
               (if (> carrying 0) 'request-return 'locate-source)))
        (t
         (setf verb "idle" rc 2)
         (return))))
    (if id t nil)))

(defun call-body (row actor sx sy carrying log-idle ccount
                  deer-id deer-x deer-y hall-id hall-x hall-y)
  (let* ((body (ensure-body row actor))
         (*sketch* (harvest-body-sketch body))
         (*outstanding* (harvest-body-outstanding body))
         (*request-seq* (harvest-body-request-seq body))
         (*last-verb* (harvest-body-last-verb body))
         (*last-target* (harvest-body-last-target body))
         (*last-cursor* (harvest-body-last-cursor body))
         (*last-rc* (harvest-body-last-rc body))
         (*last-reason* (or (harvest-body-last-reason body) ""))
         (*body-object* (or (harvest-body-object body) 0))
         (*body-actor* actor)
         (*echo-body* body))
    (setf (sketch-binding '?source) deer-id)
    (setf (sketch-binding '?store) hall-id)
    (let ((sent (drive-cursor log-idle sx sy carrying ccount
                              deer-id deer-x deer-y hall-id hall-x hall-y)))
      (setf (harvest-body-sketch body) *sketch*
            (harvest-body-outstanding body) *outstanding*
            (harvest-body-request-seq body) *request-seq*
            (harvest-body-last-verb body) *last-verb*
            (harvest-body-last-target body) *last-target*
            (harvest-body-last-cursor body) *last-cursor*
            (harvest-body-last-rc body) *last-rc*
            (harvest-body-last-reason body) *last-reason*)
      sent)))

(declaim (notinline lisp-int))
(defun lisp-int (value)
  ;; A separate call so an alien integer does not become the derived
  ;; type of the list or hash that stores the actor id.
  (declare (optimize (speed 0) (safety 1) (compilation-speed 3)))
  (the integer (+ (the integer value) 0)))

(defconstant +spawn-cap+ 16
  "PROTO_ACTOR_CAP. spawnunit of this caste returns full past this.")

(defun read-admission (row)
  ;; Slots are stable. A hole returns 1 and is not a living body.
  (let ((admission nil))
    (dotimes (i +spawn-cap+)
      (sb-alien:with-alien ((actor (sb-alien:unsigned 64) 0)
                            (object (sb-alien:unsigned 64) 0))
        (when (zerop (%roster-at-slot *think-slot* i
                                      (sb-alien:addr actor)
                                      (sb-alien:addr object)))
          (let ((id (lisp-int actor))
                (obj (lisp-int object)))
            (setf (harvest-body-object (ensure-body row id)) obj)
            (push id admission)))))
    (nreverse admission)))

(defun actor-at (count actor)
  (let ((sx nil)
        (sy nil))
    (dotimes (i count)
      (multiple-value-bind (id x y designation act) (object-at i)
        (declare (ignore id designation))
        (when (eql act actor)
          (setf sx x sy y))))
    (values sx sy)))

(defun nearest-goal (designation x y required)
  (sb-alien:with-alien ((id (sb-alien:unsigned 64) 0)
                        (tx sb-alien:int 0)
                        (ty sb-alien:int 0))
    (if (zerop (%find-nearest-slot *think-slot* designation x y required
                                   (sb-alien:addr id)
                                   (sb-alien:addr tx)
                                   (sb-alien:addr ty)))
        (values (lisp-int id) (lisp-int tx) (lisp-int ty))
        (values nil 0 0))))

(defun nearest-open (designation x y)
  (sb-alien:with-alien ((id (sb-alien:unsigned 64) 0)
                        (tx sb-alien:int 0)
                        (ty sb-alien:int 0))
    (if (zerop (%find-open-slot *think-slot* designation x y
                                (sb-alien:addr id)
                                (sb-alien:addr tx)
                                (sb-alien:addr ty)))
        (values (lisp-int id) (lisp-int tx) (lisp-int ty))
        (values nil 0 0))))

(defun think-body (row actor)
  (let* ((body (ensure-body row actor))
         (*grid* (harvest-body-grid body))
         (*objs* (harvest-body-objs body))
         (*cargo* (harvest-body-cargo body))
         (*seen* (harvest-body-seen body)))
    (unwind-protect
        (sb-alien:with-alien ((w sb-alien:int 0)
                              (h sb-alien:int 0)
                              (gen (sb-alien:unsigned 32) 0)
                              (count sb-alien:int 0)
                              (ccount sb-alien:int 0))
          ;; An in-flight command leaves the saved generation unread.
          ;; The echo is drained before this think. The next think
          ;; still sees the arrival picture and can harvest.
          (when (harvest-body-outstanding body)
            (return-from think-body nil))
          (setf gen *seen*)
          (let ((rc (sb-sys:with-pinned-objects (*grid*)
                      (%map-copy-actor-slot *think-slot* actor
                                            (sb-sys:vector-sap *grid*) (length *grid*)
                                            (sb-alien:addr w) (sb-alien:addr h)
                                            (sb-alien:addr gen)))))
            (when (= rc 1)
              (return-from think-body nil))
            (setf *seen* (lisp-int gen)))
          (unless (apply-view *seen*)
            (return-from think-body nil))
          (when (= 1 (sb-sys:with-pinned-objects (*objs*)
                      (%view-objects-actor-slot *think-slot* actor
                                                (sb-sys:vector-sap *objs*) 128
                                                (sb-alien:addr count)
                                                (sb-alien:addr gen))))
            (return-from think-body nil))
          (sb-sys:with-pinned-objects (*cargo*)
            (%view-cargo-actor-slot *think-slot* actor
                                    (sb-sys:vector-sap *cargo*) 8
                                    (sb-alien:addr ccount)
                                    (sb-alien:addr gen)))
          (multiple-value-bind (sx sy) (actor-at (lisp-int count) actor)
            (when (null sx)
              (return-from think-body nil))
            (multiple-value-bind (deer-id deer-x deer-y) (nearest-goal 51 sx sy 0)
              (multiple-value-bind (hall-id hall-x hall-y)
                  (nearest-open 20 sx sy)
                (call-body row actor sx sy (lisp-int ccount) nil (lisp-int ccount)
                           deer-id deer-x deer-y hall-id hall-x hall-y)))))
      (setf (harvest-body-seen body) *seen*))))

(defun harvest-think (row)
  (let ((admission (read-admission row)))
    (when (null admission)
      (unless (harvest-row-roster-empty row)
        (setf (harvest-row-roster-empty row) t)
        (if *narrate-alien*
            (%agent-log-error "self-missing")
            (%agent-log 1 "self-missing")))
      (return-from harvest-think nil))
    (setf (harvest-row-roster-empty row) nil)
    (drop-gone row admission)
    (drain-echoes row)
    (dolist (actor admission)
      (think-body row actor))))

(defun harvest-dispatch ()
  ;; No registered row means this think stages nothing. Flush still
  ;; runs so a staged command cannot sit across thinks.
  (let ((row (find-row *think-slot* *think-caste*)))
    (when row
      (let ((*last-applied* (harvest-row-last-applied row)))
        (harvest-think row)
        (setf (harvest-row-last-applied row) *last-applied*))))
  (%command-flush-slot *think-slot*))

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

(defun desire-octets (ptr len)
  (let ((out (make-string len)))
    (dotimes (i len out)
      (setf (char out i)
            (code-char (if (sb-alien:null-alien ptr)
                           0
                           (sb-alien:deref ptr i)))))))

(defun desire-symbols (n lens ptrs)
  (let (out)
    (dotimes (i n)
      (push (desire-octets (sb-alien:deref ptrs i) (sb-alien:deref lens i)) out))
    (nreverse out)))

(sb-alien:define-alien-callable agent-desire-cb sb-alien:void
    ((token (* (sb-alien:unsigned 8)))
     (token-len (sb-alien:unsigned 16))
     (goal (* (sb-alien:unsigned 8)))
     (goal-len (sb-alien:unsigned 16))
     (n (sb-alien:unsigned 16))
     (lens (* (sb-alien:unsigned 16)))
     (ptrs (* (* (sb-alien:unsigned 8))))
     (compulsion (sb-alien:unsigned 8)))
  (when (fboundp 'agent-desire)
    (agent-desire (desire-octets token token-len)
                  (desire-octets goal goal-len)
                  (if (zerop n)
                      nil
                      (desire-symbols n lens ptrs))
                  compulsion)))

(sb-alien:define-alien-routine ("agent_desire_bind" %desire-bind) sb-alien:int
  (fn sb-alien:system-area-pointer))

(%desire-bind (sb-alien:alien-sap
               (sb-alien:alien-callable-function 'agent-desire-cb)))

(sb-alien:define-alien-callable agent-inspect-request-cb sb-alien:void
    ((actor-id (sb-alien:unsigned 64))
     (from-account (sb-alien:unsigned 64))
     (kind (sb-alien:unsigned 8))
     (token (* (sb-alien:unsigned 8)))
     (token-len (sb-alien:unsigned 16)))
  (when (fboundp 'agent-inspect-request)
    (agent-inspect-request actor-id from-account kind
                           (desire-octets token token-len))))

(sb-alien:define-alien-routine ("agent_inspect_request_bind" %inspect-request-bind)
    sb-alien:int
  (fn sb-alien:system-area-pointer))

(%inspect-request-bind
 (sb-alien:alien-sap
  (sb-alien:alien-callable-function 'agent-inspect-request-cb)))

(sb-alien:define-alien-routine ("agent_inspect_slot" %inspect-slot) sb-alien:int
  (slot sb-alien:int)
  (actor-id (sb-alien:unsigned 64))
  (to-account (sb-alien:unsigned 64))
  (kind sb-alien:int)
  (token (* (sb-alien:unsigned 8)))
  (token-len (sb-alien:unsigned 32))
  (body (* (sb-alien:unsigned 8)))
  (body-len (sb-alien:unsigned 32)))

SCRIPT-BODY|#
(defun desire-log-text (text)
  (map 'string
       (lambda (ch)
         (let ((code (char-code ch)))
           (if (or (< code 32) (> code 126)) #\. ch)))
       (or text "")))

(defun agent-desire (token goal constraints compulsion)
  (%agent-log 1
              (format nil "desire ~A goal ~A constraints ~A compulsion ~D"
                      (desire-log-text token)
                      (desire-log-text goal)
                      (desire-log-text
                       (format nil "~{~A~^ ~}"
                               (mapcar #'desire-log-text constraints)))
                      compulsion)))

(sb-alien:define-alien-routine ("agent_inspect" %inspect) sb-alien:int
  (actor-id (sb-alien:unsigned 64))
  (to-account (sb-alien:unsigned 64))
  (kind sb-alien:int)
  (token (* (sb-alien:unsigned 8)))
  (token-len (sb-alien:unsigned 32))
  (body (* (sb-alien:unsigned 8)))
  (body-len (sb-alien:unsigned 32)))

(defun agent-inspect-request (actor-id from-account kind token)
  (let ((sentence (cond ((= kind 0) "harvesting")
                        ((= kind 1) "no doctrine")
                        ((= kind 2) "no lineage")
                        ((= kind 3) "carrying")
                        (t nil))))
    (when (and sentence token)
      (let ((token-n (length token))
            (body-n (length sentence)))
        (sb-alien:with-alien ((tok (array (sb-alien:unsigned 8) 64))
                              (text (array (sb-alien:unsigned 8) 16)))
          (dotimes (i token-n)
            (setf (sb-alien:deref tok i) (char-code (char token i))))
          (dotimes (i body-n)
            (setf (sb-alien:deref text i) (char-code (char sentence i))))
          (%inspect actor-id from-account kind
                    (sb-alien:cast tok (* (sb-alien:unsigned 8))) token-n
                    (sb-alien:cast text (* (sb-alien:unsigned 8))) body-n))))))
(let ((slot (%load-slot))
      (caste (%load-caste))
      (identity (load-identity-string)))
  (ensure-row slot identity caste))
(setf *agent-think* #'harvest-dispatch)
(setf *slot-clear* #'clear-slot)
