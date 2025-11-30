#include <Python.h>
#include <iostream>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

void call_python() {
Py_Initialize();

    // The Python module is in build/bin/, not build/lib/
    std::string bin_dir = fs::canonical("/proc/self/exe").parent_path().string();

    std::string script =
        "import sys\n"
        "sys.path.append(r'" + bin_dir + "')\n"   // ← THIS IS CORRECT
        "import myproject as m\n"
        "print('[C++ to Python] add(100,200) =', m.add(100,200))\n"
        "print('[C++ to Python] greet =', m.greet('Colin'))\n";

    PyRun_SimpleString(script.c_str());
    Py_Finalize();
}

