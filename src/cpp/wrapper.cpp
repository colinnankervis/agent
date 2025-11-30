// src/cpp/wrapper.cpp
#include "myproject.hpp"  // ← C++ header

std::string greet(const std::string& name) {
    return "Hello from C++, " + name + "!";
}
