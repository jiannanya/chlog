// Build against either header under comparison. Times run from the first
// producer call in each burst to the first and last sink callbacks.
// Pass --idle to measure only bursts following 2 ms of inactivity, with
// the logger's default periodic flush enabled.
// Pass --submit to measure producer return as well as delivery after
// 250 us of inactivity per burst, also with the default periodic flush.
// Each row reports burst size, measurement point, P50 and P99 in ns.
#include <chlog/chlog.hpp>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <semaphore>
#include <string_view>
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

int main(int argc, char** argv) {
    const bool idle = argc == 2 && std::string_view(argv[1]) == "--idle";
    const bool submit = argc == 2 && std::string_view(argv[1]) == "--submit";
    if (argc != 1 && !idle && !submit) return 2;
    const unsigned rounds = idle || submit ? 500 : 3000;
    for (const unsigned burst : {1u, 8u, 64u}) {
        chlog::logger_config cfg;
        cfg.async.enabled = true;
        cfg.async.queue_capacity = 65536;
        cfg.async.weighted_queue = false;
        cfg.async.drop_when_full = false;
        cfg.async.batch_max = 256;
        if (!idle && !submit) cfg.async.flush_every = std::chrono::milliseconds(0);
        cfg.parallel_sinks = false;
        chlog::logger logger(cfg);
        auto sink = std::make_shared<timing_sink>(burst);
        logger.add_sink(sink);
        std::vector<double> first, last, submitted;
        first.reserve(rounds);
        last.reserve(rounds);
        if (submit) submitted.reserve(rounds);
        for (unsigned i = 0; i < rounds + 100; ++i) {
            if (idle) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            else if (submit) std::this_thread::sleep_for(std::chrono::microseconds(250));
            else if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
            const auto start = monotonic::now();
            for (unsigned j = 0; j < burst; ++j) logger.info("v {}", j);
            const auto returned = submit ? monotonic::now() : monotonic::time_point{};
            if (!sink->delivered.try_acquire_for(std::chrono::seconds(5))) return 1;
            if (i >= 100) {
                using ns = std::chrono::duration<double, std::nano>;
                first.push_back(ns(sink->first - start).count());
                last.push_back(ns(sink->last - start).count());
                if (submit) submitted.push_back(ns(returned - start).count());
            }
        }
        logger.shutdown();
        if (logger.stats().dropped) return 1;
        const auto report = [&](const char* name, std::vector<double>& times) {
            std::sort(times.begin(), times.end());
            std::cout << burst << ' ' << name << ' '
                      << times[rounds / 2] << ' ' << times[rounds * 99 / 100] << '\n';
        };
        report("first", first);
        report("last", last);
        if (submit) report("submitted", submitted);
    }
}
