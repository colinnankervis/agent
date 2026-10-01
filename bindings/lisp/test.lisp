#!/usr/bin/sbcl --script

;; Load Quicklisp + CFFI (self-contained)
(unless (find-package :quicklisp)
  (load (merge-pathnames "quicklisp/setup.lisp" (user-homedir-pathname))
        :if-does-not-exist nil)
  (when (not (find-package :quicklisp))
    (load "https://beta.quicklisp.org/quicklisp.lisp")
    (funcall (read-from-string "quicklisp-quickstart:install"))
    (funcall (read-from-string "ql:add-to-init-file")))
  (load (merge-pathnames "quicklisp/setup.lisp" (user-homedir-pathname))))

(unless (find-package :cffi)
  (funcall (read-from-string "ql:quickload") :cffi))

(import '(cffi:define-foreign-library
          cffi:use-foreign-library
          cffi:defcfun
          cffi:*foreign-library-directories*))

(push (merge-pathnames #p"bindings/lisp/" (uiop:getcwd))
      *foreign-library-directories*)

(define-foreign-library libmyproject
  (:unix "libmyproject_c.so")
  (t     "libmyproject_c.so"))

(use-foreign-library libmyproject)

;; THIS IS THE MAGIC LINE — use string + symbol form
(defcfun ("myproject_add" myproject_add) :int (a :int) (b :int))
(defcfun ("myproject_mul" myproject_mul) :int (a :int) (b :int))

(format t "~%Lisp to C via CFFI:~%")
(format t "   10 + 20 = ~D~%" (myproject_add 10 20))
(format t "   6  x  7 = ~D~%~%" (myproject_mul 6 7))
(format t "Lisp integration: 100% SUCCESS~%")
