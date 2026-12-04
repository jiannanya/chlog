// Compile the probe twice with different chlog namespaces, then link with the driver.
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#ifdef CHLOG_PROBE
#include <chlog/chlog.hpp>
namespace {
class renderer : public chlog::sink {
public:
    using sink::render;
    void log(const chlog::log_event&) override {}
};
}
static std::source_location probe_location() { return std::source_location::current(); }
extern "C" double CHLOG_PROBE(const std::string& mode, const std::string& pattern, std::size_t size,
                              unsigned calls, const std::filesystem::path& dir, std::uintmax_t& bytes) {
    using clock = std::chrono::steady_clock;
    chlog::log_event event;
    event.ts = std::chrono::system_clock::time_point(std::chrono::seconds(1710504000));
    event.loc = probe_location();
    event.name = "worker";
    event.tid = std::this_thread::get_id();
    event.lvl = chlog::level::info;
    event.payload.assign(size, 'x');
    if (size) event.payload[size / 2] = '\0';
    if (mode == "integer") {
        struct counter final : chlog::view_sink {
            std::atomic<unsigned> count{0};
            void consume(const chlog::log_event_view&) override {
                count.fetch_add(1, std::memory_order_relaxed);
            }
        };
        chlog::logger_config cfg;
        cfg.pattern = "{msg}";
        cfg.parallel_sinks = false;
        chlog::logger logger(cfg);
        auto output = std::make_shared<counter>();
        logger.add_sink(output);
        const auto start = clock::now();
        if (pattern == "hex {:x}") {
            for (std::uint64_t i = 0; i < calls; ++i) logger.info("hex {:x}", i);
        } else if (pattern == "v {}") {
            for (std::uint64_t i = 0; i < calls; ++i) logger.info("v {}", i);
        } else throw std::invalid_argument("unknown integer format");
        const auto end = clock::now();
        logger.shutdown();
        bytes = output->count.load();
        if (bytes != calls || logger.stats().errors) throw std::runtime_error("integer delivery failed");
        return std::chrono::duration<double>(end - start).count();
    }
    renderer sink;
    sink.set_pattern(pattern);
    bytes = 0;
    if (mode == "own" || mode == "compile") {
        const auto start = clock::now();
        for (unsigned i = 0; i < calls; ++i) {
            if (mode == "compile") sink.set_pattern(pattern);
            auto out = sink.render(event);
            bytes += out.size();
            if (!out.empty()) bytes += static_cast<unsigned char>(out[i % out.size()]);
        }
        return std::chrono::duration<double>(clock::now() - start).count();
    }
    chlog::daily_file_sink daily(dir);
    daily.set_pattern(pattern);
    const auto start = clock::now();
    auto produce = [&](unsigned first, unsigned step) {
        auto record = event;
        for (unsigned i = first; i < calls; i += step) {
            if (mode == "tick" || mode == "threads_tick") record.ts += std::chrono::seconds(1);
            daily.log(record);
        }
    };
    if (mode == "threads" || mode == "threads_tick") {
        std::array<std::thread, 4> threads;
        for (unsigned i = 0; i < threads.size(); ++i) threads[i] = std::thread(produce, i, 4);
        for (auto& thread : threads) thread.join();
    } else produce(0, 1);
    daily.flush();
    const auto end = clock::now();
    for (const auto& file : std::filesystem::directory_iterator(dir))
        bytes += file.file_size();
    return std::chrono::duration<double>(end - start).count();
}
#else
#include <stdexcept>
using probe = double(const std::string&, const std::string&, std::size_t, unsigned,
                     const std::filesystem::path&, std::uintmax_t&);
extern "C" probe baseline, candidate;
int main(int argc, char** argv) {
    if (argc != 6) {
        std::cerr << "usage: pair MODE PATTERN PAYLOAD_BYTES CALLS ROUNDS\n";
        return 2;
    }
    const std::string mode = argv[1];
    if (mode != "own" && mode != "compile" && mode != "daily" && mode != "tick" &&
        mode != "threads" && mode != "threads_tick" && mode != "integer") return 2;
    auto pattern = std::string(argv[2]);
    if (pattern == "nested") pattern = std::string(8192, '{') + "msg}";
    const auto size = std::stoull(argv[3]);
    const unsigned calls = std::stoul(argv[4]), rounds = std::stoul(argv[5]);
    if (!calls || !rounds) return 2;
    const auto dir = std::filesystem::temp_directory_path() /
        ("chlog-r15-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(dir)) return 1;
    struct cleanup {
        std::filesystem::path dir;
        ~cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } clean{dir};
    const std::array<probe*, 3> probes{baseline, baseline, candidate};
    const std::array labels{"base", "control", "candidate"};
    std::uintmax_t expected = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        for (unsigned i = 0; i < probes.size(); ++i) {
            const auto slot = (round + (round % 2 ? 2 - i : i)) % 3;
            std::uintmax_t bytes;
            const auto run = dir / "batch";
            std::filesystem::create_directory(run);
            const auto seconds = probes[slot](mode, pattern, size, calls, run, bytes);
            if (!round && !i) expected = bytes;
            if (bytes != expected) throw std::runtime_error("different output counts");
            std::filesystem::remove_all(run);
            std::cout << mode << ',' << argv[2] << ',' << size << ',' << calls << ',' << round
                      << ',' << labels[slot] << ',' << seconds << ',' << bytes << '\n';
        }
    }
}
#endif
