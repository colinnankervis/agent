cmake_minimum_required(VERSION 3.24)
project(AgentPlane LANGUAGES C CXX)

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

set(AGENT_LISP_CORE "${CMAKE_BINARY_DIR}/bin/agent.core")
set(AGENT_SBCL_NOMAIN "${CMAKE_BINARY_DIR}/sbcl-nomain.o")

add_custom_command(
    OUTPUT "${AGENT_LISP_CORE}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/bin"
    COMMAND ${CMAKE_COMMAND} -E env
            "SBCL_HOME=${AGENT_SBCL_HOME}"
            "${AGENT_SBCL}"
            --noinform
            --disable-debugger
            --no-userinit
            --no-sysinit
            --load "${CMAKE_SOURCE_DIR}/src/lisp/image.lisp"
            --eval "(agent-lisp:save-image \"${AGENT_LISP_CORE}\")"
    DEPENDS
        "${CMAKE_SOURCE_DIR}/src/lisp/image.lisp"
        "${AGENT_SBCL}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Saving SBCL core with callable exports"
    VERBATIM
)
add_custom_target(agent_core ALL DEPENDS "${AGENT_LISP_CORE}")

# sbcl.o from --with-sb-linkable-runtime defines main(). Rename it so
# lisp_worker can supply the process entry point.
add_custom_command(
    OUTPUT "${AGENT_SBCL_NOMAIN}"
    COMMAND "${AGENT_OBJCOPY}" --redefine-sym main=sbcl_runtime_main
            "${AGENT_SBCL_OBJECT}" "${AGENT_SBCL_NOMAIN}"
    DEPENDS "${AGENT_SBCL_OBJECT}"
    COMMENT "Hiding SBCL runtime main()"
    VERBATIM
)

add_library(agent_lisp STATIC src/c/lisp_runtime.c)
target_include_directories(agent_lisp PUBLIC include)
target_compile_definitions(agent_lisp PRIVATE
    "AGENT_SBCL_HOME=\"${AGENT_SBCL_HOME}\""
    "AGENT_LISP_CORE_DEFAULT=\"${AGENT_LISP_CORE}\""
)
target_sources(agent_lisp PRIVATE src/c/add.c)
target_link_libraries(agent_lisp PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

set_source_files_properties("${AGENT_SBCL_NOMAIN}" PROPERTIES
    GENERATED TRUE
    EXTERNAL_OBJECT TRUE
    LANGUAGE C
)
add_library(sbcl_runtime STATIC "${AGENT_SBCL_NOMAIN}")
set_target_properties(sbcl_runtime PROPERTIES LINKER_LANGUAGE C)
target_link_libraries(sbcl_runtime INTERFACE m)

target_link_libraries(agent_lisp PUBLIC sbcl_runtime)
target_compile_options(agent_lisp PRIVATE -Wall -Wextra)

# SBCL dlsyms these while loading the core. They have to be dynamic
# symbols in every executable that calls initialize_lisp.
set(AGENT_LISP_EXPORTS
    agent_add
    agent_mul
    agent_lisp_pool_start_impl
    agent_lisp_post_task_impl
    agent_lisp_poll_reply_impl
    agent_lisp_pool_stop_impl
    agent_lisp_gc_sample_impl
)
function(agent_export_lisp_symbols target)
    target_link_options(${target} PRIVATE "LINKER:--export-dynamic")
    foreach(sym IN LISTS AGENT_LISP_EXPORTS)
        target_link_options(${target} PRIVATE "LINKER:--export-dynamic-symbol=${sym}")
    endforeach()
endfunction()

add_library(lisp_plane STATIC src/c/lisp_plane.c)
target_include_directories(lisp_plane PUBLIC include)
target_include_directories(lisp_plane PRIVATE src/c)
target_compile_definitions(lisp_plane PRIVATE
    "AGENT_LISP_CORE_DEFAULT=\"${AGENT_LISP_CORE}\""
    "AGENT_LISP_WORKER_DEFAULT=\"${CMAKE_BINARY_DIR}/bin/lisp_worker\""
)
target_link_libraries(lisp_plane PUBLIC Threads::Threads)
target_compile_options(lisp_plane PRIVATE -Wall -Wextra)

add_executable(lisp_worker src/c/lisp_worker.c)
target_link_libraries(lisp_worker PRIVATE lisp_plane agent_lisp)
target_compile_options(lisp_worker PRIVATE -Wall -Wextra)
agent_export_lisp_symbols(lisp_worker)
target_link_options(lisp_worker PRIVATE
    "LINKER:--export-dynamic-symbol=agent_pin_self"
)
add_dependencies(lisp_worker agent_core)

add_executable(lisp_plane_host src/cpp/lisp_plane_host.cpp)
target_link_libraries(lisp_plane_host PRIVATE lisp_plane)
target_compile_options(lisp_plane_host PRIVATE -Wall -Wextra)
add_dependencies(lisp_plane_host lisp_worker agent_core)

# ------------------------------------------------------------------
# Install rules
# ------------------------------------------------------------------
install(TARGETS lisp_worker lisp_plane_host
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(FILES "${AGENT_LISP_CORE}"
        DESTINATION ${CMAKE_INSTALL_BINDIR})

