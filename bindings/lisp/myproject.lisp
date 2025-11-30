(pushnew (uiop:getcwd) cffi:*foreign-library-directories*)
(cffi:define-foreign-library libmyproject
  (:darwin "bin/libmyproject_c.dylib")
  (:unix "bin/libmyproject_c.so")
  (:windows "bin/myproject_c.dll"))
(cffi:use-foreign-library libmyproject)

(cffi:defcfun ("my_add" my-add) :int
  (a :int)
  (b :int))
