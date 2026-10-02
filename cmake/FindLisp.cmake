# Linkable SBCL produced by scripts/build-sbcl-runtime.sh.
# This is not the distro /usr/bin/sbcl. The core and sbcl.o must come
# from the same build, or initialize_lisp will reject the image.

set(AGENT_SBCL_PREFIX "${CMAKE_SOURCE_DIR}/.local/sbcl"
    CACHE PATH "Prefix of the SBCL built with --with-sb-linkable-runtime")

set(AGENT_SBCL "${AGENT_SBCL_PREFIX}/bin/sbcl")
set(AGENT_SBCL_HOME "${AGENT_SBCL_PREFIX}/lib/sbcl")
set(AGENT_SBCL_OBJECT "${AGENT_SBCL_PREFIX}/lib/sbcl.o")

if(NOT EXISTS "${AGENT_SBCL}" OR NOT EXISTS "${AGENT_SBCL_OBJECT}")
    message(FATAL_ERROR
        "Linkable SBCL runtime not found under ${AGENT_SBCL_PREFIX}.\n"
        "From the repo root, run:  ./scripts/build-sbcl-runtime.sh")
endif()

find_program(AGENT_OBJCOPY objcopy REQUIRED)
