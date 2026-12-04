// Reproduce the idle-delivery and multi-producer workloads used in the
// parallel sink measurements. Durations printed by latency are nanoseconds.
#include <chlog/chlog.hpp>
#include <barrier>
#include <iostream>
#include <semaphore>

namespace {
using clock_type = std::chrono::steady_clock;

struct arrival_sink final : chlog::view_sink {
    clock_type::time_point arrival;
    std::binary_semaphore received{0};

    void consume(const chlog::log_event_view&) override {
        arrival = clock_type::now();
        received.release();
    }
    void flush() override {}
};

struct counting_sink final : chlog::view_sink {
    std::atomic<std::uint64_t> records{0};
    void consume(const chlog::log_event_view&) override {
        records.fetch_add(1, std::memory_order_relaxed);
    }
    void flush() override {}
};

int latency(chlog::logger& logger) {
    auto a = std::make_shared<arrival_sink>();
    auto b = std::make_shared<arrival_sink>();
    logger.add_sink(a);
    logger.add_sink(b);
    std::vector<double> first, last;
    for (unsigned i = 0; i < 3100; ++i) {
        if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        const auto start = clock_type::now();
        logger.info("v {}", i);
        if (!a->received.try_acquire_for(std::chrono::seconds(5)) ||
            !b->received.try_acquire_for(std::chrono::seconds(5))) return 1;
        if (i >= 100) {
            using ns = std::chrono::duration<double, std::nano>;
            first.push_back(ns((std::min)(a->arrival, b->arrival) - start).count());
            last.push_back(ns((std::max)(a->arrival, b->arrival) - start).count());
        }
    }
    logger.shutdown();
    for (auto* timings : {&first, &last}) {
        std::sort(timings->begin(), timings->end());
        std::cout << (timings == &first ? "first" : "last") << ' '
                  << (*timings)[1500] << ' ' << (*timings)[2970] << '\n';
    }
    return 0;
}

int throughput(chlog::logger& logger, std::uint64_t count, std::size_t writers,
               std::size_t sinks, std::size_t payload_size) {
    const std::string payload(payload_size, 'x');
    std::vector<std::shared_ptr<counting_sink>> outputs;
    for (std::size_t i = 0; i < sinks; ++i) {
        outputs.push_back(std::make_shared<counting_sink>());
        logger.add_sink(outputs.back());
    }
    std::barrier start(static_cast<std::ptrdiff_t>(writers + 1));
    std::vector<std::thread> producers;
    for (std::size_t i = 0; i < writers; ++i) producers.emplace_back([&, i] {
        start.arrive_and_wait();
        for (std::uint64_t n = i; n < count; n += writers) logger.info("{}", payload);
    });
    const auto begin = clock_type::now();
    start.arrive_and_wait();
    for (auto& producer : producers) producer.join();
    logger.shutdown();
    const auto duration = clock_type::now() - begin;
    for (const auto& output : outputs) if (output->records.load() != count) return 1;
    std::cout << std::chrono::duration<double>(duration).count() << '\n';
    return 0;
}
}

int main(int argc, char** argv) {
    chlog::logger_config config;
    config.async.enabled = false;
    config.parallel_sinks = true;
    config.pattern = "{msg}";
    if (argc == 2 && std::string_view(argv[1]) == "latency") {
        chlog::logger logger(config);
        return latency(logger);
    }
    if (argc != 7 || std::string_view(argv[1]) != "throughput") {
        std::cerr << "usage: parallel_probe latency | throughput RECORDS WRITERS SINKS CAPACITY PAYLOAD_BYTES\n";
        return 2;
    }
    const auto records = std::stoull(argv[2]), writers = std::stoull(argv[3]);
    const auto sinks = std::stoull(argv[4]), capacity = std::stoull(argv[5]);
    if (!records || !writers || !sinks || !capacity) return 2;
    config.sink_pool_size = 2;
    config.sink_queue_capacity = capacity;
    chlog::logger logger(config);
    return throughput(logger, records, writers, sinks, std::stoull(argv[6]));
}
