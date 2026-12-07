// deep_cpu_load - DEEP-1 (branch deep/b200-overflow only): N busy threads at normal priority for S seconds, a CPU load that is not a plugin
// (experiment P6 v of prep/session-2026-12-07/deep/REPORT-DEEP-1.md). Usage: deep_cpu_load <threads> <seconds>
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    const int threads = argc > 1 ? std::atoi(argv[1]) : 0;
    const int seconds = argc > 2 ? std::atoi(argv[2]) : 0;
    if (threads < 1 || threads > 64 || seconds < 1 || seconds > 3600) {
        std::printf("usage: deep_cpu_load <threads 1..64> <seconds 1..3600>\n");
        return 64;
    }
    std::atomic<bool> run{true};
    std::atomic<unsigned long long> work{0};
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i) {
        pool.emplace_back([&run, &work] {
            double x = 1.0;
            unsigned long long n = 0;
            while (run.load(std::memory_order_relaxed)) {
                for (int k = 0; k < 100000; ++k) { x = x * 1.0000001 + 0.0000001; }
                ++n;
            }
            work.fetch_add(n + (x > 0.0 ? 0u : 1u));
        });
    }
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    run.store(false);
    for (std::thread& t : pool) { t.join(); }
    std::printf("deep_cpu_load: %d threads for %d s, %llu rounds\n", threads, seconds, work.load());
    return 0;
}
