// bindings/python/python_bindings.cpp
#include <pybind11/pybind11.h>
#include "myproject.hpp"  // your C++ header

namespace py = pybind11;

PYBIND11_MODULE(myproject, m) {
    m.doc() = "Polyglot C/C++/Python/Lisp module";

    m.def("add", &myproject_add, "Add two integers");
    m.def("mul", &myproject_mul, "Multiply two integers");
    m.def("greet", [](const std::string& name) {
        return greet(name);
    }, "Greet from C++");
}
