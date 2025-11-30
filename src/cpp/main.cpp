// src/cpp/main.cpp
#include "myproject.hpp"
#include <iostream>

int main() {
    std::cout << "My project C calls" << std::endl;
    std::cout << "5 + 3 = " << myproject_add(5, 3) << std::endl;
    std::cout << "4 * 7 = " << myproject_mul(4, 7) << std::endl;
    std::cout << "From C++ calling Python:\n" << "\n";
    call_python();
    return 0;
}
