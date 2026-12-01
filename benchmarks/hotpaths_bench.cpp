#include <chlog/chlog.hpp>

#include <barrier>
#include <cstdlib>

// Focused, dependency-free benchmarks. Build this same source against both
// headers when comparing revisions; the timed work includes sink consumption.
namespace {
using clock_type = std::chrono::steady_clock;
std::vector<std::string_view> selected_cases;

bool selected(std::string_view name) {
    return selected_cases.empty() || std::find(selected_cases.begin(), selected_cases.end(), name) != selected_cases.end();
}

struct counting_sink final : chlog::view_sink {
    std::size_t bytes = 0, records = 0;
    void consume(const chlog::log_event_view& event) override {
        bytes += event.payload.size();
        ++records;
    }
};

struct owning_counting_sink final : chlog::sink {
    std::size_t bytes = 0, records = 0;
    void log(const chlog::log_event& event) override { bytes += event.payload.size(); ++records; }
};

template <class Work>
void measure(std::string_view name, std::size_t iterations, Work work) {
    const auto start = clock_type::now();
    const auto bytes = work();
    const auto seconds = std::chrono::duration<double>(clock_type::now() - start).count();
    std::cout << "HOTPATH case=" << name << " iterations=" << iterations
              << " seconds=" << seconds << " bytes=" << bytes << '\n';
}

template <bool Owning = false, class Write>
void logging(std::string_view name, std::size_t iterations, Write write) {
    if (!selected(name)) return;
    chlog::logger_config config;
    config.pattern = "{msg}";
    config.single_threaded = true;
    config.flush_on_level = chlog::level::off;
    chlog::logger logger(config);
    auto output = std::make_shared<std::conditional_t<Owning, owning_counting_sink, counting_sink>>();
    logger.add_sink(output);
    for (std::size_t i = 0; i < 1000; ++i) write(logger, i);
    output->bytes = output->records = 0;
    measure(name, iterations, [&] {
        for (std::size_t i = 0; i < iterations; ++i) write(logger, i);
        logger.shutdown();
        if (output->records != iterations || logger.stats().errors != 0)
            throw std::runtime_error("logging benchmark lost records");
        return output->bytes;
    });
}

void async_rendering(std::size_t iterations, std::size_t producers_count) {
    const auto name = "async_pattern_" + std::to_string(producers_count);
    if (!selected(name)) return;
    struct rendered_sink final : chlog::view_sink {
        std::size_t bytes = 0, records = 0;
        void consume(const chlog::log_event_view& event) override {
            chlog::detail::text_buffer buffer;
            render_to(event, buffer);
            bytes += buffer.size();
            ++records;
        }
    };
    chlog::logger_config config;
    config.async.enabled = true;
    config.async.drop_when_full = false;
    config.async.weighted_queue = false;
    config.async.queue_capacity = 65536;
    config.async.flush_every = std::chrono::milliseconds(0);
    config.flush_on_level = chlog::level::off;
    chlog::logger logger(config);
    auto output = std::make_shared<rendered_sink>();
    logger.add_sink(output);
    std::barrier start(static_cast<std::ptrdiff_t>(producers_count + 1));
    std::vector<std::thread> producers;
    for (std::size_t t = 0; t < producers_count; ++t) producers.emplace_back([&, t] {
        start.arrive_and_wait();
        for (std::size_t i = t; i < iterations; i += producers_count) logger.info("message {}", i);
    });
    measure(name, iterations, [&] {
        start.arrive_and_wait();
        for (auto& producer : producers) producer.join();
        logger.shutdown();
        if (output->records != iterations || logger.stats().errors || logger.stats().dropped)
            throw std::runtime_error("async benchmark lost records");
        return output->bytes;
    });
}

void synchronous_rendering(std::size_t iterations, bool single_threaded) {
    const auto name = single_threaded ? "sync_default_pattern_st" : "sync_default_pattern_mt";
    if (!selected(name)) return;
    struct rendered_sink final : chlog::view_sink {
        std::size_t bytes = 0, records = 0;
        void consume(const chlog::log_event_view& event) override {
            chlog::detail::text_buffer buffer;
            render_to(event, buffer);
            bytes += buffer.size(); ++records;
        }
    };
    chlog::logger_config config;
    config.single_threaded = single_threaded;
    config.parallel_sinks = false;
    config.flush_on_level = chlog::level::off;
    chlog::logger logger(config);
    auto output = std::make_shared<rendered_sink>();
    logger.add_sink(output);
    for (int i = 0; i < 1000; ++i) logger.info("message {}", i);
    output->bytes = output->records = 0;
    measure(name, iterations, [&] {
        for (std::size_t i = 0; i < iterations; ++i) logger.info("message {}", i);
        logger.shutdown();
        if (output->records != iterations || logger.stats().errors) throw std::runtime_error("render benchmark lost records");
        return output->bytes;
    });
}
}

int main(int argc, char** argv) try {
    const auto iterations = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1000000;
    if (!iterations) return 2;
    for (int i = 2; i < argc; ++i) selected_cases.emplace_back(argv[i]);
    logging("bare_integer", iterations, [](auto& logger, auto i) { logger.info("value {}", i); });
    logging("format_specs", iterations, [](auto& logger, auto i) {
        logger.info("hex {:08x} float {:.3f} padded {:>8}", i, 1.2345, "text");
    });
    const std::string payload(1024, 'x');
    logging("format_long", iterations, [&](auto& logger, auto) { logger.info("[{:>1028}]", payload); });
    logging<true>("format_long_owning", iterations, [&](auto& logger, auto) { logger.info("[{:>1028}]", payload); });
    const std::string short_payload(24, 'x');
    logging("format_padded_short", iterations, [&](auto& logger, auto) { logger.info("[{:*^33}]", short_payload); });
    const std::string unicode = "\xE4\xB8\xAD\xE6\x96\x87";
    logging("format_padded_unicode", iterations, [&](auto& logger, auto) { logger.info("[{:>20}]", unicode); });
    logging("format_string_prefix", iterations, [&](auto& logger, auto) { logger.info("prefix {} suffix", short_payload); });
    logging("runtime_specs", iterations, [](auto& logger, auto i) {
        logger.info(std::string_view("hex {:08x} float {:.3f} padded {:>8}"), i, 1.2345, "text");
    });
    async_rendering(iterations, 8);
    async_rendering(iterations, 32);
    synchronous_rendering(iterations, false);
    synchronous_rendering(iterations, true);

    // Keep all threads alive until their IDs have been consumed: platforms may
    // recycle IDs immediately after join. No representation assumptions.
    std::array<std::thread::id, 96> ids;
    std::binary_semaphore done{0};
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < ids.size(); ++i)
        threads.emplace_back([&] {
            done.acquire();
            done.release();
        });
    for (std::size_t i = 0; i < ids.size(); ++i) ids[i] = threads[i].get_id();
    for (std::size_t count : {1u, 8u, 32u, 64u, 96u}) {
        if (!selected("thread_ids_" + std::to_string(count))) continue;
        measure("thread_ids_" + std::to_string(count), iterations, [&] {
            std::size_t bytes = 0;
            for (std::size_t i = 0; i < iterations; ++i)
                bytes += chlog::cached_thread_id(ids[i % count]).size();
            return bytes;
        });
    }
    done.release();
    for (auto& thread : threads) thread.join();

    for (auto name : {"json_ascii", "json_controls", "json_mixed", "json_sparse", "json_quotes", "json_utf8"}) {
        if (!selected(name)) continue;
        std::string message(1024, 'x');
        const bool escaped = std::string_view(name) == "json_controls";
        const bool mixed = std::string_view(name) == "json_mixed";
        const bool sparse = std::string_view(name) == "json_sparse";
        const bool quotes = std::string_view(name) == "json_quotes";
        if (escaped) for (std::size_t i = 0; i < message.size(); ++i)
            message[i] = static_cast<char>(i % 32);
        if (mixed) for (std::size_t i = 0; i < message.size(); i += 64) message[i] = '\n';
        if (sparse) message.back() = '\n';
        if (quotes) for (std::size_t i = 63; i < message.size(); i += 64) message[i] = '"';
        if (std::string_view(name) == "json_utf8") for (std::size_t i = 0; i + 3 <= message.size(); i += 8)
            message.replace(i, 3, "\xE4\xB8\xAD");
        measure(name, iterations, [&] {
            std::size_t bytes = 0;
            for (std::size_t i = 0; i < iterations; ++i) {
                chlog::detail::text_buffer buffer;
                chlog::detail::append_json_escaped(buffer, message);
                bytes += buffer.size();
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            const auto expected_size = escaped ? 5504u : mixed || quotes ? 1040u : sparse ? 1025u : 1024u;
            if (bytes != iterations * expected_size) throw std::runtime_error("JSON benchmark size mismatch");
            return bytes;
        });
    }

    const auto dir = std::filesystem::temp_directory_path() /
        ("chlog-hotpaths-" + std::to_string(clock_type::now().time_since_epoch().count()));
    struct cleanup {
        std::filesystem::path path;
        ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{dir};
    for (std::size_t size : {128u, 4096u}) {
        if (!selected("daily_" + std::to_string(size))) continue;
        const auto output_dir = dir / std::to_string(size);
        chlog::daily_file_sink output(output_dir);
        output.set_thread_safe(false);
        output.set_pattern("{msg}");
        chlog::log_event event;
        event.ts = std::chrono::system_clock::now();
        event.payload.assign(size, 'x');
        // Bound disk traffic independently of the CPU microbench iteration count.
        const auto calls = (std::min)(iterations, 20000ULL);
        measure("daily_" + std::to_string(size), calls, [&] {
            for (std::size_t i = 0; i < calls; ++i) output.log(event);
            output.flush();
            return calls * (size + 1);
        });
        std::ifstream file(output_dir / (chlog::date_string(event.ts) + ".log"), std::ios::binary);
        std::string line;
        std::size_t records = 0;
        while (std::getline(file, line)) {
            if (line != event.payload) throw std::runtime_error("file benchmark corrupted record");
            ++records;
        }
        if (records != calls) throw std::runtime_error("file benchmark lost records");
    }
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
