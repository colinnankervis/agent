#include "lisp_plane.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

namespace {

constexpr int kWorkers = 2;
constexpr int kPool = 2;
constexpr int kTasks = 200;

const char kTopology[] =
    "C++ process                         SBCL process i\n"
    "+------------------------------+    +----------------------------------+\n"
    "| pinned wire thread           |    | one heap, one stop-the-world GC  |\n"
    "|   try_send / try_recv        |    | lisp-main: ingress only          |\n"
    "|   mp_wire_call: local fn ptr |===>| pool of N sb-threads (capped)    |\n"
    "|   full ring: drop, continue  |memfd| bounded mailbox, arena rewind   |\n"
    "+------------------------------+    +----------------------------------+\n"
    "one SPSC ring pair per process; scale by adding processes\n";

int local_add(int a, int b, void *) {
    return a + b;
}

int expect_wire() {
    mp_wire_install(local_add, nullptr);
    int got = 0;
    if (mp_wire_call(20, 22, &got) != 0 || got != 42) {
        std::cerr << "local wire specialization returned " << got << "\n";
        return 1;
    }
    std::cout << "wire specialization 20 + 22 = " << got
              << " (local function, Lisp not called)\n";
    return 0;
}

}  // namespace

int main() {
    std::cout << kTopology;

    if (mp_ring_self_test() != 0) {
        std::cerr << "shared-memory ring self-test failed\n";
        return 1;
    }
    std::cout << "ring self-test: full ring returns immediately, SPSC holds\n";

    struct mp_plane *plane = nullptr;
    if (mp_plane_start(&plane, kWorkers, kPool, nullptr) != 0 || !plane) {
        std::cerr << "plane start failed: " << mp_plane_last_error() << "\n";
        return 1;
    }
    std::cout << "started " << mp_plane_worker_count(plane)
              << " SBCL processes, pool " << kPool << " each\n";

    std::vector<int> got(kTasks, -1);
    std::vector<char> seen(kTasks, 0);
    int publish_rc = 0;
    int wire_fn_rc = 0;
    uint32_t published = 0;
    int wire_cpu = -1;

    std::thread wire([&] {
        wire_cpu = myproject_pin_self(0);
        wire_fn_rc = expect_wire();
        /* The burst only publishes. Receiving here would put Lisp's
           pace, including a GC pause, on this thread. Each worker's
           inbound ring has this thread as its only producer. */
        std::vector<mp_msg> batch[kWorkers];
        auto flush = [&](int worker) {
            std::vector<mp_msg> &pending = batch[worker];
            if (pending.empty() || publish_rc != 0) {
                return;
            }
            uint32_t accepted = 0;
            int rc = mp_plane_try_send(plane, worker, pending.data(),
                                      static_cast<uint32_t>(pending.size()),
                                      &accepted);
            published += accepted;
            if (rc != 0) {
                publish_rc = rc;
            }
            pending.clear();
        };
        for (int i = 0; i < kTasks; i++) {
            int worker = i % kWorkers;
            mp_msg msg{};
            msg.id = static_cast<uint64_t>(i + 1);
            msg.op = (i % 2) ? MP_PLANE_MUL : MP_PLANE_ADD;
            msg.a = i;
            msg.b = 3;
            batch[worker].push_back(msg);
            if (batch[worker].size() == 32) {
                flush(worker);
            }
        }
        for (int worker = 0; worker < kWorkers; worker++) {
            flush(worker);
        }
    });
    wire.join();
    if (wire_fn_rc != 0) {
        mp_plane_stop(plane);
        return 1;
    }

    if (publish_rc != 0 || published != static_cast<uint32_t>(kTasks)) {
        std::cerr << "wire publish failed rc " << publish_rc
                  << " published " << published << "\n";
        mp_plane_stop(plane);
        return 1;
    }
    std::cout << "wire burst published " << published
              << " tasks without receiving, pinned cpu " << wire_cpu << "\n";

    uint32_t received = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (received < static_cast<uint32_t>(kTasks)) {
        bool progress = false;
        for (int worker = 0; worker < kWorkers; worker++) {
            mp_msg buf[32];
            uint32_t n = 0;
            int rc = mp_plane_try_recv(plane, worker, buf, 32, &n);
            if (rc != 0) {
                std::cerr << "recv worker " << worker << " failed rc " << rc << "\n";
                mp_plane_stop(plane);
                return 1;
            }
            for (uint32_t i = 0; i < n; i++) {
                if (buf[i].id == 0 || buf[i].id > static_cast<uint64_t>(kTasks)) {
                    std::cerr << "reply id " << buf[i].id << " out of range\n";
                    mp_plane_stop(plane);
                    return 1;
                }
                size_t index = static_cast<size_t>(buf[i].id - 1);
                if (seen[index]) {
                    std::cerr << "duplicate reply " << buf[i].id << "\n";
                    mp_plane_stop(plane);
                    return 1;
                }
                seen[index] = 1;
                got[index] = buf[i].status == 0 ? buf[i].result : -1;
                received++;
                progress = true;
            }
        }
        if (!progress) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::cerr << "timed out with " << received << " replies\n";
                mp_plane_stop(plane);
                return 1;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }

    for (int i = 0; i < kTasks; i++) {
        int want = (i % 2) ? i * 3 : i + 3;
        if (got[static_cast<size_t>(i)] != want) {
            std::cerr << "task " << i << " got " << got[static_cast<size_t>(i)]
                      << " want " << want << "\n";
            mp_plane_stop(plane);
            return 1;
        }
    }
    std::cout << "drained " << received << " replies after the burst\n";

    std::atomic<int> violation{0};
    std::thread intruder([&] {
        mp_msg msg{};
        msg.id = 1;
        msg.op = MP_PLANE_ADD;
        msg.a = 1;
        msg.b = 1;
        uint32_t accepted = 0;
        violation = mp_plane_try_send(plane, 0, &msg, 1, &accepted);
        if (accepted != 0) {
            violation = -4;
        }
    });
    intruder.join();
    if (violation.load() != -3) {
        std::cerr << "second publisher returned " << violation.load()
                  << ", want SPSC rejection\n";
        mp_plane_stop(plane);
        return 1;
    }
    std::cout << "second publisher on worker 0 was rejected\n";

    /* Ingress publishes GC counters on its own cadence. This sleep is a
       control-plane read, after the wire burst has finished. */
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    for (int worker = 0; worker < kWorkers; worker++) {
        mp_plane_sample stats{};
        if (mp_plane_stats(plane, worker, &stats) != 0) {
            std::cerr << "stats " << worker << " failed\n";
            mp_plane_stop(plane);
            return 1;
        }
        std::cout << "worker " << worker
                  << " state " << stats.state
                  << " pin " << stats.pin_result
                  << " (asked " << stats.pin_cpu << ")"
                  << " arenas " << stats.arenas
                  << " published " << stats.published
                  << " drops " << stats.inbound_drops
                  << " mailbox_full " << stats.mailbox_full
                  << " tasks " << stats.tasks_completed
                  << " gc_count " << stats.gc_count
                  << " gc_pause_max_ns " << stats.gc_pause_ns_max
                  << " bytes_since_ready " << stats.bytes_since_ready
                  << "\n";
        if (stats.inbound_drops != 0 || !stats.alive || stats.published == 0) {
            std::cerr << "worker " << worker << " dropped, died, or took no work\n";
            mp_plane_stop(plane);
            return 1;
        }
    }

    mp_plane_stop(plane);
    std::cout << "plane stopped; each SBCL process was reaped on its own\n";
    return 0;
}
