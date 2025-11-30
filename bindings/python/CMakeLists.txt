# bindings/python/CMakeLists.txt 

find_package(pybind11 REQUIRED)

pybind11_add_module(myproject MODULE python_bindings.cpp)

# Link both C and C++ libraries so all symbols are available
target_link_libraries(myproject PRIVATE myproject_c myproject_cpp)

# THIS IS THE MISSING LINE — fixes the ImportError at runtime
set_target_properties(myproject PROPERTIES
    BUILD_RPATH "${CMAKE_BINARY_DIR}/bin"      # look in build/bin/ during dev
    INSTALL_RPATH "$ORIGIN"                    # look next to .so when installed
)

# Output to bin/ so import works from project root
set_target_properties(myproject PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

