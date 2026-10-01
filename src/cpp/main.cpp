// src/cpp/main.cpp
#include "myproject.hpp"
#include "myproject_lisp.h"
#include <iostream>

int main() {
    std::cout << "My project C calls" << std::endl;
    std::cout << "5 + 3 = " << myproject_add(5, 3) << std::endl;
    std::cout << "4 * 7 = " << myproject_mul(4, 7) << std::endl;

    if (myproject_lisp_start(nullptr) != 0) {
        std::cerr << "Lisp runtime failed to start: "
                  << myproject_lisp_last_error() << std::endl;
        return 1;
    }
    int sum = 0;
    if (myproject_lisp_add(20, 22, &sum) != 0) {
        std::cerr << "Lisp add failed: " << myproject_lisp_last_error() << std::endl;
        return 1;
    }
    std::cout << "From C++ calling Lisp: 20 + 22 = " << sum << std::endl;

    std::cout << "From C++ calling Python:\n" << "\n";
    call_python();
    return 0;
}
