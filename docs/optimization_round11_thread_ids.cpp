// Compare two caches against the SAME live thread IDs in one process.
// Build with -DCHLOG_BASELINE_HEADER='"/absolute/path/to/old/chlog.hpp"'.
#ifndef CHLOG_BASELINE_HEADER
#error Define CHLOG_BASELINE_HEADER to a saved baseline header.
#endif
#ifndef CHLOG_BASELINE_LABEL
#define CHLOG_BASELINE_LABEL "r9"
#endif
#ifndef CHLOG_CANDIDATE_LABEL
#define CHLOG_CANDIDATE_LABEL "r10"
#endif
#define chlog chlog_reference
#include CHLOG_BASELINE_HEADER
#undef chlog
#include <chlog/chlog.hpp>
#include <barrier>
#include <iomanip>

int main() {
    constexpr std::size_t count = 64, iterations = 20000000;
    std::barrier release(static_cast<std::ptrdiff_t>(count + 1));
    std::array<std::thread, count> workers;
    std::array<std::thread::id, count> ids;
    for (std::size_t i = 0; i < count; ++i) {
        workers[i] = std::thread([&] { release.arrive_and_wait(); });
        ids[i] = workers[i].get_id();
    }
    // Populate both independent TLS caches before timing and check actual text.
    std::size_t cycle_bytes = 0;
    for (const auto id : ids) {
        const auto& old = chlog_reference::cached_thread_id(id);
        const auto& now = chlog::cached_thread_id(id);
        if (old != now || now != chlog::thread_id_string(id)) std::abort();
        cycle_bytes += now.size();
    }
    auto measure = [&](auto lookup, const char* revision, int run, int position) {
        std::size_t bytes = 0;
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < iterations; ++i) bytes += lookup(ids[i % count]).size();
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (bytes != cycle_bytes * (iterations / count)) std::abort();
        std::cout << revision << ',' << run << ',' << position << ',' << iterations << ','
                  << std::setprecision(10) << seconds << ',' << bytes << '\n';
    };
    std::cout << "revision,run,position,iterations,seconds,bytes\n";
    for (int run = 1; run <= 8; ++run) {
        const auto old = [](auto id) -> const std::string& { return chlog_reference::cached_thread_id(id); };
        const auto now = [](auto id) -> const std::string& { return chlog::cached_thread_id(id); };
        if (run % 2) { measure(old, CHLOG_BASELINE_LABEL, run, 1); measure(now, CHLOG_CANDIDATE_LABEL, run, 2); }
        else { measure(now, CHLOG_CANDIDATE_LABEL, run, 1); measure(old, CHLOG_BASELINE_LABEL, run, 2); }
    }
    release.arrive_and_wait();
    for (auto& worker : workers) worker.join();
}
