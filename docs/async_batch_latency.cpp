// Build against either header under comparison. Times run from the first
// producer call in each burst to the first and last sink callbacks.
#include <chlog/chlog.hpp>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <semaphore>
#include <vector>

namespace {
using monotonic = std::chrono::steady_clock;

class timing_sink final : public chlog::view_sink {
public:
    explicit timing_sink(unsigned burst) : burst_(burst) {}
    void consume(const chlog::log_event_view&) override {
        if (received_ == 0) first = monotonic::now();
        if (++received_ == burst_) {
            last = burst_ == 1 ? first : monotonic::now();
            received_ = 0;
            delivered.release();
        }
    }
    void flush() override {}
    std::binary_semaphore delivered{0};
    monotonic::time_point first, last;
private:
    unsigned burst_;
    unsigned received_ = 0;
};
}

int main() {
    constexpr unsigned rounds = 3000;
    for (const unsigned burst : {1u, 8u, 64u}) {
        chlog::logger_config cfg;
        cfg.async.enabled = true;
        cfg.async.queue_capacity = 65536;
        cfg.async.weighted_queue = false;
        cfg.async.drop_when_full = false;
        cfg.async.batch_max = 256;
        cfg.async.flush_every = std::chrono::milliseconds(0);
        cfg.parallel_sinks = false;
        chlog::logger logger(cfg);
        auto sink = std::make_shared<timing_sink>(burst);
        logger.add_sink(sink);
        std::vector<double> first, last;
        for (unsigned i = 0; i < rounds + 100; ++i) {
            // Exercise both parked workers and quick successive bursts.
            if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
            const auto start = monotonic::now();
            for (unsigned j = 0; j < burst; ++j) logger.info("v {}", j);
            if (!sink->delivered.try_acquire_for(std::chrono::seconds(5))) return 1;
            if (i >= 100) {
                using ns = std::chrono::duration<double, std::nano>;
                first.push_back(ns(sink->first - start).count());
                last.push_back(ns(sink->last - start).count());
            }
        }
        logger.shutdown();
        if (logger.stats().dropped) return 1;
        for (auto* times : {&first, &last}) {
            std::sort(times->begin(), times->end());
            std::cout << burst << ' ' << (times == &first ? "first" : "last") << ' '
                      << (*times)[rounds / 2] << ' ' << (*times)[rounds * 99 / 100] << '\n';
        }
    }
}
