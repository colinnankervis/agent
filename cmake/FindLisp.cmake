# Linkable SBCL produced by scripts/build-sbcl-runtime.sh.
# This is not the distro /usr/bin/sbcl. The core and sbcl.o must come
# from the same build, or initialize_lisp will reject the image.

set(MYPROJECT_SBCL_PREFIX "${CMAKE_SOURCE_DIR}/.local/sbcl"
    CACHE PATH "Prefix of the SBCL built with --with-sb-linkable-runtime")

set(MYPROJECT_SBCL "${MYPROJECT_SBCL_PREFIX}/bin/sbcl")
set(MYPROJECT_SBCL_HOME "${MYPROJECT_SBCL_PREFIX}/lib/sbcl")
set(MYPROJECT_SBCL_OBJECT "${MYPROJECT_SBCL_PREFIX}/lib/sbcl.o")

if(NOT EXISTS "${MYPROJECT_SBCL}" OR NOT EXISTS "${MYPROJECT_SBCL_OBJECT}")
    message(FATAL_ERROR
        "Linkable SBCL runtime not found under ${MYPROJECT_SBCL_PREFIX}.\n"
        "From the repo root, run:  ./scripts/build-sbcl-runtime.sh")
endif()

find_program(MYPROJECT_OBJCOPY objcopy REQUIRED)
