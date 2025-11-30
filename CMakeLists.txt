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
# 2. Python + pybind11 (venv-safe, no infinite loop)
# ------------------------------------------------------------------
find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
set(PYBIND11_PYTHON_VERSION ${Python3_VERSION})
set(PYBIND11_FINDPYTHON ON)
list(APPEND CMAKE_PREFIX_PATH
     "${Python3_SITELIB}"
     "${CMAKE_SOURCE_DIR}/.venv/lib/python${Python3_VERSION_MAJOR}.${Python3_VERSION_MINOR}/site-packages")
find_package(pybind11 REQUIRED)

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
add_library(myproject_c SHARED ${C_SOURCES})
target_include_directories(myproject_c PUBLIC include)
target_compile_options(myproject_c PRIVATE -Wall -Wextra)

# ------------------------------------------------------------------
# C++ wrapper library — FINAL, NUCLEAR, CANNOT-FAIL VERSION
# ------------------------------------------------------------------
add_library(myproject_cpp SHARED
    src/cpp/wrapper.cpp
    src/cpp/call_python.cpp
)

target_include_directories(myproject_cpp PUBLIC include)
target_link_libraries(myproject_cpp PRIVATE myproject_c Python3::Python)

# THIS IS THE ONLY THING THAT WORKS — NO TYPOS, NO BULLSHIT
target_compile_options(myproject_cpp PRIVATE
    -fvisibility=default
    -fvisibility-inlines-hidden   # ← NO =0, just the flag
)

# Force all symbols into the dynamic table — this kills the runtime symbol error
target_link_options(myproject_cpp PRIVATE LINKER:--export-dynamic)

# Make the Python extension find libmyproject_c.so at runtime
set_target_properties(myproject_c PROPERTIES
    INSTALL_RPATH "$ORIGIN"
    BUILD_RPATH "${CMAKE_BINARY_DIR}/bin"
)

# ------------------------------------------------------------------
# Main executable
# ------------------------------------------------------------------
add_executable(app src/cpp/main.cpp)
target_link_libraries(app PRIVATE myproject_cpp myproject_c Python3::Python)

# ------------------------------------------------------------------
# Python bindings
# ------------------------------------------------------------------
add_subdirectory(bindings/python)

# ------------------------------------------------------------------
# Lisp bindings (CFFI)
# ------------------------------------------------------------------
add_custom_target(lisp ALL
    DEPENDS myproject_c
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
install(TARGETS app myproject_c myproject_cpp myproject
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

install(FILES ${CMAKE_BINARY_DIR}/bin/libmyproject_c.so
        DESTINATION bindings/lisp)

install(FILES bindings/lisp/test.lisp
        DESTINATION bindings/lisp
        PERMISSIONS OWNER_EXECUTE OWNER_WRITE OWNER_READ
                    GROUP_EXECUTE GROUP_READ
                    WORLD_EXECUTE WORLD_READ)

