;;;; Compile one script body with the project SBCL, outside the worker.
;;;; make fasl SCRIPT=<name> is the entry point. The source is
;;;; lisp/scripts/<name>.lisp. The region between the SCRIPT-BODY
;;;; markers is compiled to lisp/scripts/<name>.fasl. The loader and
;;;; the per-load tail stay in the source and are not in the fasl.
(defpackage #:agent-lisp
  (:use #:cl)
  (:export #:compile-script))
(in-package #:agent-lisp)

;; The worker image defines these. This process has not loaded the
;; core, so the names have to be specials before compile-file.
(defvar *think-slot* 0)
(defvar *think-caste* 0)
(defvar *agent-think* nil)
(defvar *slot-clear* nil)

(defun script-name-ok (name)
  (and (stringp name)
       (plusp (length name))
       (<= (length name) 31)
       (let ((c (char name 0)))
         (or (char<= #\A c #\Z) (char<= #\a c #\z)))
       (every (lambda (c)
                (or (char<= #\A c #\Z)
                    (char<= #\a c #\z)
                    (char<= #\0 c #\9)
                    (char= c #\_)
                    (char= c #\-)))
              (subseq name 1))))

(defun compile-script (name)
  (unless (script-name-ok name)
    (error "script name must be a selector, got ~S" name))
  (let* ((src (make-pathname :directory '(:relative "lisp" "scripts")
                             :name name
                             :type "lisp"))
         (text (with-open-file (in src)
                 (let ((s (make-string (file-length in))))
                   (read-sequence s in)
                   s)))
         (open (concatenate 'string "#|" "SCRIPT-BODY"))
         (close (concatenate 'string "SCRIPT-BODY" "|#"))
         (mark (search open text))
         (stop (and mark (search close text :start2 (+ mark (length open)))))
         (body-path (pathname (format nil "/tmp/~A-script-body.lisp" name)))
         (fasl-path (make-pathname :type "fasl" :defaults src)))
    (unless (and mark stop)
      (error "script body markers were not found in ~A" src))
    (unwind-protect
         (progn
           (with-open-file (out body-path :direction :output :if-exists :supersede)
             (write-string "(in-package #:agent-lisp)" out)
             (terpri out)
             (write-string (subseq text (+ mark (length open)) stop) out))
           (multiple-value-bind (fasl warnings failure)
               (compile-file body-path
                             :output-file fasl-path
                             :verbose nil :print nil)
             (declare (ignore warnings))
             (format t "fasl ~A failure ~A~%" fasl failure)
             (unless (and fasl (not failure))
               (sb-ext:exit :code 1))))
      (when (probe-file body-path)
        (delete-file body-path)))))
