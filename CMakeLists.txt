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
# 2. Python + pybind11, when the headers are installed.
#    Lisp embedding does not depend on this.
# ------------------------------------------------------------------
find_package(Python3 COMPONENTS Interpreter Development)
set(MYPROJECT_WITH_PYTHON OFF)
if(Python3_FOUND)
    set(PYBIND11_PYTHON_VERSION ${Python3_VERSION})
    set(PYBIND11_FINDPYTHON ON)
    list(APPEND CMAKE_PREFIX_PATH
         "${Python3_SITELIB}"
         "${CMAKE_SOURCE_DIR}/.venv/lib/python${Python3_VERSION_MAJOR}.${Python3_VERSION_MINOR}/site-packages")
    find_package(pybind11)
    if(pybind11_FOUND)
        set(MYPROJECT_WITH_PYTHON ON)
    endif()
endif()
if(NOT MYPROJECT_WITH_PYTHON)
    message(STATUS "Python extension skipped (need Python development headers and pybind11)")
endif()

# ------------------------------------------------------------------
# 3. Global build settings
# ------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# ------------------------------------------------------------------
# Core C library
# ------------------------------------------------------------------
file(GLOB C_SOURCES CONFIGURE_DEPENDS "src/c/*.c")
list(REMOVE_ITEM C_SOURCES "${CMAKE_SOURCE_DIR}/src/c/lisp_runtime.c")
add_library(myproject_c SHARED ${C_SOURCES})
target_include_directories(myproject_c PUBLIC include)
target_compile_options(myproject_c PRIVATE -Wall -Wextra)

# Make the C library findable next to consumers at runtime.
set_target_properties(myproject_c PROPERTIES
    INSTALL_RPATH "$ORIGIN"
    BUILD_RPATH "${CMAKE_BINARY_DIR}/bin"
)

if(MYPROJECT_WITH_PYTHON)
    # ------------------------------------------------------------------
    # C++ wrapper library
    # ------------------------------------------------------------------
    add_library(myproject_cpp SHARED
        src/cpp/wrapper.cpp
        src/cpp/call_python.cpp
    )

    target_include_directories(myproject_cpp PUBLIC include)
    target_link_libraries(myproject_cpp PRIVATE myproject_c Python3::Python)

    target_compile_options(myproject_cpp PRIVATE
        -fvisibility=default
        -fvisibility-inlines-hidden
    )

    target_link_options(myproject_cpp PRIVATE LINKER:--export-dynamic)

    # ------------------------------------------------------------------
    # Main executable
    # ------------------------------------------------------------------
    add_executable(app src/cpp/main.cpp)
    target_link_libraries(app PRIVATE myproject_cpp myproject_c Python3::Python)

    # ------------------------------------------------------------------
    # Python bindings
    # ------------------------------------------------------------------
    add_subdirectory(bindings/python)
endif()

# ------------------------------------------------------------------
# Lisp plane. lisp_host is the dev setup: one thread owns one embedded
# image. lisp_plane_host is the supervisor: it does not link SBCL. It
# spawns lisp_worker processes and talks to them through shared-memory
# rings. See include/lisp_plane.h.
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
# lisp_host can supply the process entry point.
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
    mp_lisp_add_impl
    mp_lisp_mul_impl
    mp_lisp_thread_add_impl
    mp_lisp_spawn_impl
    mp_lisp_join_impl
    mp_lisp_peak_impl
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

add_executable(lisp_host src/cpp/lisp_host.cpp)
target_link_libraries(lisp_host PRIVATE myproject_lisp)
myproject_export_lisp_symbols(lisp_host)
add_dependencies(lisp_host myproject_core)

if(MYPROJECT_WITH_PYTHON)
    target_link_libraries(app PRIVATE myproject_lisp)
    myproject_export_lisp_symbols(app)
    add_dependencies(app myproject_core)
endif()

# ------------------------------------------------------------------
# Lisp bindings (CFFI): the other direction, Lisp loading libmyproject_c.
# ------------------------------------------------------------------
add_custom_target(lisp ALL
    DEPENDS myproject_c myproject_core
    COMMAND ${CMAKE_COMMAND} -E echo "Lisp bindings ready to load with CFFI in bindings/lisp/"
)

add_custom_command(TARGET lisp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
        ${CMAKE_BINARY_DIR}/bin/libmyproject_c.so
        ${CMAKE_SOURCE_DIR}/bindings/lisp/
)

# ------------------------------------------------------------------
# Install rules
# ------------------------------------------------------------------
install(TARGETS lisp_host lisp_worker lisp_plane_host myproject_c
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

install(FILES "${MYPROJECT_LISP_CORE}"
        DESTINATION ${CMAKE_INSTALL_BINDIR})

if(MYPROJECT_WITH_PYTHON)
    install(TARGETS app myproject_cpp myproject
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

install(FILES ${CMAKE_BINARY_DIR}/bin/libmyproject_c.so
        DESTINATION bindings/lisp)

install(FILES bindings/lisp/test.lisp
        DESTINATION bindings/lisp
        PERMISSIONS OWNER_EXECUTE OWNER_WRITE OWNER_READ
                    GROUP_EXECUTE GROUP_READ
                    WORLD_EXECUTE WORLD_READ)

