cmake_minimum_required(VERSION 3.24)
project(MyProject LANGUAGES C CXX)

# ------------------------------------------------------------------
# 1. INSTALL PREFIX — local by default, overridable with --prefix
# ------------------------------------------------------------------
if(NOT CMAKE_INSTALL_PREFIX OR CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_BINARY_DIR}/install" CACHE PATH "Install path prefix" FORCE)
endif()
include(GNUInstallDirs)

# ------------------------------------------------------------------
# Global build settings
# ------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ------------------------------------------------------------------
# Lisp plane. lisp_plane_host is the supervisor: it does not link SBCL.
# It spawns lisp_worker processes and talks to them through shared-memory
# rings. Each worker embeds one image. See include/lisp_plane.h.
# ------------------------------------------------------------------
include(cmake/FindLisp.cmake)
find_package(Threads REQUIRED)

set(MYPROJECT_LISP_CORE "${CMAKE_BINARY_DIR}/bin/myproject.core")
set(MYPROJECT_SBCL_NOMAIN "${CMAKE_BINARY_DIR}/sbcl-nomain.o")

add_custom_command(
    OUTPUT "${MYPROJECT_LISP_CORE}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/bin"
    COMMAND ${CMAKE_COMMAND} -E env
            "SBCL_HOME=${MYPROJECT_SBCL_HOME}"
            "${MYPROJECT_SBCL}"
            --noinform
            --disable-debugger
            --no-userinit
            --no-sysinit
            --load "${CMAKE_SOURCE_DIR}/src/lisp/image.lisp"
            --eval "(myproject-lisp:save-image \"${MYPROJECT_LISP_CORE}\")"
    DEPENDS
        "${CMAKE_SOURCE_DIR}/src/lisp/image.lisp"
        "${MYPROJECT_SBCL}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Saving SBCL core with callable exports"
    VERBATIM
)
add_custom_target(myproject_core ALL DEPENDS "${MYPROJECT_LISP_CORE}")

# sbcl.o from --with-sb-linkable-runtime defines main(). Rename it so
# lisp_worker can supply the process entry point.
add_custom_command(
    OUTPUT "${MYPROJECT_SBCL_NOMAIN}"
    COMMAND "${MYPROJECT_OBJCOPY}" --redefine-sym main=sbcl_runtime_main
            "${MYPROJECT_SBCL_OBJECT}" "${MYPROJECT_SBCL_NOMAIN}"
    DEPENDS "${MYPROJECT_SBCL_OBJECT}"
    COMMENT "Hiding SBCL runtime main()"
    VERBATIM
)

add_library(myproject_lisp STATIC src/c/lisp_runtime.c)
target_include_directories(myproject_lisp PUBLIC include)
target_compile_definitions(myproject_lisp PRIVATE
    "MYPROJECT_SBCL_HOME=\"${MYPROJECT_SBCL_HOME}\""
    "MYPROJECT_LISP_CORE_DEFAULT=\"${MYPROJECT_LISP_CORE}\""
)
target_sources(myproject_lisp PRIVATE src/c/add.c)
target_link_libraries(myproject_lisp PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

set_source_files_properties("${MYPROJECT_SBCL_NOMAIN}" PROPERTIES
    GENERATED TRUE
    EXTERNAL_OBJECT TRUE
    LANGUAGE C
)
add_library(sbcl_runtime STATIC "${MYPROJECT_SBCL_NOMAIN}")
set_target_properties(sbcl_runtime PROPERTIES LINKER_LANGUAGE C)
target_link_libraries(sbcl_runtime INTERFACE m)

target_link_libraries(myproject_lisp PUBLIC sbcl_runtime)
target_compile_options(myproject_lisp PRIVATE -Wall -Wextra)

# SBCL dlsyms these while loading the core. They have to be dynamic
# symbols in every executable that calls initialize_lisp.
set(MYPROJECT_LISP_EXPORTS
    myproject_add
    myproject_mul
    mp_lisp_pool_start_impl
    mp_lisp_post_task_impl
    mp_lisp_poll_reply_impl
    mp_lisp_pool_stop_impl
    mp_lisp_gc_sample_impl
)
function(myproject_export_lisp_symbols target)
    target_link_options(${target} PRIVATE "LINKER:--export-dynamic")
    foreach(sym IN LISTS MYPROJECT_LISP_EXPORTS)
        target_link_options(${target} PRIVATE "LINKER:--export-dynamic-symbol=${sym}")
    endforeach()
endfunction()

add_library(lisp_plane STATIC src/c/lisp_plane.c)
target_include_directories(lisp_plane PUBLIC include)
target_include_directories(lisp_plane PRIVATE src/c)
target_compile_definitions(lisp_plane PRIVATE
    "MYPROJECT_LISP_CORE_DEFAULT=\"${MYPROJECT_LISP_CORE}\""
    "MYPROJECT_LISP_WORKER_DEFAULT=\"${CMAKE_BINARY_DIR}/bin/lisp_worker\""
)
target_link_libraries(lisp_plane PUBLIC Threads::Threads)
target_compile_options(lisp_plane PRIVATE -Wall -Wextra)

add_executable(lisp_worker src/c/lisp_worker.c)
target_link_libraries(lisp_worker PRIVATE lisp_plane myproject_lisp)
target_compile_options(lisp_worker PRIVATE -Wall -Wextra)
myproject_export_lisp_symbols(lisp_worker)
target_link_options(lisp_worker PRIVATE
    "LINKER:--export-dynamic-symbol=myproject_pin_self"
)
add_dependencies(lisp_worker myproject_core)

add_executable(lisp_plane_host src/cpp/lisp_plane_host.cpp)
target_link_libraries(lisp_plane_host PRIVATE lisp_plane)
target_compile_options(lisp_plane_host PRIVATE -Wall -Wextra)
add_dependencies(lisp_plane_host lisp_worker myproject_core)

# ------------------------------------------------------------------
# Install rules
# ------------------------------------------------------------------
install(TARGETS lisp_worker lisp_plane_host
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(FILES "${MYPROJECT_LISP_CORE}"
        DESTINATION ${CMAKE_INSTALL_BINDIR})

