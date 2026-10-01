#include "myproject_lisp.h"

#include <atomic>
#include <iostream>
#include <thread>

namespace {

int expect(const char *label, int (*fn)(int, int, int *), int a, int b, int want) {
    int got = 0;
    if (fn(a, b, &got) != 0 || got != want) {
        std::cerr << label << " failed: got " << got
                  << " (" << myproject_lisp_last_error() << "), want " << want << "\n";
        return 1;
    }
    std::cout << label << " " << a << " , " << b << " = " << got << std::endl;
    return 0;
}

}  // namespace

int main() {
    if (myproject_lisp_start(nullptr) != 0) {
        std::cerr << "Lisp runtime failed to start: "
                  << myproject_lisp_last_error() << "\n";
        return 1;
    }
    std::cout << "Dev setup: one SBCL image. Calls from C++ block on the lisp-main thread."
              << std::endl;

    int failed = 0;
    failed += expect("add", myproject_lisp_add, 20, 22, 42);
    failed += expect("mul", myproject_lisp_mul, 6, 7, 42);
    failed += expect("thread-add", myproject_lisp_thread_add, 100, 23, 123);

    std::atomic<int> bad{0};
    auto hammer = [&](int base) {
        for (int i = 0; i < 50; ++i) {
            int got = 0;
            if (myproject_lisp_add(base, i, &got) != 0 || got != base + i) {
                bad.fetch_add(1);
            }
        }
    };
    std::thread t1(hammer, 1000);
    std::thread t2(hammer, 2000);
    t1.join();
    t2.join();
    if (bad.load() != 0) {
        std::cerr << "concurrent add failed " << bad.load() << " times\n";
        return 1;
    }
    std::cout << "concurrent adds from two C++ threads: ok" << std::endl;

    const int cohort = 4;
    int ids[cohort];
    for (int i = 0; i < cohort; ++i) {
        ids[i] = 0;
        if (myproject_lisp_spawn(10 * (i + 1), 1, cohort, &ids[i]) != 0 || ids[i] <= 0) {
            std::cerr << "spawn " << i << " failed: " << myproject_lisp_last_error() << "\n";
            return 1;
        }
        std::cout << "spawned lisp thread " << ids[i] << std::endl;
    }
    for (int i = 0; i < cohort; ++i) {
        int got = 0;
        int want = 10 * (i + 1) + 1;
        if (myproject_lisp_join(ids[i], &got) != 0 || got != want) {
            std::cerr << "join " << ids[i] << " failed: got " << got
                      << " (" << myproject_lisp_last_error() << "), want " << want << "\n";
            return 1;
        }
        std::cout << "joined lisp thread " << ids[i] << " = " << got << std::endl;
    }
    int peak = 0;
    if (myproject_lisp_peak(&peak) != 0 || peak < cohort) {
        std::cerr << "expected at least " << cohort
                  << " lisp threads in flight, peak was " << peak << "\n";
        return 1;
    }
    std::cout << "independent lisp threads in flight at once: " << peak << std::endl;
    return failed == 0 ? 0 : 1;
}
