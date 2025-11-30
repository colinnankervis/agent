// bindings/python/python_bindings.cpp
#include <pybind11/pybind11.h>
#include "myproject.hpp"  // C++ header

namespace py = pybind11;

PYBIND11_MODULE(myproject, m) {
    m.def("add", &myproject_add);
    m.def("mul", &myproject_mul);
    m.def("greet", &greet);
}
