// include/myproject.hpp  ← C++ only
#pragma once
#include "myproject.h"  // includes C API

#include <string>
std::string greet(const std::string& name);

void call_python();
