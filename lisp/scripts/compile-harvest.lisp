;;;; Compile the HARVEST-BODY block of harvest.lisp. Run with the project
;;;; SBCL, outside the worker. make harvest-fasl is the entry point.
(defpackage #:agent-lisp
  (:use #:cl))
(in-package #:agent-lisp)

(defvar *think-slot* 0)
(defvar *think-caste* 0)
(defvar *agent-think* nil)
(defvar *slot-clear* nil)

(let* ((src #p"lisp/scripts/harvest.lisp")
       (text (with-open-file (in src)
               (let ((s (make-string (file-length in))))
                 (read-sequence s in)
                 s)))
       (open (concatenate 'string "#|" "HARVEST-BODY"))
       (close (concatenate 'string "HARVEST-BODY" "|#"))
       (mark (search open text))
       (stop (search close text :start2 (or mark 0)))
       (body-path #p"/tmp/harvest-body.lisp"))
  (unless (and mark stop)
    (error "harvest body markers were not found"))
  (unwind-protect
       (progn
         (with-open-file (out body-path :direction :output :if-exists :supersede)
           (write-string "(in-package #:agent-lisp)" out)
           (terpri out)
           (write-string (subseq text (+ mark (length open)) stop) out))
         (multiple-value-bind (fasl warnings failure)
             (compile-file body-path
                           :output-file #p"lisp/scripts/harvest.fasl"
                           :verbose nil :print nil)
           (declare (ignore warnings))
           (format t "fasl ~A failure ~A~%" fasl failure)
           (unless (and fasl (not failure))
             (sb-ext:exit :code 1))))
    (when (probe-file body-path)
      (delete-file body-path))))
