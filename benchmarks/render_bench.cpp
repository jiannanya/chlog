#include <chlog/chlog.hpp>

#include <cstdlib>
#include <new>

#if defined(__GNUC__) && !defined(__clang__)
// The replacement new/delete pairs below deliberately use malloc/free.
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

// Counts C++ new calls/requested bytes, not process RSS or direct malloc calls
// (fmt's default memory-buffer allocator uses malloc in some versions).
namespace {
std::atomic<bool> track_allocations{false};
std::atomic<std::size_t> allocated_bytes{0};
std::atomic<std::size_t> allocation_count{0};
void account(std::size_t n) {
    if (track_allocations.load(std::memory_order_relaxed)) {
        allocated_bytes.fetch_add(n, std::memory_order_relaxed);
        allocation_count.fetch_add(1, std::memory_order_relaxed);
    }
}
}
void* operator new(std::size_t n) {
    if (void* p = std::malloc(n ? n : 1)) { account(n); return p; }
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void* operator new(std::size_t n, std::align_val_t alignment) {
#ifdef _WIN32
    void* p = _aligned_malloc(n ? n : 1, static_cast<std::size_t>(alignment));
#else
    void* p = nullptr;
    if (posix_memalign(&p, static_cast<std::size_t>(alignment), n ? n : 1) != 0) p = nullptr;
#endif
    if (!p) throw std::bad_alloc();
    account(n);
    return p;
}
void* operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
void operator delete(void* p, std::align_val_t) noexcept {
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}
void operator delete[](void* p, std::align_val_t a) noexcept { ::operator delete(p, a); }
void operator delete(void* p, std::size_t, std::align_val_t a) noexcept { ::operator delete(p, a); }
void operator delete[](void* p, std::size_t, std::align_val_t a) noexcept { ::operator delete(p, a); }

class render_sink final : public chlog::sink {
public:
    void log(const chlog::log_event& e) override { bytes += render(e).size(); }
    void buffered(const chlog::log_event& e) {
        chlog::detail::text_buffer buffer;
        render_to(e, buffer);
        buffer.push_back('\n');
        bytes += buffer.size();
    }
    std::size_t bytes = 0;
};

class count_sink final : public chlog::sink {
public:
    void log(const chlog::log_event&) override { ++count; }
    std::atomic<std::size_t> count{0};
};

class format_count_sink final : public chlog::view_sink {
public:
    void consume(const chlog::log_event_view& event) override { bytes += event.payload.size(); }
    std::size_t bytes = 0;
};

// Give each field size its own thread so the cold sample starts with an
// empty block list. Count only the log calls, including the first one.
int string_allocations() {
    bool valid = true;
    // 3 * 2728 + 8 is exactly the cache limit for the all-string case.
    for (bool mixed : {false, true}) for (auto size : {16u, 24u, 1024u, 2048u, 2727u, 2728u, 2729u, 4096u, 16384u}) {
        std::thread worker([&] {
            chlog::logger_config config;
            config.single_threaded = true;
            config.pattern = "{msg}";
            chlog::logger logger(config);
            auto output = std::make_shared<format_count_sink>();
            logger.add_sink(output);
            const std::string text(size, 'x');
            const std::string_view view = text;
            for (auto calls : {1u, 96u}) {
                output->bytes = 0;
                allocation_count = allocated_bytes = 0;
                track_allocations = true;
                for (unsigned i = 0; i < calls; ++i) {
                    if (mixed) logger.info("{}/{}/{}/{}/{}", text, 42, view, true, text);
                    else logger.info("a {} : {} / {}", text, view, text);
                }
                track_allocations = false;
                if (output->bytes != calls * (3 * size + (mixed ? 10 : 8)) || logger.stats().errors) valid = false;
                std::cout << (mixed ? "MIXED" : "STRINGS") << " field_size=" << size << " calls=" << calls
                          << " allocations=" << allocation_count << " allocated_bytes=" << allocated_bytes << '\n';
            }
        });
        worker.join();
    }
    return valid ? 0 : 1;
}

// Isolate the cost of initializing the ring from thread creation and shutdown.
int queue_initialization() {
    for (std::size_t capacity : {8u, 256u, 1000u, 16384u, 65536u}) {
        const auto calls = (std::min)(std::size_t{50000}, 8000000 / capacity);
        const auto start = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < calls; ++i) {
            chlog::detail::mpsc_ring<chlog::detail::queued_event> ring(capacity, nullptr);
            if (ring.ready() || ring.capacity() != capacity) return 1;
        }
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
        std::cout << "QUEUE_INIT capacity=" << capacity << " calls=" << calls
                  << " ns_per_ring=" << elapsed.count() * 1e9 / calls << '\n';
    }
    return 0;
}

// Each queued record owns a fresh payload. A reused destination would hide
// the cost of a second allocation when the suffix outgrows the first one.
int owned_allocations() {
    constexpr unsigned calls = 96;
    for (auto size : {3u, 22u, 40u, 120u, 1024u, 4096u, 16384u}) {
        const std::string value(size, 'x');
        const auto expected = "prefix " + value + " suffix";
        for (bool runtime : {false, true}) {
            allocation_count = allocated_bytes = 0;
            track_allocations = true;
            bool valid = true;
            for (unsigned i = 0; i < calls; ++i) {
                const auto result = runtime
                    ? chlog::detail::vformat_payload("prefix {} suffix", std::string_view(value))
                    : chlog::detail::format_payload("prefix {} suffix", value);
                if (result != expected) valid = false;
            }
            track_allocations = false;
            if (!valid) return 1;
            std::cout << "OWNED_FORMAT size=" << size << " runtime=" << runtime << " calls=" << calls
                      << " allocations=" << allocation_count << " allocated_bytes=" << allocated_bytes << '\n';
        }
    }
    return 0;
}

// Compare a fresh escaped string with the reusable sink buffer. Keep the
// reference encoder independent of the block and capacity heuristics.
int json_allocations() {
    constexpr unsigned calls = 96;
    for (auto size : {64u, 1024u, 4096u, 16384u}) {
        std::string input(size, 'x'), expected;
        for (std::size_t i = 0; i < size; ++i) {
            input[i] = static_cast<char>(i % 32);
            chlog::detail::append_json_escape(expected, static_cast<unsigned char>(input[i]));
        }
        for (bool owned : {false, true}) {
            const auto check = [&] {
                if (owned) return chlog::json_escape(input) == expected;
                chlog::detail::text_buffer buffer;
                chlog::detail::append_json_escaped(buffer, input);
                return buffer.view() == expected;
            };
            if (!check()) return 1;
            allocation_count = allocated_bytes = 0;
            track_allocations = true;
            bool valid = true;
            for (unsigned i = 0; i < calls; ++i) valid &= check();
            track_allocations = false;
            if (!valid) return 1;
            std::cout << "JSON size=" << size << " owned=" << owned << " calls=" << calls
                      << " allocations=" << allocation_count << " allocated_bytes=" << allocated_bytes << '\n';
        }
    }
    return 0;
}

// Measure only warmed sink calls. Preparing the event, flushing, and checking
// the delivered bytes stay outside the allocation counters.
int file_allocations(const std::filesystem::path& directory) {
    constexpr int warmup = 16, calls = 96;
    for (std::size_t size : {16384u, 131072u}) {
        const auto path = directory / std::to_string(size);
        chlog::rotating_file_sink sink(path, 1u << 30, 1);
        sink.set_pattern("{name}:{msg}");
        chlog::log_event event;
        event.name = "probe";
        event.payload.assign(size, 'x');
        for (int i = 0; i < warmup; ++i) sink.log(event);
        allocation_count = 0;
        allocated_bytes = 0;
        track_allocations = true;
        for (int i = 0; i < calls; ++i) sink.log(event);
        track_allocations = false;
        sink.flush();
        const auto bytes = std::filesystem::file_size(path);
        std::cout << "FILE size=" << size << " calls=" << calls << " allocations=" << allocation_count.load()
                  << " allocated_bytes=" << allocated_bytes.load() << " bytes=" << bytes << '\n';
        if (bytes != (size + event.name.size() + 2) * (warmup + calls)) return 1;
    }
    return 0;
}

// Compare requested C++ allocation bytes on both sides of the inline/file
// buffer boundaries. All setup and output verification are outside the window.
int pattern_allocations(const std::filesystem::path& directory) {
    constexpr unsigned calls = 96;
    chlog::log_event event;
    event.name = "worker";
    event.ts = std::chrono::system_clock::now();
    // Isolate descriptor storage from input ownership and rendered output.
    event.payload = "ready";
    for (const auto pattern : {"{name}", "{msg}!", "{name}:{msg}", "{msg}/{msg}",
                               "[{name}]{msg}", "{lvl}:{msg}", "{ts}:{lvl}:{msg}"}) {
        std::string input(pattern);
        allocation_count = allocated_bytes = 0;
        track_allocations = true;
        chlog::detail::compiled_pattern compiled(std::move(input));
        track_allocations = false;
        const auto rendered = compiled.render(event);
        std::cout << "COMPILE pattern=" << pattern << " allocations=" << allocation_count
                  << " allocated_bytes=" << allocated_bytes << " output_bytes=" << rendered.size() << '\n';
    }
    for (const std::size_t size : {8u, 16384u, 131072u}) {
        event.payload.assign(size, 'x');
        for (const auto pattern : {"literal", "{name}", "{name}:{msg}", "{msg}/{msg}"}) {
            render_sink sink;
            sink.set_pattern(pattern);
            sink.log(event);
            const auto expected = sink.bytes;
            allocation_count = allocated_bytes = 0;
            track_allocations = true;
            for (unsigned i = 0; i < calls; ++i) sink.log(event);
            track_allocations = false;
            if (sink.bytes != (calls + 1) * expected) return 1;
            std::cout << "OWN pattern=" << pattern << " size=" << size << " calls=" << calls
                      << " allocations=" << allocation_count << " allocated_bytes=" << allocated_bytes << '\n';
        }
        const auto dir = directory / std::to_string(size);
        chlog::daily_file_sink sink(dir);
        sink.set_pattern("{name}:{msg}");
        for (unsigned i = 0; i < 16; ++i) sink.log(event);
        allocation_count = allocated_bytes = 0;
        track_allocations = true;
        for (unsigned i = 0; i < calls; ++i) sink.log(event);
        track_allocations = false;
        sink.flush();
        const auto bytes = std::filesystem::file_size(dir / (chlog::date_string(event.ts) + ".log"));
        if (bytes != (calls + 16) * (size + event.name.size() + 2)) return 1;
        std::cout << "DAILY size=" << size << " calls=" << calls
                  << " allocations=" << allocation_count << " allocated_bytes=" << allocated_bytes << '\n';
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--queue-init") return queue_initialization();
    if (argc == 2 && std::string_view(argv[1]) == "--string-allocations") return string_allocations();
    if (argc == 2 && std::string_view(argv[1]) == "--owned-allocations") return owned_allocations();
    if (argc == 2 && std::string_view(argv[1]) == "--json-allocations") return json_allocations();
    const auto directory = std::filesystem::temp_directory_path() /
        ("chlog-allocation-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(directory)) throw std::runtime_error("benchmark directory exists");
    struct cleanup { std::filesystem::path path; ~cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } clean{directory};
    if (argc == 2 && std::string_view(argv[1]) == "--file-allocations") return file_allocations(directory);
    if (argc == 2 && std::string_view(argv[1]) == "--pattern-allocations") return pattern_allocations(directory);
    const auto iterations = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 100000;
    {
        chlog::logger_config config;
        config.single_threaded = true; config.pattern = "{msg}";
        chlog::logger logger(config);
        auto output = std::make_shared<format_count_sink>(); logger.add_sink(output);
        const std::string message(1024, 'x');
        allocation_count = allocated_bytes = 0; track_allocations = true;
        for (std::uint64_t i = 0; i < iterations; ++i) logger.info("[{:>1028}]", message);
        track_allocations = false;
        std::cout << "PADDED_FORMAT payload=1024 iterations=" << iterations
                  << " allocations=" << allocation_count << " allocated_bytes=" << allocated_bytes << '\n';
        if (allocation_count || output->bytes != iterations * 1030) return 1;
    }
    for (std::size_t capacity : {4096u, 65536u}) {
        chlog::detail::file_writer file(capacity);
        file.open(directory / std::to_string(capacity));
        const std::string payload(5000, 'x');
        allocation_count = allocated_bytes = 0; track_allocations = true;
        file.write("x", 1);
        track_allocations = false;
        std::cout << "FILE_BUFFER capacity=" << capacity << " phase=initial allocations=" << allocation_count
                  << " allocated_bytes=" << allocated_bytes << '\n';
        if (allocation_count != 1 || allocated_bytes != 4096) return 1;
        allocation_count = allocated_bytes = 0; track_allocations = true;
        file.write(payload.data(), payload.size());
        track_allocations = false;
        std::cout << "FILE_BUFFER capacity=" << capacity << " phase=growth allocations=" << allocation_count
                  << " allocated_bytes=" << allocated_bytes << '\n';
        if (allocated_bytes != (capacity > 4096 ? capacity : 0)) return 1;
        file.close();
    }
    // The complete record adds 15 bytes. Exercise the last reusable byte
    // of the 8 KiB block and the first byte beyond it.
    for (auto size : {64u, 1024u, 8177u, 8178u, 16384u}) {
        chlog::logger_config config;
        config.single_threaded = true;
        config.pattern = "{msg}";
        chlog::logger logger(config);
        auto output = std::make_shared<format_count_sink>();
        logger.add_sink(output);
        const std::string message(size, 'x');
        for (int i = 0; i < 4; ++i) logger.info("[{:>{}}] {:08x}", message, size + 4, 42);
        output->bytes = 0;
        allocation_count = allocated_bytes = 0;
        track_allocations = true;
        for (std::uint64_t i = 0; i < iterations; ++i) logger.info("[{:>{}}] {:08x}", message, size + 4, 42);
        track_allocations = false;
        std::cout << "FORMAT payload=" << size << " iterations=" << iterations
                  << " allocations=" << allocation_count.load() << " allocated_bytes=" << allocated_bytes.load()
                  << " bytes=" << output->bytes << '\n';
        if (output->bytes != iterations * (size + 15) || logger.stats().errors != 0) return 1;
    }
    for (const auto pattern : {"{msg}", "[{date} {time}.{ms}][{lvl}][{name}] {msg}", "{json}"}) {
        render_sink output;
        output.set_thread_safe(false);
        output.set_pattern(pattern);
        chlog::log_event e;
        e.ts = std::chrono::system_clock::now();
        e.tid = std::this_thread::get_id();
        e.name = "render-bench";
        e.payload = "message with a moderately long payload for rendering";
        for (int i = 0; i < 1000; ++i) output.log(e);
        allocated_bytes = 0;
        allocation_count = 0;
        track_allocations = true;
        const auto start = std::chrono::steady_clock::now();
        for (std::uint64_t i = 0; i < iterations; ++i) { e.seq = i; output.log(e); }
        const auto end = std::chrono::steady_clock::now();
        track_allocations = false;
        std::cout << "RENDER pattern=" << pattern << " iterations=" << iterations
                  << " seconds=" << std::chrono::duration<double>(end - start).count()
                  << " allocations=" << allocation_count.load() << " bytes=" << output.bytes << '\n';
        for (auto payload : {128u, 1024u}) {
            e.payload.assign(payload, 'x');
            // Warm-up outside the window: the first long record allocates (and
            // may grow in several steps for the json renderer), every later one
            // reuses the retained block. The counters below show the steady
            // state, so the contract is now exactly zero allocations per record.
            e.seq = 0;
            output.buffered(e);
            allocation_count = 0;
            allocated_bytes = 0;
            track_allocations = true;
            const auto buffered_start = std::chrono::steady_clock::now();
            for (std::uint64_t i = 0; i < iterations; ++i) { e.seq = i; output.buffered(e); }
            const auto buffered_end = std::chrono::steady_clock::now();
            track_allocations = false;
            // Rendering a record longer than the inline area no longer costs one
            // allocation per call: the block is retained per thread, so the
            // steady state allocates nothing at all, for every payload size and
            // pattern. The check still fails a return to per-call allocation,
            // which is what the previous rounds asserted. Print before checking
            // so a build with the old behaviour still reports its numbers.
            const bool within_budget = allocation_count == 0 && allocated_bytes == 0;
            std::cout << "BUFFER pattern=" << pattern << " payload=" << payload << " iterations=" << iterations
                      << " seconds=" << std::chrono::duration<double>(buffered_end - buffered_start).count()
                      << " allocations=" << allocation_count.load() << " allocated_bytes=" << allocated_bytes.load()
                      << " bytes=" << output.bytes << '\n';
            if (!within_budget) return 1;
        }
    }
    chlog::logger_config cfg;
    cfg.async.enabled = true;
    cfg.async.queue_capacity = 65536;
    allocated_bytes = 0;
    allocation_count = 0;
    track_allocations = true;
    chlog::logger logger(cfg);
    // Include the worker's batch storage; shutdown synchronizes its initialization.
    logger.shutdown();
    track_allocations = false;
    std::cout << "MEMORY queue_capacity=65536 allocated_bytes=" << allocated_bytes.load()
              << " allocations=" << allocation_count.load() << '\n';

    cfg.name = std::string(128, 'n');
    cfg.pattern = "{name} {msg}";
    cfg.async.drop_when_full = false;
    chlog::logger named(cfg);
    auto output = std::make_shared<count_sink>();
    named.add_sink(output);
    named.info("warmup");
    while (output->count == 0) std::this_thread::yield();
    allocated_bytes = 0;
    allocation_count = 0;
    track_allocations = true;
    for (std::uint64_t i = 0; i < iterations; ++i) named.info("message");
    named.shutdown();
    track_allocations = false;
    std::cout << "ASYNC_NAME iterations=" << iterations << " allocated_bytes=" << allocated_bytes.load()
              << " allocations=" << allocation_count.load() << " processed=" << output->count.load() << '\n';

    for (std::size_t count : {16u, 256u, 1024u}) {
        chlog::logger_config registration;
        registration.async.enabled = false;
        registration.parallel_sinks = false;
        registration.pattern = "{msg}";
        chlog::logger registered(registration);
        std::vector<std::shared_ptr<count_sink>> outputs;
        outputs.reserve(count);
        allocated_bytes = 0;
        allocation_count = 0;
        track_allocations = true;
        for (std::size_t i = 0; i < count; ++i) {
            auto added = std::make_shared<count_sink>();
            registered.add_sink(added);
            outputs.push_back(std::move(added));
        }
        track_allocations = false;
        std::cout << "REGISTRATION sinks=" << count << " allocated_bytes=" << allocated_bytes.load()
                  << " allocations=" << allocation_count.load() << '\n';
        registered.info("all sinks");
        registered.shutdown();
        for (auto& added : outputs) if (added->count != 1) return 1;
    }

    for (bool async : {false, true}) {
        chlog::logger_config full;
        full.single_threaded = !async;
        full.async.enabled = async;
        full.async.queue_capacity = 65536;
        full.async.drop_when_full = false;
        full.parallel_sinks = false;
        full.flush_on_level = chlog::level::off;
        chlog::logger end_to_end(full);
        auto rendered = std::make_shared<render_sink>();
        end_to_end.add_sink(rendered);
        const auto start = std::chrono::steady_clock::now();
        for (std::uint64_t i = 0; i < iterations; ++i) end_to_end.info("message with a moderately long payload {}", i);
        end_to_end.shutdown();
        const auto end = std::chrono::steady_clock::now();
        std::cout << "END_TO_END case=" << (async ? "async_pattern" : "sync_pattern")
                  << " iterations=" << iterations << " seconds=" << std::chrono::duration<double>(end - start).count()
                  << " bytes=" << rendered->bytes << '\n';
    }
}
