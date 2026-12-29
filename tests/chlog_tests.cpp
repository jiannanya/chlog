#include <chlog/chlog.hpp>

#include <bit>
#include <future>
#include <limits>
#include <set>

using namespace std::chrono_literals;

struct custom_value { int value; };
struct nested_value { chlog::logger* inner; std::string_view text; };
#if defined(CHLOG_USE_FMT)
template <> struct fmt::formatter<custom_value> : fmt::formatter<int> {
#else
template <> struct std::formatter<custom_value> : std::formatter<int> {
#endif
    template <class Context> auto format(const custom_value& value, Context& context) const {
        return formatter<int>::format(value.value, context);
    }
};

#if defined(CHLOG_USE_FMT)
template <> struct fmt::formatter<nested_value> : fmt::formatter<std::string_view> {
#else
template <> struct std::formatter<nested_value> : std::formatter<std::string_view> {
#endif
    template <class Context> auto format(const nested_value& value, Context& context) const {
        value.inner->info("inner [{:>3100}]", std::string(3000, 'i'));
        return formatter<std::string_view>::format(value.text, context);
    }
};

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error( \
    std::string(__FILE__) + ":" + std::to_string(__LINE__) + " check failed: " #expr); } while (false)

template <class F> void expect_throw(F f) {
    bool threw = false;
    try { f(); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
}

struct recording_sink : chlog::sink {
    std::mutex mutex;
    std::vector<chlog::log_event> events;
    std::vector<std::string> lines;
    std::atomic<std::size_t> flushes{0};
    std::string format(const chlog::log_event& e) const { return render(e); }
    std::string buffered(const chlog::log_event& e) const {
        chlog::detail::text_buffer output;
        render_to(e, output);
        return std::string(output.data(), output.size());
    }
    void append(const chlog::log_event_view& e, std::string& output) const { render_to(e, output); }
    void log(const chlog::log_event& e) override {
        // Exercise both output APIs during concurrent pattern replacement.
        auto line = e.seq & 1 ? buffered(e) : render(e);
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(e);
        lines.push_back(std::move(line));
    }
    void flush() override { ++flushes; }
};

struct counter_sink : chlog::sink {
    std::atomic<std::size_t> count{0}, flushes{0};
    void log(const chlog::log_event&) override { ++count; }
    void flush() override { ++flushes; }
};

template <class Base>
struct legacy_builtin_sink : Base {
    using Base::Base;
    std::size_t owning_calls = 0;
    void log(const chlog::log_event& e) override { ++owning_calls; Base::log(e); }
};

struct recording_view_sink : chlog::view_sink {
    std::mutex mutex;
    std::vector<chlog::log_event> events;
    unsigned required_metadata() const noexcept override { return all_metadata; }
    void consume(const chlog::log_event_view& e) override {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(e.own());
    }
};

struct blocked_sink : counter_sink {
    std::binary_semaphore entered{0}, proceed{0};
    void log(const chlog::log_event&) override {
        if (count.fetch_add(1) == 0) { entered.release(); proceed.acquire(); }
    }
    void wait_entered() { CHECK(entered.try_acquire_for(5s)); }
};

chlog::logger_config config() {
    chlog::logger_config cfg;
    cfg.pattern = "{msg}";
    cfg.level = chlog::level::trace;
    cfg.parallel_sinks = false;
    cfg.flush_on_level = chlog::level::off;
    return cfg;
}

void formatting() {
    {
        chlog::log_event event;
        event.payload = std::string("a\0b", 3);
        event.name = "worker";
        for (const auto& [pattern, expected] : std::vector<std::pair<std::string, std::string>>{
                 {"", ""}, {"{{unknown}{}", "{{unknown}{}"}, {"{{msg}", "{" + event.payload},
                 {"{{name}{missing}{", "{worker{missing}{"},
                 {"{name}/{name}:{msg}{msg}", "worker/worker:" + event.payload + event.payload},
                 {std::string(8192, '{') + "msg}", std::string(8191, '{') + event.payload}}) {
            chlog::detail::compiled_pattern compiled(pattern);
            std::string out = "prefix";
            compiled.render_to(event, out);
            CHECK(out == "prefix" + expected);
        }
        // The short and general compilers must agree about literal spans,
        // trailing payloads and combined calendar fields.
        event.ts = std::chrono::system_clock::time_point{} - 1ms;
        const auto stamp = std::string(chlog::detail::cached_timestamp(event.ts), 23);
        for (const auto& [pattern, expected] : std::vector<std::pair<std::string, std::string>>{
                 {"{msg}", event.payload}, {"{name}", "worker"}, {"{msg} {msg}", event.payload + " " + event.payload},
                 {"{name}{msg}", "worker" + event.payload}, {"{name}:::{msg}", "worker:::" + event.payload},
                 {"[{name}] {msg}", "[worker] " + event.payload},
                 {"{unknown}:{msg}/{msg}", "{unknown}:" + event.payload + "/" + event.payload},
                 {std::string("{name}\0{msg}", 12), std::string("worker\0", 7) + event.payload},
                 {"{name}:{msg}!", "worker:" + event.payload + "!"},
                 {"{name}::::{msg}", "worker::::" + event.payload}, {"{msg}::{name}", event.payload + "::worker"},
                 {"prefix {msg} tail", "prefix " + event.payload + " tail"},
                 {"prefix {msg}", "prefix " + event.payload}, {"{msg} end", event.payload + " end"},
                 {"[{name}] tail", "[worker] tail"}, {"{name} end", "worker end"},
                 {std::string("a\0{msg}", 7), std::string("a\0", 2) + event.payload},
                 {"{unknown}::{name}", "{unknown}::worker"}, {"{name}{{msg}", "worker{" + event.payload},
                 {"{date} {time}.{ms}", stamp}, {"{name}/{date} {time}.{ms}", "worker/" + stamp},
                 {"{date}/{time}", stamp.substr(0, 10) + "/" + stamp.substr(11, 8)},
                 {"{time} {ms}", stamp.substr(11, 8) + " " + stamp.substr(20)},
                 {"{ts}::{msg}", stamp + "::" + event.payload},
                 {"{name}{bad}{msg}{", "worker{bad}" + event.payload + "{"}}) {
            const chlog::detail::compiled_pattern compiled(pattern);
            CHECK(compiled.render(event) == expected);
            chlog::detail::file_line line;
            compiled.render_to(event, line);
            CHECK(std::string(line.view()) + std::string(line.payload_tail) == expected);
            if (pattern == "{msg}" || pattern == "prefix {msg}" ||
                pattern == "[{name}] {msg}" || pattern == "{msg} {msg}")
                CHECK(line.payload_tail.data() == event.payload.data());
            chlog::detail::text_buffer text;
            compiled.render_to(event, text);
            CHECK(text.view() == expected);
        }
        // Appending to the owning field must survive reallocation of that field.
        {
            chlog::log_event same;
            const std::string original(160, 'q');
            same.payload = same.name = original;
            chlog::detail::compiled_pattern("{msg} end").render_to(same, same.payload);
            chlog::detail::compiled_pattern("{name} end").render_to(same, same.name);
            CHECK(same.payload == original + original + " end");
            CHECK(same.name == original + original + " end");
            same.payload = original;
            chlog::detail::compiled_pattern("{msg}/{msg}").render_to(same, same.payload);
            const auto before_tail = original + original + "/";
            CHECK(same.payload == before_tail + before_tail);
        }
        // Cross the stack staging boundary and several vector reallocations.
        for (int count : {1, 10, 11, 12, 13, 15, 16, 17, 23, 24, 25, 48, 129}) {
            for (const char* prefix : {"", "prefix:"}) {
                std::string pattern = prefix, expected = prefix;
                for (int i = 0; i < count; ++i) {
                    pattern += "{name}{unknown}/";
                    expected += "worker{unknown}/";
                }
                pattern += "{msg}";
                expected += event.payload;
                chlog::detail::compiled_pattern compiled(pattern);
                CHECK(compiled.render(event) == expected);
                chlog::detail::text_buffer buffer;
                compiled.render_to(event, buffer);
                CHECK(buffer.view() == expected);
                chlog::detail::file_line line;
                compiled.render_to(event, line);
                CHECK(std::string(line.view()) + std::string(line.payload_tail) == expected);
            }
        }
    }
    {
        const std::array<std::string, 5> patterns{
            "[{date} {time}.{ms}][{lvl}][{name}] {msg}",
            "[{date} {time}.{ms}][{lvl}][tid={tid}][{name}] {msg}",
            "{msg}", "{json}", "custom:{msg}"};
        chlog::log_event event;
        event.ts = std::chrono::system_clock::time_point{} - 1ms;
        event.lvl = chlog::level::error;
        event.tid = std::this_thread::get_id();
        event.name = "name"; event.payload = std::string("x\0y", 3);
        recording_sink renderer;
        std::set<std::string> allowed;
        for (const auto& pattern : patterns) {
            const chlog::detail::compiled_pattern reference(pattern);
            const auto expected = reference.render(event);
            renderer.set_pattern(pattern);
            CHECK(renderer.format(event) == expected && renderer.buffered(event) == expected);
            allowed.insert(expected);
        }
        std::atomic<bool> valid{true};
        auto render = [&] {
            for (int i = 0; i < 2000; ++i)
                if (!allowed.contains(renderer.format(event)) || !allowed.contains(renderer.buffered(event))) valid = false;
        };
        std::thread first(render), second(render);
        for (int i = 0; i < 2000; ++i) renderer.set_pattern(patterns[i % patterns.size()]);
        first.join(); second.join();
        CHECK(valid);
    }
    {
        // Built-in defaults render into owned strings, contiguous buffers and
        // a file prefix with a borrowed payload. Exercise each storage boundary.
        chlog::log_event event;
        event.ts = std::chrono::system_clock::time_point{} - 1234ms;
        event.tid = std::this_thread::get_id();
        const auto check = [&]<bool ThreadId> {
            const chlog::detail::compiled_pattern reference(ThreadId
                ? "[{ts}][{lvl}][tid={tid}][{name}] {msg}" : "[{ts}][{lvl}][{name}] {msg}");
            for (auto name : {0u, 16u, 192u, 2048u}) for (auto size : {0u, 128u, 2048u, 8193u}) {
                event.name.assign(name, 'n');
                if (name) event.name[name / 2] = '\0';
                event.payload.assign(size, 'p');
                if (size) event.payload[size / 2] = '\0';
                for (auto level : {chlog::level::trace, chlog::level::debug, chlog::level::info, chlog::level::warn,
                                   chlog::level::error, chlog::level::critical, chlog::level::off,
                                   static_cast<chlog::level>(-1)}) {
                    event.lvl = level;
                    std::string owned = "prefix";
                    chlog::detail::text_buffer buffered;
                    buffered += owned;
                    chlog::detail::file_line split;
                    split += owned;
                    const auto expected = owned + reference.render(event);
                    chlog::detail::render_default_to<ThreadId>(event, owned);
                    chlog::detail::render_default_to<ThreadId>(event, buffered);
                    chlog::detail::render_default_to<ThreadId>(event, split);
                    CHECK(owned == expected && buffered.view() == expected);
                    CHECK(split.view() == std::string_view(expected).substr(0, expected.size() - size));
                    CHECK(split.payload_tail == event.payload);
                }
            }
        };
        check.template operator()<true>();
        check.template operator()<false>();
    }
    {
        std::ostringstream captured;
        struct restore_stream {
            std::streambuf* previous;
            ~restore_stream() { std::cout.rdbuf(previous); }
        } restore{std::cout.rdbuf(captured.rdbuf())};
        for (bool threaded : {false, true}) for (bool color : {false, true}) {
            chlog::console_sink console(color ? chlog::console_sink::style::color : chlog::console_sink::style::plain);
            console.set_pattern("{msg}");
            console.set_thread_safe(threaded);
            chlog::log_event event;
            event.lvl = chlog::level::info;
            for (auto size : {0u, 128u, 511u, 512u, 1024u}) {
                captured.str("");
                event.payload.assign(size, 'x');
                if (size) event.payload[size / 2] = '\0';
                console.log(event);
                console.flush();
                CHECK(captured.str() == (color ? "\x1b[32m" : "") + event.payload + (color ? "\x1b[0m\n" : "\n"));
            }
        }
    }
    // Every byte value at each possible alignment, including short tails. The
    // expected control escapes are the JSON specification's canonical forms.
    const std::array<std::string_view, 32> controls = {
        "\\u0000", "\\u0001", "\\u0002", "\\u0003", "\\u0004", "\\u0005", "\\u0006", "\\u0007",
        "\\b", "\\t", "\\n", "\\u000B", "\\f", "\\r", "\\u000E", "\\u000F",
        "\\u0010", "\\u0011", "\\u0012", "\\u0013", "\\u0014", "\\u0015", "\\u0016", "\\u0017",
        "\\u0018", "\\u0019", "\\u001A", "\\u001B", "\\u001C", "\\u001D", "\\u001E", "\\u001F"};
    const auto append_reference = [&](std::string& out, unsigned char c) {
        if (c < 32) out += controls[c];
        else if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else out += static_cast<char>(c);
    };
    // Short JSON fields may share an append with the next key. A special
    // byte at any position must still be escaped, including at word boundaries.
    for (unsigned length = 1; length <= 33; ++length) {
        for (unsigned offset = 0; offset < length; ++offset) {
            for (unsigned char c : {0u, 31u, 34u, 92u, 128u, 255u}) {
                std::string input(length, 'a'), expected = "prefix";
                input[offset] = static_cast<char>(c);
                for (unsigned char byte : input) append_reference(expected, byte);
                expected += "\"}";
                chlog::detail::text_buffer buffer;
                buffer += "prefix";
                std::string owned = "prefix";
                chlog::detail::append_json_field(buffer, input, "\"}");
                chlog::detail::append_json_field(owned, input, "\"}");
                CHECK(buffer.view() == expected && owned == expected);
            }
        }
    }
    for (std::size_t offset = 0; offset < 80; ++offset) for (unsigned byte = 0; byte < 256; ++byte) {
        const std::string prefix(offset, 'a');
        const std::string raw(1, static_cast<char>(byte));
        const std::string escaped = byte < 32 ? std::string(controls[byte])
                                  : byte == '"' ? "\\\"" : byte == '\\' ? "\\\\" : raw;
        // The long suffix keeps even the shortest prefix in a full SIMD block.
        for (auto suffix : {"", "abcdefghijk",
                            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"}) {
            CHECK(chlog::json_escape(prefix + raw + suffix) == prefix + escaped + suffix);
            chlog::detail::text_buffer buffer;
            buffer += "existing:";
            chlog::detail::append_json_escaped(buffer, prefix + raw + suffix);
            CHECK(buffer.view() == "existing:" + prefix + escaped + suffix);
        }
    }
    {
        std::string raw, expected = "prefix:";
        for (unsigned i = 0; i < 4096; ++i) {
            const auto byte = i % 256;
            raw += static_cast<char>(byte);
            append_reference(expected, static_cast<unsigned char>(byte));
        }
        chlog::detail::text_buffer buffer;
        buffer += "prefix:";
        chlog::detail::append_json_escaped(buffer, raw);
        CHECK(buffer.view() == expected);
        CHECK("prefix:" + chlog::json_escape(raw) == expected);
    }
    // Exercise the packed mask across 16-byte lanes, including the transition
    // from eight sparse escapes to a dense block and a final partial block.
    for (unsigned count : {1u, 7u, 8u, 9u}) {
        std::string raw(195, 'x'), expected;
        constexpr std::size_t offsets[] = {0, 7, 15, 16, 31, 32, 48, 63, 17};
        for (std::size_t block : {0u, 128u})
            for (unsigned j = 0; j < count; ++j)
                raw[block + offsets[j]] = static_cast<char>(j);
        raw.back() = '"';
        for (unsigned char c : raw) append_reference(expected, c);
        chlog::detail::text_buffer buffer;
        buffer += "before";
        chlog::detail::append_json_escaped(buffer, raw);
        CHECK(buffer.view() == "before" + expected);
        CHECK(chlog::json_escape(raw) == expected);
    }
    // Look up every possible byte inside a dense block, including UTF-8 bytes.
    for (unsigned byte = 0; byte < 256; ++byte) {
        std::string raw(64, '\n');
        raw[31] = static_cast<char>(byte);
        std::string expected;
        for (unsigned char c : raw) append_reference(expected, c);
        CHECK(chlog::json_escape(raw) == expected);
        chlog::detail::text_buffer buffer;
        chlog::detail::append_json_escaped(buffer, raw);
        CHECK(buffer.view() == expected);
    }
    // The final eight-byte store in a maximally expanded block uses both
    // scratch bytes. Check its boundary next to plain, sparse and short tails.
    {
        const std::string dense(64, '\x01');
        const std::string plain(128, 'p');
        std::string escaped;
        for (unsigned i = 0; i < dense.size(); ++i) escaped += controls[1];
        const auto input = dense + plain + '"' + plain.substr(1, 63) + dense + '\\';
        const auto expected = escaped + plain + "\\\"" + plain.substr(1, 63) + escaped + "\\\\";
        chlog::detail::text_buffer buffer;
        const std::string prefix(2000, 'x');
        buffer += prefix;
        chlog::detail::append_json_escaped(buffer, input);
        CHECK(buffer.view() == prefix + expected);
        CHECK(chlog::json_escape(input) == expected);
    }
    // The last packed store can touch two scratch bytes beyond the 384
    // output bytes. Exercise both sides of that boundary and a growing tail.
    for (auto room : {384u, 385u, 386u, 387u}) {
        for (auto length : {64u, 385u, 386u, 387u, 4097u}) {
            const std::string prefix(chlog::detail::text_buffer::inline_capacity - room, 'p');
            std::string raw(length, '\x01');
            for (std::size_t i = 64; i < length; ++i) raw[i] = static_cast<char>(i);
            std::string expected;
            for (unsigned char c : raw) append_reference(expected, c);
            chlog::detail::text_buffer buffer;
            buffer += prefix;
            chlog::detail::append_json_escaped(buffer, raw);
            buffer += "end";
            CHECK(buffer.view() == prefix + expected + "end");
            CHECK(chlog::json_escape(raw) == expected);
            const auto hint = chlog::detail::json_reserve_hint(raw);
            CHECK(hint == raw.size() || hint == expected.size());
            chlog::log_event event;
            event.payload = raw;
            CHECK(chlog::detail::render_json(event).ends_with("\"msg\":\"" + expected + "\"}"));
        }
    }
    recording_sink buffer_test;
    chlog::log_event buffer_event;
    buffer_event.name = "buffer";
    buffer_event.lvl = chlog::level::warn;
    for (auto size : {0u, 1u, 127u, 500u, 511u, 512u, 513u, 1024u, 65536u}) {
        buffer_event.payload.assign(size, 'x');
        if (size) buffer_event.payload[size / 2] = '\0';
        for (auto pattern : {"{msg}", "{json}", "{date} {time}.{ms} [{name}] {msg} {msg} {unknown}"}) {
            buffer_test.set_pattern(pattern);
            const auto expected = buffer_test.format(buffer_event);
            CHECK(buffer_test.buffered(buffer_event) == expected);
            std::string appended = "prefix:";
            buffer_test.append({buffer_event.ts, buffer_event.lvl, buffer_event.tid, buffer_event.name,
                                buffer_event.payload, buffer_event.seq, buffer_event.loc}, appended);
            CHECK(appended == "prefix:" + expected);
        }
    }
    for (int mode = 0; mode < 4; ++mode) {
        auto view_cfg = config();
        view_cfg.single_threaded = mode == 0;
        view_cfg.async.enabled = mode == 2;
        view_cfg.parallel_sinks = mode == 3;
        chlog::logger viewed(view_cfg);
        auto captured = std::make_shared<recording_view_sink>(); viewed.add_sink(captured);
        std::string input(4096, 'x'); input[17] = '\0';
        const auto expected = input;
        CHLOG_INFO(viewed, "{}", input);
        input.assign("changed");
        viewed.info("custom {}", custom_value{19});
        viewed.info("escaped {{braces}}");
        viewed.info(std::string_view("broken {"), 1);
        viewed.log_raw(chlog::level::info, "{literal}");
        viewed.flush();
        CHECK(captured->events.size() == 5);
        CHECK(captured->events.at(0).payload == expected);
        CHECK(captured->events.at(0).name == view_cfg.name);
        CHECK(captured->events.at(0).loc.line() != 0);
        CHECK(captured->events.at(1).payload == "custom 19");
        CHECK(captured->events.at(2).payload == "escaped {braces}");
        CHECK(captured->events.at(3).payload == "broken {");
        CHECK(captured->events.at(4).payload == "{literal}");
        CHECK(viewed.stats().errors == 1 && viewed.stats().enqueued == 5 && viewed.stats().dequeued == 5);
        // Adding a legacy sink changes dispatch without changing either API.
        auto legacy = std::make_shared<recording_sink>(); viewed.add_sink(legacy);
        viewed.info("mixed sinks"); viewed.shutdown();
        CHECK(legacy->events.at(0).payload == "mixed sinks");
        CHECK(captured->events.at(5).payload == "mixed sinks");
    }
    // A sink added later must see the original spelling, even after switching
    // between a built-in pattern, a custom pattern and an empty one.
    {
        struct inspecting_sink : recording_sink {
            const std::string& pattern() const { return pattern_; }
        };
        chlog::logger_config settings;
        settings.parallel_sinks = false;
        chlog::logger configured(settings);
        // A failed first registration consumed its by-value argument.
        // The next sink must still receive the complete default.
        struct rejecting_sink : recording_sink {
            void set_pattern(std::string) override { throw std::runtime_error("rejected"); }
        };
        expect_throw([&] { configured.add_sink(std::make_shared<rejecting_sink>()); });
        auto first = std::make_shared<inspecting_sink>();
        configured.add_sink(first);
        CHECK(first->pattern() == settings.pattern);
        auto second = std::make_shared<inspecting_sink>();
        configured.add_sink(second);
        CHECK(second->pattern() == settings.pattern);
        for (const auto& pattern : std::vector<std::string>{
                 std::string(2048, 'p') + "{msg}", "[{date} {time}.{ms}][{lvl}][{name}] {msg}",
                 "", settings.pattern, "{msg}", settings.pattern + "!", settings.pattern}) {
            configured.set_pattern(pattern);
            auto next = std::make_shared<inspecting_sink>();
            configured.add_sink(next);
            CHECK(first->pattern() == pattern && second->pattern() == pattern && next->pattern() == pattern);
        }
    }
    // Standalone sinks must render the default before any set_pattern call.
    recording_sink standalone;
    chlog::log_event standalone_event;
    standalone_event.name = "standalone";
    standalone_event.payload = "default pattern";
    standalone_event.lvl = chlog::level::info;
    CHECK(standalone.format(standalone_event).find("[INFO][standalone] default pattern") != std::string::npos);
    standalone.set_thread_safe(false);
    CHECK(standalone.format(standalone_event).find("[INFO][standalone] default pattern") != std::string::npos);
    auto cfg = config();
    cfg.single_threaded = true;
    chlog::logger logger(cfg);
    auto output = std::make_shared<recording_sink>();
    logger.add_sink(output);
    logger.info("value {} {:04}", 42, 7);
    std::string runtime = "runtime {} {}";
    logger.info(runtime, std::string("temporary"), 9);
    logger.info(std::string_view("invalid {"), 1);
    logger.log_raw(chlog::level::info, "{file} {line} {func} {msg}");
    CHECK(output->lines.at(0) == "value 42 0007");
    CHECK(output->lines.at(1) == "runtime temporary 9");
    CHECK(output->lines.at(2) == "invalid {");
    CHECK(output->lines.at(3) == "{file} {line} {func} {msg}");
    CHECK(logger.stats().errors == 1);

    logger.set_pattern("[{name}] {msg}|{file}:{line}|{unknown}");
    const auto line = std::source_location::current().line() + 1;
    CHLOG_INFO(logger, "literal {{line}} {{func}}");
    CHECK(output->events.back().loc.line() == line);
    CHECK(output->events.back().name == cfg.name);
    CHECK(output->lines.back().find("literal {line} {func}|") != std::string::npos);
    CHECK(output->lines.back().ends_with("|{unknown}"));
    logger.set_pattern("{msg}");
    logger.info("metadata disabled");
    CHECK(output->events.back().name.empty());
    CHECK(output->events.back().ts == std::chrono::system_clock::time_point{});

    logger.set_level(chlog::level::off);
    logger.log(chlog::level::off, "off");
    logger.log_at_no_loc(chlog::level::critical, "filtered");
    CHECK(logger.stats().enqueued == 6);
    logger.set_level(chlog::level::trace);
    output->set_level(chlog::level::off);
    logger.critical("sink filtered");
    CHECK(output->events.size() == 6);
    CHECK(logger.stats().enqueued == 7);
    logger.shutdown();
    const auto flushed = logger.stats().flushed;
    logger.shutdown();
    logger.info("after stop");
    CHECK(logger.stats().enqueued == 7);
    CHECK(logger.stats().flushed == flushed);

    recording_sink renderer;
    chlog::log_event e;
    e.name = "quoted\"\\\n\t";
    e.payload = std::string("\0\x01\x1f", 3) + "\b\f\n\r\t\\\"";
    renderer.set_pattern("{json}");
    auto json = renderer.format(e);
    CHECK(json.find("\"name\":\"quoted\\\"\\\\\\n\\t\"") != std::string::npos);
    CHECK(json.find("\\u0000\\u0001\\u001F\\b\\f\\n\\r\\t\\\\\\\"") != std::string::npos);
    CHECK(json.find('\n') == std::string::npos);
    e.ts = std::chrono::system_clock::time_point{} - 1ms;
    renderer.set_pattern("[{date} {time}.{ms}]|{date} {time}.{ms}|{unknown}");
    const auto calendar = chlog::make_timestamp(e.ts);
    CHECK(renderer.format(e) == "[" + calendar + "]|" + calendar + "|{unknown}");
    CHECK(renderer.buffered(e) == "[" + calendar + "]|" + calendar + "|{unknown}");
    CHECK(chlog::make_timestamp(e.ts).ends_with(".999"));
    // A date-only query for another second must invalidate the cached digits,
    // even when the next full timestamp has the same millisecond fraction.
    const auto later = e.ts + 2s;
    const auto later_date = chlog::date_string(later);
    CHECK(chlog::make_timestamp(later) == later_date + " " + chlog::time_string(later) + ".999");
    CHECK(chlog::make_timestamp(later - 1ms).ends_with(".998"));
    CHECK(chlog::make_timestamp(e.ts) == calendar);
    CHECK(chlog::make_timestamp((std::chrono::system_clock::time_point::max)()).size() == 23);
    CHECK(chlog::make_timestamp((std::chrono::system_clock::time_point::min)()).size() == 23);
    renderer.set_pattern("{ms}|{time}|{date}|{ts}|{lvl}|{tid}");
    CHECK(renderer.format(e).starts_with("999|"));
    renderer.set_pattern("");
    CHECK(renderer.format(e).empty());

    chlog::logger custom(config());
    auto custom_output = std::make_shared<recording_sink>(); custom.add_sink(custom_output);
    custom.info("custom {}", custom_value{123});
    custom.info(std::string("runtime custom {}"), custom_value{456});
    const char* runtime_pointer = "pointer {}";
    custom.info(runtime_pointer, 789);
    CHECK(custom_output->lines.at(0) == "custom 123");
    CHECK(custom_output->lines.at(1) == "runtime custom 456");
    CHECK(custom_output->lines.at(2) == "pointer 789");
    custom.info("plain literal");
    custom.info("{{}} {{escaped}}");
    custom.info(std::string("plain runtime"));
    custom.info(std::string("{{runtime}}"));
    custom.info(std::string("lone }"));
    CHECK(custom_output->lines.at(3) == "plain literal");
    CHECK(custom_output->lines.at(4) == "{} {escaped}");
    CHECK(custom_output->lines.at(5) == "plain runtime");
    CHECK(custom_output->lines.at(6) == "{runtime}");
    CHECK(custom_output->lines.at(7) == "lone }");
    CHECK(custom.stats().errors == 1);
    for (bool views : {false, true}) for (bool async : {false, true}) {
        auto string_config = config(); string_config.async.enabled = async; string_config.async.drop_when_full = false;
        chlog::logger strings(string_config);
        auto owned = std::make_shared<recording_sink>();
        auto viewed = std::make_shared<recording_view_sink>();
        strings.add_sink(views ? std::static_pointer_cast<chlog::sink>(viewed)
                               : std::static_pointer_cast<chlog::sink>(owned));
        std::string argument = "preserved";
        strings.info("{}", std::move(argument));
        CHECK(argument == "preserved");
        strings.info(std::string("{}"), std::string_view(argument));
        strings.info("{:>9.3}", std::string("hello"));
        strings.info("{{{}}}", std::string("world"));
        strings.info("{}", std::string{});
        std::string large(4096, 'x');
        large[1024] = '\0';
        const auto expected = large;
        strings.info("{}", std::move(large));
        CHECK(large == expected);
        strings.info(std::string_view("{}"), std::string_view(large));
        large.assign(large.size(), 'z');
        strings.shutdown();
        const auto& events = views ? viewed->events : owned->events;
        CHECK(events.size() == 7);
        CHECK(events[0].payload == "preserved" && events[1].payload == "preserved");
        CHECK(events[2].payload == "      hel" && events[3].payload == "{world}");
        CHECK(events[4].payload.empty() && strings.stats().errors == 0);
        CHECK(events[5].payload == expected && events[6].payload == expected);
    }
}

void queue_tests() {
    // Reuse the same slots with different levels and name flags. The
    // publication tag must not truncate either the level or the event ID.
    for (std::size_t cap : {2u, 7u, 12u, 257u}) {
        chlog::detail::mpsc_ring<chlog::detail::queued_event> ring(cap, nullptr);
        std::vector<chlog::detail::queued_event> batch;
        const auto location = std::source_location::current();
        const int levels[] = {0, 3, 6, -1, (std::numeric_limits<int>::min)(), (std::numeric_limits<int>::max)()};
        for (int round = 0; round < 24; ++round) {
            const auto level = static_cast<chlog::level>(levels[round / 2 % 6]);
            for (std::size_t i = 0; i < cap; ++i) {
                chlog::detail::queued_event event;
                event.lvl = level;
                event.capture_name = (round + i) % 2 != 0;
                event.seq = UINT64_MAX - i;
                event.payload.assign(i % 2 ? 120 : 8, static_cast<char>(round));
                event.tid = std::this_thread::get_id();
                event.loc = location;
                CHECK(ring.try_push(std::move(event)));
            }
            CHECK(ring.ready());
            chlog::detail::queued_event extra;
            extra.payload.assign(100, 'x');
            CHECK(!ring.try_push(std::move(extra)) && extra.payload == std::string(100, 'x'));
            batch.clear();
            CHECK(ring.pop_batch(batch, 1) == 1);
            CHECK(ring.pop_batch(batch, cap) == cap - 1);
            CHECK(!ring.ready());
            for (std::size_t i = 0; i < cap; ++i) {
                CHECK(batch[i].lvl == level && batch[i].capture_name == ((round + i) % 2 != 0));
                CHECK(batch[i].seq == UINT64_MAX - i && batch[i].loc.line() == location.line());
                CHECK(batch[i].tid == std::this_thread::get_id());
                CHECK(batch[i].payload == std::string(i % 2 ? 120 : 8, static_cast<char>(round)));
            }
        }
        chlog::detail::queued_event last;
        last.payload.assign(4096, 'z');
        CHECK(ring.try_push(std::move(last))); // destroyed while still queued
    }
    for (std::size_t cap : {0u, 1u, 2u, 3u, 4u, 6u, 7u, 10u, 12u, 16u, 24u, 25u, 48u, 63u, 96u, 128u, 257u}) {
        chlog::detail::queue_wait wait;
        chlog::detail::mpsc_ring<std::string> ring(cap, &wait);
        CHECK(ring.capacity() == std::max<std::size_t>(2, cap));
        std::vector<std::string> batch;
        batch.reserve(ring.capacity());
        for (int round = 0; round < 200; ++round) {
            for (std::size_t i = 0; i < ring.capacity(); ++i) CHECK(ring.try_push(std::to_string(i)));
            std::string untouched = "full";
            CHECK(!ring.try_push(std::move(untouched)));
            CHECK(untouched == "full");
            CHECK(ring.size_relaxed() == ring.capacity());
            batch.clear();
            CHECK(ring.pop_batch(batch, ring.capacity()) == ring.capacity());
            for (std::size_t i = 0; i < batch.size(); ++i) CHECK(batch[i] == std::to_string(i));
            CHECK(ring.size_relaxed() == 0);
        }
        // After draining a backlog, a partial batch must still return when
        // no more producers arrive. Check append order through the idle transition.
        batch.clear();
        CHECK(ring.try_push("first") && ring.try_push("second"));
        CHECK(ring.pop_batch(batch, ring.capacity()) == 2);
        CHECK(ring.try_push("last"));
        CHECK(ring.pop_batch(batch, ring.capacity()) == 1);
        CHECK(ring.pop_batch(batch, ring.capacity()) == 0);
        CHECK((batch == std::vector<std::string>{"first", "second", "last"}));
        for (std::size_t i = 0; i < ring.capacity(); ++i) CHECK(ring.try_push(std::string("x")));
        auto blocked = std::async(std::launch::async, [&] { return ring.push_blocking(std::string("cancelled")); });
        CHECK(blocked.wait_for(10ms) == std::future_status::timeout);
        ring.signal_stop();
        ring.signal_stop();
        CHECK(blocked.wait_for(5s) == std::future_status::ready);
        CHECK(!blocked.get());
    }
    expect_throw([] { chlog::dual_queue<std::string> q((std::numeric_limits<std::size_t>::max)()); });
    expect_throw([] { (void)chlog::detail::round_up_pow2((std::numeric_limits<std::size_t>::max)()); });
    chlog::dual_queue<std::string> q(13);
    CHECK(q.capacity() == 13);
    CHECK(q.try_push(std::string("low"), 1));
    for (int i = 0; i < 3; ++i) CHECK(q.try_push(std::string("high"), 3));
    std::vector<std::string> batch;
    q.pop_batch(batch, 1);
    q.pop_batch(batch, 1);
    CHECK(batch.at(0) == "high");
    CHECK(batch.at(1) == "low");
    chlog::dual_queue<std::string> fifo(3, false);
    CHECK(fifo.capacity() == 3);
    CHECK(fifo.try_push(std::string("low"), 1));
    CHECK(fifo.try_push(std::string("high"), 3));
    batch.clear();
    fifo.pop_batch(batch, 3);
    CHECK(batch.at(0) == "low" && batch.at(1) == "high");

    {
        // A timeout must not leave a wakeup for the next wait. Wait for
        // the consumer to arm, then publish data or request shutdown.
        chlog::detail::queue_wait wait;
        std::atomic<bool> ready{false};
        const auto available = [&] { return ready.load(chlog::detail::queue_check_order); };
        for (int i = 0; i < 16; ++i) {
            wait.wait_for_data(i % 2 ? 1ms : 0ms, available);
            CHECK(!wait.sleeping.load());
            auto parked = std::async(std::launch::async, [&] { wait.wait_for_data(5s, available); });
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (!wait.sleeping.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            CHECK(wait.sleeping.load());
            if (i == 15) {
                wait.signal_stop();
                wait.signal_stop();
            } else {
                ready.store(true, chlog::detail::queue_publish_order);
                wait.notify_data();
            }
            CHECK(parked.wait_for(2s) == std::future_status::ready);
            parked.get();
            CHECK(!wait.sleeping.load());
            ready.store(false);
        }
    }

    // Repeatedly cross the empty/park/publication boundary without polling the queue.
    chlog::dual_queue<std::string> wake(4);
    std::binary_semaphore consumed{0};
    std::thread consumer([&] {
        std::vector<std::string> values;
        for (int i = 0; i < 3000; ++i) {
            while (!wake.pop_batch(values, 1)) wake.wait_for_data(1s);
            CHECK(values.back() == std::to_string(i));
            values.clear();
            consumed.release();
        }
    });
    for (int i = 0; i < 3000; ++i) {
        CHECK(wake.push_blocking(std::to_string(i), 1));
        CHECK(consumed.try_acquire_for(2s));
    }
    consumer.join();
    wake.signal_stop();

    // Exercise producers joining/leaving the full-queue wait while the consumer
    // alternates single-slot releases and batches. Also covers shared waiters
    // on the two weighted rings, whose space epochs are shared.
    for (bool weighted : {false, true}) {
        chlog::dual_queue<std::string> bounded(4, weighted);
        std::vector<std::thread> writers;
        for (int t = 0; t < 4; ++t) writers.emplace_back([&, t] {
            for (int i = 0; i < 1000; ++i)
                CHECK(bounded.push_blocking(std::to_string(t * 1000 + i), t % 2 ? 3 : 1));
        });
        std::set<std::string> received;
        std::vector<std::string> values;
        std::size_t records = 0;
        while (records < 4000) {
            values.clear();
            if (!bounded.pop_batch(values, records % 3 + 1)) {
                bounded.wait_for_data(100ms);
                continue;
            }
            records += values.size();
            received.insert(values.begin(), values.end());
            if (records % 17 == 0) std::this_thread::yield();
        }
        for (auto& writer : writers) writer.join();
        CHECK(received.size() == 4000);
        CHECK(bounded.size_relaxed() == 0);
    }

    chlog::dual_queue<std::string> stopping(4, false);
    for (int i = 0; i < 4; ++i) CHECK(stopping.try_push(std::string("occupied"), 1));
    std::vector<std::future<bool>> blocked_writers;
    for (int i = 0; i < 6; ++i) blocked_writers.push_back(std::async(std::launch::async, [&] {
        std::string pending = "preserved";
        const bool accepted = stopping.push_blocking(std::move(pending), 1);
        CHECK(pending == "preserved");
        return accepted;
    }));
    for (auto& writer : blocked_writers) CHECK(writer.wait_for(10ms) == std::future_status::timeout);
    stopping.signal_stop();
    for (auto& writer : blocked_writers) {
        CHECK(writer.wait_for(5s) == std::future_status::ready);
        CHECK(!writer.get());
    }
}

void async_tests() {
    // Repeatedly join/leave the completion wait while an active worker crosses
    // the last-record boundary. Concurrent flushers must all be notified, and
    // returning from a flush covers that caller's previously submitted record.
    for (bool weighted : {false, true}) {
        auto cfg = config();
        cfg.async.enabled = true;
        cfg.async.queue_capacity = 7;
        cfg.async.batch_max = 1;
        cfg.async.drop_when_full = false;
        cfg.async.weighted_queue = weighted;
        cfg.async.flush_every = 0ms;
        chlog::logger logger(cfg);
        struct progress_sink : chlog::view_sink {
            std::array<std::atomic<int>, 4> last{};
            void consume(const chlog::log_event_view& e) override {
                const auto producer = static_cast<std::size_t>(e.payload[0] - '0');
                int sequence = 0;
                std::from_chars(e.payload.data() + 2, e.payload.data() + e.payload.size(), sequence);
                last[producer].store(sequence, std::memory_order_release);
            }
        };
        auto output = std::make_shared<progress_sink>();
        logger.add_sink(output);
        std::atomic<bool> valid{true};
        std::vector<std::thread> producers;
        for (int t = 0; t < 4; ++t) producers.emplace_back([&, t] {
            for (int i = 1; i <= 500; ++i) {
                logger.log(t % 2 ? chlog::level::warn : chlog::level::info, "{}:{}", t, i);
                logger.flush();
                if (output->last[t].load(std::memory_order_acquire) != i) valid = false;
            }
        });
        for (auto& producer : producers) producer.join();
        logger.shutdown();
        CHECK(valid && logger.stats().enqueued == 2000 && logger.stats().dequeued == 2000);
        CHECK(logger.stats().errors == 0 && logger.stats().dropped == 0);
    }
    for (const auto weighted : {false, true}) {
        auto cfg = config();
        cfg.async.enabled = true;
        cfg.async.queue_capacity = 7;
        cfg.async.batch_max = 0;
        cfg.async.drop_when_full = false;
        cfg.async.weighted_queue = weighted;
        cfg.async.flush_every = 0ms;
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>();
        logger.add_sink(output);
        std::vector<std::thread> producers;
        for (int t = 0; t < 4; ++t) producers.emplace_back([&, t] {
            for (int i = 0; i < 1000; ++i)
                logger.log(i % 3 ? chlog::level::info : chlog::level::warn, "{}:{}", t, i);
        });
        for (auto& producer : producers) producer.join();
        logger.flush();
        CHECK(output->events.size() == 4000);
        std::set<std::string> distinct(output->lines.begin(), output->lines.end());
        CHECK(distinct.size() == 4000);
        CHECK(logger.stats().dequeued == 4000);
        CHECK(logger.stats().enqueued == 4000);
        CHECK(logger.stats().queue_size == 0);
        CHECK(logger.stats().dropped == 0);
        CHECK(output->flushes == 1);
        // Exercise owned heap payloads through repeated small-queue wraparound,
        // including embedded NUL and caller mutation after submission.
        std::string payload(8192, 'x'); payload[100] = '\0';
        for (int i = 0; i < 32; ++i) logger.info("{}:{}", payload, i);
        payload.assign("caller reused its buffer");
        logger.info(std::string("invalid {"));
        logger.flush();
        const std::string expected = std::string(100, 'x') + '\0' + std::string(8091, 'x');
        for (int i = 0; i < 32; ++i)
            CHECK(output->events.at(4000 + i).payload == expected + ':' + std::to_string(i));
        CHECK(output->events.at(4032).payload == "invalid {");
        CHECK(logger.stats().errors == 1);
        CHECK(logger.stats().dequeued == 4033);
        logger.shutdown();
        logger.info("after shutdown");
        CHECK(logger.stats().enqueued == 4033);
    }

    auto cfg = config();
    cfg.async.enabled = true;
    cfg.async.queue_capacity = 4;
    cfg.async.flush_every = 0ms;
    chlog::logger logger(cfg);
    auto slow = std::make_shared<blocked_sink>();
    logger.add_sink(slow);
    logger.info("first");
    slow->wait_entered();
    logger.info("second");
    logger.info("third");
    logger.info("dropped");
    logger.warn("reserved capacity");
    CHECK(logger.stats().dropped == 1);
    auto flush1 = std::async(std::launch::async, [&] { logger.flush(); });
    auto flush2 = std::async(std::launch::async, [&] { logger.flush(); });
    CHECK(flush1.wait_for(20ms) == std::future_status::timeout);
    CHECK(flush2.wait_for(20ms) == std::future_status::timeout);
    slow->proceed.release();
    CHECK(flush1.wait_for(5s) == std::future_status::ready);
    CHECK(flush2.wait_for(5s) == std::future_status::ready);
    flush1.get(); flush2.get();
    CHECK(slow->count == 4);
    CHECK(logger.stats().dequeued == 4);
    logger.shutdown();

    cfg.async.flush_every = 5ms;
    chlog::logger periodic(cfg);
    auto output = std::make_shared<counter_sink>();
    periodic.add_sink(output);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (output->flushes == 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    CHECK(output->flushes > 0);

    cfg.name = std::string(256, 'n'); cfg.pattern = "{name}|{msg}";
    chlog::logger named(cfg);
    auto recorded = std::make_shared<recording_sink>(); named.add_sink(recorded);
    CHLOG_INFO(named, "captured");
    named.flush();
    CHECK(recorded->events.at(0).name == cfg.name);
    CHECK(recorded->lines.at(0) == cfg.name + "|captured");
    named.set_pattern("{msg}");
    named.info("unnamed"); named.flush();
    CHECK(recorded->events.at(1).name.empty());
    named.set_pattern("{name}|{msg}");
    named.info("restored"); named.shutdown();
    CHECK(recorded->events.at(2).name == cfg.name);

    // Direct queue construction must preserve producer metadata, payload
    // ownership, sequence numbers and formatting failure recovery in both sink
    // interfaces. Cross the small-string and long-string boundaries repeatedly.
    for (bool views : {false, true}) {
        auto direct_cfg = config();
        direct_cfg.name = std::string(80, 'n');
        direct_cfg.pattern = "{name}|{msg}";
        direct_cfg.async.enabled = true;
        direct_cfg.async.drop_when_full = false;
        direct_cfg.async.weighted_queue = false;
        direct_cfg.async.queue_capacity = 3;
        direct_cfg.async.batch_max = 1;
        chlog::logger direct(direct_cfg);
        auto owned = std::make_shared<recording_sink>();
        auto viewed = std::make_shared<recording_view_sink>();
        direct.add_sink(views ? std::static_pointer_cast<chlog::sink>(viewed) : owned);
        std::vector<std::string> expected;
        const auto loc = std::source_location::current();
        const auto start = std::chrono::system_clock::now();
        for (auto size : {0u, 1u, 15u, 16u, 22u, 23u, 128u, 1024u}) {
            std::string message(size, 'x');
            if (size) message[size / 2] = '\0';
            expected.push_back(message);
            direct.log_at(chlog::level::info, loc, "{}", std::move(message));
            CHECK(message == expected.back());
            message.assign("caller reused storage");
        }
        const std::string_view broken = "{:>2048} {missing}";
        direct.log_at(chlog::level::warn, loc, broken, "partial");
        expected.emplace_back(broken);
        direct.log_at(chlog::level::info, loc, "{}:{}", 7, custom_value{8});
        expected.emplace_back("7:8");
        direct.shutdown();
        const auto finish = std::chrono::system_clock::now();
        const auto& events = views ? viewed->events : owned->events;
        CHECK(events.size() == expected.size());
        for (std::size_t i = 0; i < events.size(); ++i) {
            const auto& event = events[i];
            CHECK(event.payload == expected[i] && event.seq == i);
            CHECK(event.name == direct_cfg.name && event.tid == std::this_thread::get_id());
            CHECK(event.loc.line() == loc.line());
            CHECK(event.ts >= start && event.ts <= finish);
        }
        CHECK(events[8].lvl == chlog::level::warn);
        CHECK(direct.stats().errors == 1 && direct.stats().dropped == 0);
        CHECK(direct.stats().enqueued == expected.size() && direct.stats().dequeued == expected.size());
    }
}

void parallel_tests() {
    // Freeing one slot cannot admit a producer waiting for a whole chunk.
    // Stop must release every remaining producer, even with a full ring.
    {
        chlog::detail::task_queue tasks(2);
        std::array<chlog::detail::sink_task, 2> input{}, output{};
        CHECK(tasks.push_batch(input.data(), 2) == 2);
        auto push = [&] { return tasks.push_batch(input.data(), 2); };
        auto pending = std::async(std::launch::async, push);
        CHECK(tasks.pop_batch(output.data(), 1) == 1);
        const auto partial = pending.wait_for(10ms);
        CHECK(tasks.pop_batch(output.data(), 1, 1) == 1);
        tasks.finish_batch(1);
        const auto ready = pending.wait_for(5s);
        if (ready != std::future_status::ready) tasks.stop();
        CHECK(partial == std::future_status::timeout && ready == std::future_status::ready);
        CHECK(pending.get() == 2);
        auto first = std::async(std::launch::async, push);
        auto second = std::async(std::launch::async, push);
        const auto blocked = first.wait_for(10ms);
        tasks.stop();
        CHECK(blocked == std::future_status::timeout);
        CHECK(first.get() == 0 && second.get() == 0);
        CHECK(tasks.pop_batch(output.data(), 2) == 2);
        tasks.finish_batch(2);
        CHECK(tasks.outstanding() == 0);
    }
    // A single push can wake one worker. If each caller takes only one
    // task, the rest must still be handed off without a second push.
    {
        chlog::detail::task_queue tasks(4);
        std::array<chlog::detail::sink_task, 4> batch{};
        std::array<std::future<std::size_t>, 4> workers;
        for (auto& worker : workers) {
            worker = std::async(std::launch::async, [&] {
                chlog::detail::sink_task out{};
                return tasks.pop_batch(&out, 1);
            });
        }
        CHECK(tasks.push_batch(batch.data(), batch.size()) == batch.size());
        for (auto& worker : workers) {
            const bool ready = worker.wait_for(5s) == std::future_status::ready;
            if (!ready) tasks.stop(); // Release the other futures before unwinding.
            CHECK(ready);
            CHECK(worker.get() == 1);
        }
        CHECK(tasks.outstanding() == batch.size());
        auto first = std::async(std::launch::async, [&] { tasks.wait_idle(); });
        auto second = std::async(std::launch::async, [&] { tasks.wait_idle(); });
        tasks.finish_batch(3);
        CHECK(first.wait_for(10ms) == std::future_status::timeout);
        CHECK(second.wait_for(10ms) == std::future_status::timeout);
        tasks.finish_batch(1);
        first.get();
        second.get();
        tasks.stop();
    }
    // Split one record over multiple worker batches, including a partial
    // final batch, while preserving one completion and level flush per record.
    {
        auto many = config();
        many.parallel_sinks = true;
        many.sink_pool_size = 3;
        many.sink_queue_capacity = 67;
        many.flush_on_level = chlog::level::error;
        chlog::logger fanout(many);
        std::vector<std::shared_ptr<counter_sink>> sinks;
        for (unsigned i = 0; i < 131; ++i) {
            sinks.push_back(std::make_shared<counter_sink>());
            fanout.add_sink(sinks.back());
        }
        for (int i = 0; i < 64; ++i) fanout.error("event {}", i);
        fanout.flush();
        CHECK(fanout.stats().dequeued == 64 && fanout.stats().flushed == 65);
        for (const auto& output : sinks) CHECK(output->count == 64 && output->flushes == 65);
    }
    // Uneven batches cross both ends of a non-power-of-two task ring. Retiring
    // the preceding batch must unblock an idle barrier even after stop, without
    // another producer or a separate finish_batch call.
    {
        chlog::detail::task_queue tasks(5);
        std::array<chlog::detail::parallel_job, 7> jobs;
        std::array<chlog::detail::sink_task, 7> input{}, output{};
        for (std::size_t i = 0; i < input.size(); ++i) input[i].job = &jobs[i];
        CHECK(tasks.push_batch(input.data(), 3) == 3);
        CHECK(tasks.pop_batch(output.data(), 2) == 2);
        CHECK(output[0].job == &jobs[0] && output[1].job == &jobs[1]);
        CHECK(tasks.push_batch(input.data() + 3, 4) == 4);
        CHECK(tasks.pop_batch(output.data(), 4, 2) == 4);
        for (std::size_t i = 0; i < 4; ++i) CHECK(output[i].job == &jobs[i + 2]);
        CHECK(tasks.pending() == 1 && tasks.outstanding() == 5);
        auto idle = std::async(std::launch::async, [&] { tasks.wait_idle(); });
        CHECK(idle.wait_for(20ms) == std::future_status::timeout);
        tasks.stop();
        CHECK(tasks.pop_batch(output.data(), 4, 4) == 1);
        CHECK(output[0].job == &jobs[6]);
        CHECK(idle.wait_for(20ms) == std::future_status::timeout);
        CHECK(tasks.pop_batch(output.data(), 4, 1) == 0);
        CHECK(idle.wait_for(5s) == std::future_status::ready);
        CHECK(tasks.outstanding() == 0);
    }
    auto cfg = config();
    cfg.parallel_sinks = true;
    cfg.sink_pool_size = 2;
    cfg.sink_queue_capacity = 3;
    chlog::logger logger(cfg);
    auto one = std::make_shared<recording_sink>();
    auto two = std::make_shared<recording_sink>();
    logger.add_sink(one); logger.add_sink(two);
    for (int i = 0; i < 500; ++i) logger.info("{} {}", std::string(1000, 'x'), i);
    logger.flush();
    CHECK(one->events.size() == 500 && two->events.size() == 500);
    CHECK(logger.stats().enqueued == 500 && logger.stats().dequeued == 500);
    CHECK(logger.stats().queue_size == 0);
    logger.set_flush_on(chlog::level::error);
    logger.error("flush on error");
    logger.flush();
    CHECK(one->flushes >= 3 && two->flushes >= 3);
    const auto first_flushes = one->flushes.load();
    const auto second_flushes = two->flushes.load();
    for (int i = 0; i < 96; ++i)
        logger.log(i % 8 == 0 ? chlog::level::error : chlog::level::info, "reuse {}", i);
    logger.flush();
    CHECK(one->flushes == first_flushes + 13 && two->flushes == second_flushes + 13);
    logger.shutdown();

    // Auto mode: one destination is written by the caller; the pool engages
    // when a second sink makes fan-out real.
    {
        auto auto_cfg = config();
        auto_cfg.parallel_sinks = true;
        auto_cfg.sink_pool_size = 0;
        chlog::logger auto_logger(auto_cfg);
        auto first = std::make_shared<counter_sink>();
        auto_logger.add_sink(first);
        for (int i = 0; i < 100; ++i) auto_logger.info("inline {}", i);
        CHECK(auto_logger.stats().queue_size == 0);
        auto second = std::make_shared<counter_sink>();
        auto_logger.add_sink(second);
        for (int i = 0; i < 100; ++i) auto_logger.info("pooled {}", i);
        auto_logger.flush();
        CHECK(first->count == 200 && second->count == 100);
        CHECK(auto_logger.stats().enqueued == 200 && auto_logger.stats().dequeued == 200);
        auto_logger.shutdown();
    }
    // An explicit pool size keeps even a single destination on the pool: the
    // caller returns while the sink is still inside its callback.
    {
        auto forced_cfg = config();
        forced_cfg.parallel_sinks = true;
        forced_cfg.sink_pool_size = 1;
        chlog::logger forced_logger(forced_cfg);
        auto gated = std::make_shared<blocked_sink>();
        forced_logger.add_sink(gated);
        auto producer = std::async(std::launch::async, [&] { forced_logger.info("first"); });
        gated->wait_entered();
        CHECK(producer.wait_for(200ms) == std::future_status::ready);
        gated->proceed.release();
        forced_logger.flush();
        CHECK(gated->count.load() == 1);
        forced_logger.shutdown();
    }
    // A flush must wait for a record that is still being written even when
    // newer records complete first. A barrier built only from a count of
    // completed records would pass as soon as enough later records finish.
    {
        auto barrier_cfg = config();
        barrier_cfg.parallel_sinks = true;
        barrier_cfg.sink_pool_size = 4;
        barrier_cfg.sink_queue_capacity = 32;
        chlog::logger blocked_logger(barrier_cfg);
        auto fast = std::make_shared<counter_sink>();
        auto gated = std::make_shared<blocked_sink>();
        blocked_logger.add_sink(gated);
        blocked_logger.add_sink(fast);
        for (int i = 0; i < 4; ++i) blocked_logger.info("early {}", i);
        gated->wait_entered();
        auto flushed = std::async(std::launch::async, [&] { blocked_logger.flush(); });
        // Give the flush thread time to enter the barrier, then let newer
        // records finish while the gated record is still in flight.
        std::this_thread::sleep_for(50ms);
        for (int i = 0; i < 16; ++i) blocked_logger.info("late {}", i);
        std::this_thread::sleep_for(50ms);
        CHECK(flushed.wait_for(0ms) == std::future_status::timeout);
        gated->proceed.release();
        CHECK(flushed.wait_for(5s) == std::future_status::ready);
        CHECK(gated->count.load() == 20 && fast->count.load() == 20);
        blocked_logger.shutdown();
    }

    chlog::thread_pool pool(1, 1);
    std::binary_semaphore entered{0}, proceed{0};
    CHECK(pool.enqueue([&] { entered.release(); proceed.acquire(); }));
    CHECK(entered.try_acquire_for(5s));
    CHECK(pool.enqueue([] { throw std::runtime_error("task failure"); }));
    auto blocked = std::async(std::launch::async, [&] { return pool.enqueue([] {}); });
    CHECK(blocked.wait_for(20ms) == std::future_status::timeout);
    CHECK(pool.queue_size() == 1);
    proceed.release();
    CHECK(blocked.wait_for(5s) == std::future_status::ready);
    CHECK(blocked.get());
    pool.wait_idle();
    pool.shutdown();
    CHECK(!pool.enqueue([] {}));
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    CHECK(input.good());
    return {std::istreambuf_iterator<char>(input), {}};
}

void file_tests() {
    const auto dir = std::filesystem::current_path() /
        ("chlog-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    struct cleanup { std::filesystem::path dir; ~cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); } } clean{dir};
    for (std::size_t capacity : {1u, 3u, 4096u, 65536u, 131072u}) {
        std::string expected;
        const auto path = dir / ("buffer-boundaries-" + std::to_string(capacity) + ".log");
        {
            chlog::detail::file_writer output(capacity);
            output.open(path);
            // A small pending block followed by a write of the entire target
            // capacity must not copy the remainder into the old small buffer.
            output.write("p", 1); expected += 'p';
            const std::string large(capacity, 'q');
            output.write(large.data(), large.size()); expected += large;
            for (auto count : {0u, 1u, 4094u, 1u, 1u, 4096u, 4097u, 0u, 131072u, 3u}) {
                std::string bytes(count, '\0');
                for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i % 251);
                output.write(bytes.data(), bytes.size());
                expected += bytes;
            }
            output.flush();
            CHECK(read_file(path) == expected);
            output.close(); output.open(path);
            output.write_line("reopened"); expected += "reopened\n";
            // Destruction must drain the last partial block.
        }
        CHECK(read_file(path) == expected);
    }
    {
        const auto path = dir / "plain-line-lengths.log";
        chlog::detail::file_writer output(4096);
        output.open(path);
        std::string expected;
        for (std::size_t length = 0; length <= 260; ++length) {
            std::string line(length, '\0');
            for (std::size_t i = 0; i < length; ++i) line[i] = static_cast<char>(i);
            output.write_line(line);
            expected += line;
            expected += '\n';
        }
        output.close();
        CHECK(read_file(path) == expected);
    }
    // Mix split writes without intervening flushes. Exercise a fresh file, a
    // pending prefix with insufficient room, exact capacity and direct writes.
    {
        const auto path = dir / "split-boundaries.log";
        chlog::detail::file_writer output(65536);
        output.open(path);
        std::string expected;
        for (auto length : {131072u, 3u, 16384u, 65527u, 65535u, 65536u, 131072u, 0u,
                            2041u, 2042u, 4095u, 8192u, 8193u}) {
            std::string payload(length, 'x');
            if (length) payload.back() = '\0';
            chlog::detail::file_line line;
            line += "prefix:";
            line.payload_tail = payload;
            output.write_line(line);
            expected += "prefix:" + payload + '\n';
        }
        output.close();
        CHECK(read_file(path) == expected);
    }
    // A split record can allocate the file buffer or grow it while an
    // earlier line is still pending. Check both lines including embedded NULs.
    for (auto length : {0u, 2048u, 4087u, 4088u, 4096u, 8192u, 16384u}) {
        const auto path = dir / ("split-first-" + std::to_string(length));
        chlog::detail::file_writer output;
        output.open(path);
        chlog::detail::file_line line;
        line += "prefix:";
        const std::string payload(length, '\0');
        line.payload_tail = payload;
        output.write_line(line);
        const std::string second(12000, 'y');
        chlog::detail::file_line next;
        next += "prefix:";
        next.payload_tail = second;
        output.write_line(next);
        output.close();
        CHECK(read_file(path) == "prefix:" + payload + "\nprefix:" + second + "\n");
    }
    // A trailing payload can be written separately from the rendered prefix.
    // Compare complete files with the ordinary renderer across buffer drains,
    // exact rotation boundaries, pattern changes and embedded NULs.
    for (bool thread_safe : {false, true}) {
        const auto path = dir / (thread_safe ? "prefix-mt.log" : "prefix-st.log");
        constexpr std::size_t limit = 29;
        chlog::rotating_file_sink output(path, limit, 1, 13);
        output.set_thread_safe(thread_safe);
        recording_sink reference;
        chlog::log_event event;
        event.name = "test"; event.ts = std::chrono::system_clock::time_point{} - 1ms;
        std::string current, previous;
        for (auto pattern : {"[{date} {time}.{ms}][{name}] {msg}", "{ts}{msg}", "{msg}:{msg}",
                             "{msg}:tail", "{name}{msg}", "{msg}", "{json}",
                             "[{date} {time}.{ms}][{lvl}][{name}] {msg}"}) {
            output.set_pattern(pattern);
            reference.set_pattern(pattern);
            for (auto length : {0u, 4u, 9u, 12u, 24u, 12u, 8192u, 8193u}) {
                event.payload.assign(length, 'x');
                if (length) event.payload[length / 2] = '\0';
                const auto line = reference.format(event) + '\n';
                if (!current.empty() && current.size() + line.size() > limit) {
                    previous = current;
                    current.clear();
                }
                current += line;
                output.log(event);
                output.flush();
                CHECK(read_file(path) == current);
                if (!previous.empty()) CHECK(read_file(path.string() + ".1") == previous);
            }
        }
    }
    expect_throw([] { chlog::detail::file_writer writer(0); });
    expect_throw([&] { chlog::rotating_file_sink output(dir / "zero.log", 100, 1, 0); });
    expect_throw([&] { chlog::daily_file_sink output(dir / "zero-daily", 0); });
    expect_throw([&] { chlog::json_sink output(dir / "zero-json.log", 0); });
    {
        auto verify_legacy = [&](auto output) {
            CHECK(!output->uses_views());
            chlog::log_event_view event;
            event.ts = std::chrono::system_clock::now();
            event.payload = "direct borrowed call";
            output->log_view(event);
            chlog::logger logger(config());
            logger.add_sink(output);
            logger.info("legacy callback");
            logger.shutdown();
            CHECK(output->owning_calls == 2);
        };
        verify_legacy(std::make_shared<legacy_builtin_sink<chlog::rotating_file_sink>>(dir / "derived.log", 4096, 1));
        verify_legacy(std::make_shared<legacy_builtin_sink<chlog::daily_file_sink>>(dir / "derived-daily"));
        verify_legacy(std::make_shared<legacy_builtin_sink<chlog::json_sink>>(dir / "derived-json.log"));
        std::ostringstream captured;
        struct restore_stream {
            std::streambuf* previous;
            ~restore_stream() { std::cout.rdbuf(previous); }
        } restore{std::cout.rdbuf(captured.rdbuf())};
        verify_legacy(std::make_shared<legacy_builtin_sink<chlog::console_sink>>());
        CHECK(captured.str().find("legacy callback") != std::string::npos);
    }
    for (int mode = 0; mode < 4; ++mode) {
        const auto path = dir / ("borrowed-" + std::to_string(mode) + ".log");
        auto cfg = config(); cfg.single_threaded = mode == 0;
        cfg.async.enabled = mode == 2; cfg.parallel_sinks = mode == 3;
        chlog::logger logger(cfg);
        auto output = std::make_shared<chlog::rotating_file_sink>(path, 1u << 20, 1);
#if defined(__cpp_rtti) || defined(_CPPRTTI)
        CHECK(output->uses_views());
#else
        CHECK(!output->uses_views());
#endif
        logger.add_sink(output);
        std::string message(8192, 'x'); message[91] = '\0';
        const auto expected = message + '\n';
        logger.info("{}", message);
        message.assign("changed input");
        logger.shutdown();
        CHECK(logger.stats().dequeued == 1 && logger.stats().errors == 0);
        CHECK(read_file(path) == expected);
    }
    {
        chlog::daily_file_sink daily(dir / "day-switch");
        daily.set_pattern("{msg}");
        chlog::log_event e;
        const auto first = std::chrono::system_clock::now();
        e.ts = first; e.payload = "first"; daily.log(e);
        e.ts = first + std::chrono::hours(48); e.payload = "second"; daily.log(e);
        e.ts = first; e.payload = "third"; daily.log(e);
        daily.flush();
        CHECK(read_file(dir / "day-switch" / (chlog::date_string(first) + ".log")) == "first\nthird\n");
        CHECK(read_file(dir / "day-switch" / (chlog::date_string(first + std::chrono::hours(48)) + ".log")) == "second\n");
    }
    {
        // A failed day change must allow a later write to either day.
        const auto directory = dir / "daily-retry";
        chlog::daily_file_sink daily(directory, 4096);
        daily.set_pattern("{name}:{msg}");
        chlog::log_event event;
        event.ts = std::chrono::system_clock::now();
        event.name = "worker";
        const auto first = event.ts;
        event.payload.assign(131072, 'x');
        event.payload[65536] = '\0';
        daily.log(event);
        const auto expected = "worker:" + event.payload + '\n';
        event.ts += std::chrono::hours(48);
        const auto next = directory / (chlog::date_string(event.ts) + ".log");
        std::filesystem::create_directory(next);
        expect_throw([&] { daily.log(event); });
        std::filesystem::remove(next);
        daily.log(event);
        event.ts = first;
        event.payload = "again";
        daily.log(event);
        daily.flush();
        CHECK(read_file(next) == expected);
        CHECK(read_file(directory / (chlog::date_string(first) + ".log")) == expected + "worker:again\n");
    }
    {
        const auto path = dir / std::filesystem::path(u8"\u4e2d\u6587\u65e5\u5fd7.log");
        std::string expected = "existing\n";
        { std::ofstream initial(path, std::ios::binary); initial << expected; }
        chlog::rotating_file_sink output(path, 1u << 20, 1);
        output.set_pattern("{msg}");
        chlog::log_event event;
        for (auto size : {511u, 512u, 1024u}) {
            event.payload.assign(size, 'x');
            event.payload[size / 2] = '\0';
            output.log(event);
            expected += event.payload + '\n';
        }
        output.flush();
        CHECK(read_file(path) == expected); // Reading while the writer remains open.
    }
#ifndef _WIN32
    if (std::filesystem::exists("/dev/full")) {
        chlog::logger logger(config());
        logger.add_sink(std::make_shared<chlog::json_sink>("/dev/full"));
        logger.info("buffered write");
        logger.flush();
        CHECK(logger.stats().errors >= 1);
        logger.info("failed file stays failed");
        logger.shutdown();
        CHECK(logger.stats().errors >= 3);
    }
#endif
    {
        auto cfg = config();
        chlog::logger logger(cfg);
        logger.add_sink(std::make_shared<chlog::rotating_file_sink>(dir / "concurrent.log", 16u << 20, 1));
        std::vector<std::thread> writers;
        for (int t = 0; t < 4; ++t) writers.emplace_back([&, t] {
            for (int i = 0; i < 100; ++i)
                logger.info("{}:{}:{}", t, i, std::string(i % 2 ? 511 : 4096, static_cast<char>('a' + t)));
        });
        for (auto& writer : writers) writer.join();
        logger.shutdown();
        CHECK(logger.stats().errors == 0 && logger.stats().dequeued == 400);
        std::istringstream contents(read_file(dir / "concurrent.log"));
        std::set<std::string> lines;
        for (std::string line; std::getline(contents, line);) CHECK(lines.insert(line).second);
        CHECK(lines.size() == 400);
        for (int t = 0; t < 4; ++t) for (int i = 0; i < 100; ++i)
            CHECK(lines.contains(std::to_string(t) + ":" + std::to_string(i) + ":" +
                                 std::string(i % 2 ? 511 : 4096, static_cast<char>('a' + t))));
    }
    {
        chlog::rotating_file_sink file(dir / "rotate.log", 8, 2);
        file.set_pattern("{msg}");
        chlog::log_event e;
        for (auto text : {"aaa", "bbb", "ccc", "ddd", "eee", "fff", "ggg"}) { e.payload = text; file.log(e); }
        file.flush();
        CHECK(read_file(dir / "rotate.log") == "ggg\n");
        CHECK(read_file(dir / "rotate.log.1") == "eee\nfff\n");
        CHECK(read_file(dir / "rotate.log.2") == "ccc\nddd\n");
        CHECK(!std::filesystem::exists(dir / "rotate.log.3"));
    }
    {
        chlog::rotating_file_sink file(dir / "rotate.log", 8, 1);
        file.set_pattern("{msg}");
        chlog::log_event e; e.payload = "a record larger than the limit";
        file.log(e); e.payload = "z"; file.log(e); file.flush();
        CHECK(read_file(dir / "rotate.log") == "z\n");
        CHECK(read_file(dir / "rotate.log.1") == "a record larger than the limit\n");
    }
    expect_throw([&] { chlog::rotating_file_sink file(dir / "bad.log", 0, 1); });
    expect_throw([&] { chlog::json_sink file(dir); });
    {
        auto cfg = config(); chlog::logger logger(cfg);
        logger.add_sink(std::make_shared<chlog::rotating_file_sink>(dir / "failure.log", 4, 1));
        logger.info("abc");
        std::filesystem::create_directory(dir / "failure.log.1");
        std::ofstream(dir / "failure.log.1" / "occupied") << "keep";
        logger.info("def"); // rotation fails; the original record must survive
        CHECK(logger.stats().errors == 1);
        CHECK(read_file(dir / "failure.log") == "abc\n");
    }
    auto cfg = config(); cfg.name = "name\"\\\n";
    {
        chlog::logger logger(cfg);
        logger.add_sink(std::make_shared<chlog::daily_file_sink>(dir / "daily"));
        logger.add_sink(std::make_shared<chlog::json_sink>(dir / "json.log"));
        const auto line = std::source_location::current().line() + 1;
        CHLOG_INFO(logger, "{}", "hello\nworld");
        logger.flush();
        const auto today = chlog::date_string(std::chrono::system_clock::now());
        CHECK(read_file(dir / "daily" / (today + ".log")) == "hello\nworld\n");
        auto json = read_file(dir / "json.log");
        CHECK(json.find("\"name\":\"name\\\"\\\\\\n\"") != std::string::npos);
        CHECK(json.find("\"line\":" + std::to_string(line)) != std::string::npos);
        CHECK(json.find("hello\\nworld") != std::string::npos);
    }
}

void concurrent_tests() {
    {
        chlog::detail::compact_mutex lock;
        std::uint64_t total = 0, checksum = 0;
        std::vector<std::thread> writers;
        for (int t = 0; t < 8; ++t) writers.emplace_back([&] {
            for (int i = 0; i < 4000; ++i) {
                std::lock_guard<chlog::detail::compact_mutex> guard(lock);
                checksum += ++total;
                if (i % 31 == 0) std::this_thread::yield();
            }
        });
        for (auto& writer : writers) writer.join();
        CHECK(total == 32000 && checksum == total * (total + 1) / 2);
    }
    for (int mode = 0; mode < 3; ++mode) {
        for (int round = 0; round < 12; ++round) {
            auto cfg = config(); cfg.async.enabled = mode == 1; cfg.parallel_sinks = mode == 2;
            cfg.async.queue_capacity = 4;
            cfg.async.drop_when_full = false; cfg.async.batch_max = 1;
            chlog::logger logger(cfg);
            auto output = std::make_shared<counter_sink>(); logger.add_sink(output);
            // The parallel pool engages for fan-out, so give it a second sink.
            if (mode == 2) logger.add_sink(std::make_shared<counter_sink>());
            std::atomic<int> started{0};
            std::vector<std::thread> producers;
            for (int t = 0; t < 6; ++t) producers.emplace_back([&] {
                ++started;
                for (int i = 0; i < 1000; ++i) logger.warn("{}", i);
            });
            while (started != 6) std::this_thread::yield();
            const auto capacity = logger.queue_capacity();
            std::atomic<bool> done{false};
            auto observer = std::async(std::launch::async, [&] {
                do {
                    (void)logger.stats();
                    CHECK(logger.queue_capacity() == capacity);
                    std::this_thread::yield();
                } while (!done.load());
            });
            auto first = std::async(std::launch::async, [&] { logger.shutdown(); });
            auto second = std::async(std::launch::async, [&] { logger.shutdown(); });
            for (auto& producer : producers) producer.join();
            const auto first_status = first.wait_for(5s);
            const auto second_status = second.wait_for(5s);
            done = true;
            observer.get();
            CHECK(first_status == std::future_status::ready && second_status == std::future_status::ready);
            first.get(); second.get();
            CHECK(logger.queue_capacity() == capacity);
            CHECK(logger.stats().enqueued == output->count);
            CHECK(logger.stats().dequeued == output->count);
            CHECK(logger.stats().queue_size == 0);
        }
    }
    for (const bool async : {false, true}) {
        auto cfg = config(); cfg.async.enabled = async; cfg.async.drop_when_full = false;
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>(); logger.add_sink(output);
        std::vector<std::thread> producers;
        for (int t = 0; t < 4; ++t) producers.emplace_back([&] {
            for (int i = 0; i < 1000; ++i) logger.info("sequence {}", i);
        });
        for (auto& producer : producers) producer.join();
        logger.shutdown();
        std::set<std::uint64_t> sequences;
        for (const auto& event : output->events) sequences.insert(event.seq);
        CHECK(sequences.size() == 4000);
        CHECK(*sequences.begin() == 0 && *sequences.rbegin() == 3999);
        CHECK(logger.stats().enqueued == 4000 && logger.stats().dequeued == 4000);
    }
    auto cfg = config();
    chlog::logger logger(cfg);
    auto output = std::make_shared<recording_sink>(); logger.add_sink(output);
    std::thread configure([&] {
        for (int i = 0; i < 1000; ++i) {
            logger.set_pattern(i % 2 ? "{msg}" : "[{lvl}] {msg}");
            logger.set_level(i % 3 ? chlog::level::trace : chlog::level::warn);
            logger.set_flush_on(i % 5 ? chlog::level::off : chlog::level::critical);
            output->set_level(i % 7 ? chlog::level::trace : chlog::level::off);
        }
    });
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i) producers.emplace_back([&] { for (int j = 0; j < 2000; ++j) logger.warn("value"); });
    for (auto& producer : producers) producer.join();
    configure.join();
    logger.shutdown();
    for (const auto& line : output->lines) CHECK(line == "value" || line == "[WARN] value");
    CHECK(logger.stats().enqueued == 8000 && logger.stats().dequeued == 8000);

    // Shared sinks can receive pattern updates from different logger locks.
    chlog::logger first(cfg), second(cfg);
    auto shared = std::make_shared<recording_sink>();
    first.add_sink(shared); second.add_sink(shared);
    std::thread a([&] { for (int i = 0; i < 1000; ++i) first.set_pattern("A{msg}"); });
    std::thread b([&] { for (int i = 0; i < 1000; ++i) second.set_pattern("B{msg}"); });
    for (int i = 0; i < 1000; ++i) first.info("shared");
    a.join(); b.join();
    first.shutdown(); second.shutdown();
    for (const auto& line : shared->lines) CHECK(line == "shared" || line == "Ashared" || line == "Bshared");
}

void configuration_tests() {
    struct throwing_sink : chlog::sink {
        void log(const chlog::log_event&) override { throw std::runtime_error("write"); }
        void flush() override { throw std::runtime_error("flush"); }
    };
    for (const auto mode : {0, 1, 2, 3}) {
        auto cfg = config(); cfg.single_threaded = mode == 0; cfg.async.enabled = mode == 2;
        cfg.parallel_sinks = mode == 3;
        chlog::logger logger(cfg);
        expect_throw([&] { logger.add_sink(nullptr); });
        logger.add_sink(std::make_shared<throwing_sink>());
        auto output = std::make_shared<counter_sink>(); logger.add_sink(output);
        logger.info("still delivered");
        logger.flush();
        CHECK(output->count == 1);
        CHECK(logger.stats().errors == 2);
        CHECK(logger.stats().enqueued == 1 && logger.stats().dequeued == 1);
    }
    for (std::size_t cap : {0u, 1u, 3u, 5u, 65536u}) {
        auto cfg = config(); cfg.async.enabled = true; cfg.async.queue_capacity = cap;
        cfg.async.batch_max = (std::numeric_limits<std::size_t>::max)();
        chlog::logger logger(cfg);
        CHECK(logger.queue_capacity() == std::max<std::size_t>(4, cap));
        logger.warn("normalized config"); logger.flush();
        CHECK(logger.stats().dequeued == 1);
    }
    auto cfg = config(); cfg.single_threaded = true; cfg.async.enabled = true; cfg.parallel_sinks = true;
    chlog::logger logger(cfg);
    CHECK(logger.queue_capacity() == 0);
    logger.log_raw(chlog::level::warn, "raw {braces}");
    CHECK(logger.stats().enqueued == 1 && logger.stats().dequeued == 1);

    struct metadata_sink : recording_sink {
        unsigned required_metadata() const noexcept override { return all_metadata; }
    };
    cfg.capture_logger_name = false; cfg.capture_source_location = false;
    chlog::logger explicit_flags(cfg);
    auto output = std::make_shared<metadata_sink>(); explicit_flags.add_sink(output);
    CHLOG_INFO(explicit_flags, "honor capture flags");
    CHECK(output->events.at(0).name.empty());
    CHECK(output->events.at(0).loc.line() == 0);
    CHECK(output->events.at(0).ts != std::chrono::system_clock::time_point{});
    for (const auto interval : {(std::chrono::milliseconds::min)(), (std::chrono::milliseconds::max)()}) {
        auto extreme = config(); extreme.async.enabled = true; extreme.async.flush_every = interval;
        chlog::logger timed(extreme);
        timed.info("extreme interval"); timed.flush();
        CHECK(timed.stats().enqueued == 1 && timed.stats().dequeued == 1);
        CHECK(timed.stats().flushed == 1);
    }
}

void registration_tests() {
    {
        auto cfg = config(); cfg.single_threaded = true;
        chlog::logger logger(cfg);
        std::vector<std::shared_ptr<recording_sink>> outputs;
        for (int i = 0; i < 8; ++i) {
            outputs.push_back(std::make_shared<recording_sink>());
            logger.add_sink(outputs.back());
            logger.info("registration {}", i);
        }
        logger.set_pattern("[{lvl}] {msg}");
        logger.info("complete"); logger.shutdown();
        for (std::size_t i = 0; i < outputs.size(); ++i) {
            CHECK(outputs[i]->events.size() == 9 - i);
            CHECK(outputs[i]->lines.back() == "[INFO] complete");
        }
        CHECK(logger.stats().enqueued == 9 && logger.stats().dequeued == 9);
    }
    std::weak_ptr<counter_sink> lifetime;
    {
        chlog::logger logger(config());
        auto gate = std::make_shared<blocked_sink>(); logger.add_sink(gate);
        auto first = std::async(std::launch::async, [&] { logger.info("before registration"); });
        gate->wait_entered();
        auto added = std::make_shared<counter_sink>(); logger.add_sink(added);
        lifetime = added;
        gate->proceed.release();
        CHECK(first.wait_for(5s) == std::future_status::ready); first.get();
        CHECK(added->count == 0); // the first event retains its captured end of list
        logger.info("after registration"); logger.flush();
        CHECK(added->count == 1 && gate->count == 2);
        added.reset();
        CHECK(!lifetime.expired());
    }
    CHECK(lifetime.expired());

    for (int mode : {0, 1, 2, 3}) {
        auto cfg = config(); cfg.async.enabled = mode == 1; cfg.parallel_sinks = mode >= 2;
        cfg.async.drop_when_full = false; cfg.async.queue_capacity = 48;
        cfg.sink_pool_size = mode == 2 ? 2 : 0; // explicit and lazy pool registration
        cfg.sink_queue_capacity = 32;
        chlog::logger logger(cfg);
        auto initial = std::make_shared<counter_sink>(); logger.add_sink(initial);
        std::vector<std::shared_ptr<counter_sink>> added;
        std::atomic<bool> start{false}, registered{false};
        std::thread registration([&] {
            while (!start.load()) std::this_thread::yield();
            for (int i = 0; i < 16; ++i) {
                auto output = std::make_shared<counter_sink>();
                logger.add_sink(output); added.push_back(std::move(output));
            }
            registered = true;
        });
        std::thread sampling([&] {
            while (!start.load()) std::this_thread::yield();
            do {
                (void)logger.stats();
                std::this_thread::yield();
            } while (!registered.load());
        });
        std::vector<std::thread> producers;
        for (int t = 0; t < 4; ++t) producers.emplace_back([&] {
            while (!start.load()) std::this_thread::yield();
            for (int i = 0; i < 1000; ++i) logger.info("concurrent append {}", i);
        });
        start = true;
        registration.join();
        sampling.join();
        for (auto& producer : producers) producer.join();
        logger.flush();
        CHECK(initial->count == 4000);
        CHECK(logger.stats().enqueued == 4000 && logger.stats().dequeued == 4000);
        std::vector<std::size_t> counts;
        for (auto& output : added) counts.push_back(output->count.load());
        logger.info("final marker"); logger.shutdown();
        for (std::size_t i = 0; i < added.size(); ++i) CHECK(added[i]->count == counts[i] + 1);
        CHECK(initial->count == 4001);
    }
}

// The restricted-grammar fast path must be byte-identical to the general
// formatter for every shape it claims to handle, and must decline everything
// else so the general formatter (including its diagnostics) stays reachable.
// The reference goes through the general formatter, so the two are compared on
// equal terms regardless of the backend.
template <class... Args>
std::string reference_format(std::string_view fmt, Args&... args) {
#if defined(CHLOG_USE_FMT)
    return fmt::vformat(fmt::string_view(fmt.data(), fmt.size()), fmt::make_format_args(args...));
#else
    return std::vformat(fmt, std::make_format_args(args...));
#endif
}

// By-value convenience form: it materialises lvalues for the general formatter
// and decays arrays the way an argument to a variadic format call does.
template <class... Args>
std::string reference_format_value(std::string_view fmt, Args... args) {
    return reference_format(fmt, args...);
}

void fastformat_tests() {
    // Reuse an owning buffer across the short-copy boundary, including
    // empty views and embedded NULs in both the argument and the format.
    {
        std::string out = "discarded";
        for (std::size_t n : {0u, 1u, 16u, 22u, 23u, 61u, 62u, 63u, 1024u, 8192u, 3u}) {
            std::string value(n, 'v');
            if (n) value[n / 2] = '\0';
            const auto view = n ? std::string_view(value) : std::string_view{};
            chlog::detail::format_payload_to(out, "[{}]", view);
            CHECK(out == "[" + value + "]");
            chlog::detail::format_payload_to(out, "{}!", view);
            CHECK(out == value + "!");
            chlog::detail::vformat_payload_to(out, std::string_view("{}\0", 3), view);
            CHECK(out == value + '\0');
            for (auto prefix : {0u, 1u, 14u, 15u, 64u}) {
                const auto text = std::string(prefix, '\0') + "{}";
                chlog::detail::vformat_payload_to(out, text, value);
                CHECK(out == text.substr(0, prefix) + value);
                chlog::detail::vformat_payload_to(out, text + "!", view);
                CHECK(out == text.substr(0, prefix) + value + "!");
            }
        }
    }
    for (std::size_t length : {0u, 8u, 22u, 23u, 1024u, 2047u, 2048u, 2049u, 65536u}) {
        std::string text(length, 't');
        if (length) text[length / 2] = '\0';
        const auto view = std::string_view(text);
        const std::string_view empty;
        const auto expected = text + "/" + text + "//" + text + '!';
        CHECK(chlog::detail::format_payload("{}/{}/{}/{}!", view, text, empty, view) == expected);
        CHECK(chlog::detail::vformat_payload("{}/{}/{}/{}!", text, view, empty, text) == expected);
        std::string out("prefix");
        CHECK(chlog::detail::format_bare_fields(out, "{}{}", view, empty));
        CHECK(out == "prefix" + text);
        const std::string printable(length, 'p');
        const auto lo = (std::numeric_limits<std::int64_t>::min)();
        const auto hi = (std::numeric_limits<std::uint64_t>::max)();
        CHECK(chlog::detail::format_payload("[{}]", printable.c_str()) == "[" + printable + "]");
        CHECK(chlog::detail::vformat_payload("id={} path={} status={}", lo, view, hi) ==
              reference_format_value("id={} path={} status={}", lo, view, hi));
        constexpr auto mixed = "{}|{}|{}|{}|{}|{}|{}|{}!";
        const auto record = reference_format_value(mixed, text, lo, false, hi, '\0', "abc", printable.c_str(), empty);
        CHECK(chlog::detail::format_payload(mixed, text, lo, false, hi, '\0', "abc", printable.c_str(), empty) == record);
        out = "prefix";
        CHECK(chlog::detail::format_bare_fields(out, mixed, text, lo, false, hi, '\0', "abc", printable.c_str(), empty));
        CHECK(out == "prefix" + record);
        CHECK(chlog::detail::format_payload("[{:*^4096}]", printable) ==
              reference_format_value("[{:*^4096}]", printable));
    }
    // The literal scanner may load overlapping words at the end. Braces just
    // outside a view must be ignored; either brace at any position inside
    // the view must still send the record through formatting.
    for (std::size_t size = 0; size <= 33; ++size) {
        std::string bytes(size + 2, 'x');
        bytes.front() = '{';
        bytes.back() = '}';
        const auto view = std::string_view(bytes).substr(1, size);
        CHECK(chlog::detail::has_no_braces(view));
        CHECK(chlog::detail::first_brace(view) == size);
        for (std::size_t pos = 0; pos < size; ++pos) {
            for (char brace : {'{', '}'}) {
                bytes[pos + 1] = brace;
                CHECK(!chlog::detail::has_no_braces(view));
                CHECK(chlog::detail::first_brace(view) == pos);
            }
            bytes[pos + 1] = 'x';
        }
    }
    for (auto length : {1u, 7u, 8u, 15u, 16u, 17u, 31u, 32u, 33u, 64u, 65u, 1024u}) {
        std::string field(length, ' ');
        for (auto offset : {0u, length / 2, length - 1}) {
            for (unsigned c = 0; c < 256; ++c) {
                field[offset] = static_cast<char>(c);
                CHECK(chlog::detail::printable_ascii(field) == (c >= 32 && c <= 126));
            }
            field[offset] = ' ';
        }
    }
    // Compare every accepted padding shape with the actual backend, including
    // odd centered widths, literal prefixes/suffixes and the stack/heap boundary.
    for (auto size : {0u, 1u, 7u, 31u, 511u, 512u, 1024u, 2047u, 2048u, 2049u, 9000u}) {
        const std::string value(size, 'x');
        for (auto spec : {":1", ":9", ":<20", ":>513", ":^1029", ":*^1028", ":->1028", ":_<1028"}) {
            const auto text = "prefix{" + std::string(spec) + "}suffix";
            std::string output = "kept:";
            CHECK(chlog::detail::format_padded_string(output, text, value));
            CHECK(output == "kept:" + reference_format_value(text, value));
            chlog::detail::text_buffer buffer;
            CHECK(chlog::detail::format_padded_string(buffer, text, value));
            CHECK(buffer.view() == reference_format_value(text, value));
        }
    }
    // Exercise in-place centered fills and the overlapping small pad stores
    // against the backend on both sides of the short-payload cutoff.
    for (unsigned size : {0u, 1u, 8u, 63u, 64u, 65u, 80u, 128u}) {
        const std::string value(size, 'v');
        for (unsigned pad : {0u, 1u, 3u, 4u, 7u, 8u, 15u, 16u, 17u, 31u, 33u}) {
            for (char alignment : {'<', '>', '^'}) {
                const auto width = (std::max)(1u, size + pad);
                const std::string pattern = std::string("pre{:*") + alignment + std::to_string(width) + "}post";
                chlog::detail::text_buffer buffer;
                CHECK(chlog::detail::format_padded_string(buffer, pattern, value));
                CHECK(buffer.view() == reference_format_value(pattern, value));
            }
        }
    }
    // Exercise both ends of the accepted UTF-8 range, odd center padding,
    // and suffixes that can change grapheme width or invalidate the sequence.
    for (auto value : {"\xe4\xb8\x80", "\xe9\xbf\xbf", "\xe4\xb8\xad\xe6\x96\x87",
                       "\xe4\xb7\xbf", "\xea\x80\x80", "\xe4\xb8\xad\xcc\x81",
                       "\xe4\xb8\xad\xef\xb8\x8f", "\xe4\xb8\xad-a", "\xe4\xb8",
                       "\xe4\xff\x80", "\xe4\xb8\xff", "\xf0\x9f\x98\x80"}) {
        for (auto spec : {"{:1}", "{:>2}", "{:*^7}", "left{:_<16}right"}) {
            std::string out = "prefix";
            if (chlog::detail::format_padded_string(out, spec, value))
                CHECK(out == "prefix" + reference_format_value(spec, value));
            else CHECK(out == "prefix");
        }
    }
    if constexpr (chlog::detail::unicode_padding) {
        for (auto value : {"\xe4\xb8\x80", "\xe9\xbf\xbf", "\xe4\xb8\xad\xe6\x96\x87"}) {
            std::string out;
            CHECK(chlog::detail::format_padded_string(out, "{:*^7}", value));
            CHECK(out == reference_format_value("{:*^7}", value));
        }
    }
    for (unsigned byte = 0; byte < 256; ++byte) for (std::size_t offset = 0; offset < 16; ++offset) {
        std::string value(32, 'x'); value[offset] = static_cast<char>(byte);
        std::string output = "kept";
        const bool accepted = chlog::detail::format_padded_string(output, "{:>40}", value);
        CHECK(accepted == (byte >= 32 && byte <= 126));
        if (accepted) CHECK(output == "kept" + reference_format_value("{:>40}", value));
        else CHECK(output == "kept");
    }
    for (auto text : {"{}", "{:}", "{:0}", "{:01}", "{:>}", "{:>65536}", "{:>99999999999999999999999}",
                      "{{{:>9}}}", "{0:>9}", "{:>9s}", "{:>.3}", "{:>{}}", "{:>9}{}", "{:>9}bad}", "{:x<9"}) {
        std::string output = "kept";
        CHECK(!chlog::detail::format_padded_string(output, text, "text"));
        CHECK(output == "kept");
    }
    // Exercise both emitters against the selected backend, including a
    // borrowed payload much larger than the numeric scratch space.
    auto check_record = [](std::string_view text, const auto&... args) {
        CHECK((chlog::detail::padded_candidate<decltype(args)...>(text)));
        const auto expected = reference_format(text, args...);
        std::string out = "discard";
        CHECK(chlog::detail::format_padded_record(out, text, args...));
        CHECK(out == expected);
        CHECK(chlog::detail::vformat_payload(text, args...) == expected);
        chlog::detail::padded_record record;
        CHECK(record.parse(text, args...));
        std::string buffer(record.size(), '\0');
        chlog::detail::write_padded_string(buffer.data(), record.literals(), record.value, record.plan);
        CHECK(buffer == expected);
    };
    for (auto n : {0u, 8u, 22u, 23u, 64u, 177u, 178u, 1024u, 2033u, 2034u, 4096u, 8177u, 8178u, 16384u}) {
        std::string value(n, 'p');
        check_record("[{:>{}}] {:08x}", value, n + 4, 42);
        check_record("{:^{}}:{:016X}", std::string_view(value), 11, UINT64_MAX);
        check_record("prefix {:*^14} id={:05d} {}", value, 42, INT64_MIN);
        check_record("{:08x} {:.3f} {:>8}", 42, 1.2345, value);
    }
    check_record("{:{}}", "left", 65535);
    check_record("{} {:.0f} {:*^12}", INT64_MIN, -0.0, "text");
    check_record("{:08d} {:.18f} {:>8}", 123, (std::numeric_limits<float>::min)(), "v");
    check_record(std::string(254, 'p') + "{}{:>8}", 42, "x");
    auto decline_record = [](std::string_view text, const auto&... args) {
        std::string out = "kept";
        CHECK(!chlog::detail::format_padded_record(out, text, args...));
        CHECK(out == "kept");
    };
    decline_record(std::string(255, 'p') + "{}{:>8}", 42, "x");
    decline_record("[{:>{}}] {:08x}", "abc", -1, 42);
    decline_record("[{:>{}}] {:08x}", "abc", 65536u, 42);
    decline_record("[{:>{}}] {:08x}", "abc", 4, -1);
    decline_record("[{:>{}}] {:08x}", "a\0b", 4, 42);
    decline_record("[{:>{}}] {:08x}", static_cast<const char*>(nullptr), 4, 42);
    decline_record("[{:>{}}]", "abc", 4, 42);
    decline_record("{:>{}} {}", "abc", 4);
    decline_record("{:.3f} {:>8}", std::numeric_limits<double>::infinity(), "v");
    decline_record("{:.03f} {:>8}", 1.25, "v");
    decline_record("{1} {0:>8}", 42, "v");
    decline_record("{{}} {} {:>8}", 42, "v");
    decline_record("{:#x} {:>8}", 42, "v");
    for (int mode = 0; mode < 4; ++mode) {
        auto cfg = config(); cfg.async.enabled = mode == 2; cfg.parallel_sinks = mode == 3;
        cfg.async.drop_when_full = false; cfg.sink_pool_size = 2;
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_view_sink>();
        logger.add_sink(output);
        if (mode == 1) logger.add_sink(std::make_shared<counter_sink>()); // owning dispatch
        std::vector<std::string> expected;
        for (std::string value : {std::string(), std::string(1024, 'x'), std::string("\xE4\xB8\xAD\xE6\x96\x87"),
                                  std::string("caf\xC3\xA9"), std::string("a\0b", 3), std::string(9000, 'x')}) {
            expected.push_back(reference_format_value("prefix {} suffix", value));
            logger.info("prefix {} suffix", value);
            expected.push_back(reference_format_value("prefix {} suffix", value));
            logger.info(std::string_view("prefix {} suffix"), std::string_view(value));
            expected.push_back(reference_format_value("[{:*^1031}]", value));
            logger.info("[{:*^1031}]", value);
            expected.push_back(reference_format_value("[{:>{}}] {:08x}", value, 1030, 42));
            logger.info("[{:>{}}] {:08x}", value, 1030, 42);
            expected.push_back(reference_format_value("{:>16} {}", value, 42));
            logger.info(std::string_view("{:>16} {}"), value, 42);
            expected.push_back(reference_format_value("{:08x} {:.3f} {:>8}", 42, -1.25, value));
            logger.info(std::string_view("{:08x} {:.3f} {:>8}"), 42, -1.25, value);
            expected.push_back(reference_format_value("[{:>1030}]", value));
            logger.info(std::string_view("[{:>1030}]"), std::move(value));
        }
        expected.push_back("prefix  suffix");
        logger.info("prefix {} suffix", std::string_view{});
        expected.push_back(reference_format_value("[{:>65535}]", std::string_view{}));
        logger.info("[{:>65535}]", std::string_view{});
        // Cross the inline threshold, the reusable block limit and the
        // oversized allocation path with both string and mixed fields.
        for (auto n : {0u, 16u, 17u, 24u, 32u, 33u, 947u, 948u, 991u, 992u, 1024u,
                       2727u, 2728u, 2729u, 4096u, 16384u}) {
            std::string text(n, 'a');
            if (n) text[n / 2] = '\0';
            const std::string_view view(text);
            expected.push_back(reference_format_value("a {} : {} / {}", text, view, text));
            logger.info("a {} : {} / {}", text, view, text);
            expected.push_back(reference_format_value("{}/{}/{}/{}/{}", text, 42, view, true, text));
            logger.info(std::string_view("{}/{}/{}/{}/{}"), text, 42, view, true, text);
            expected.push_back(reference_format_value("{}|{}|{}|{}|{}|{}!", view, INT64_MIN, '\0', text, UINT64_MAX, "end"));
            logger.info("{}|{}|{}|{}|{}|{}!", view, INT64_MIN, '\0', text, UINT64_MAX, "end");
            expected.push_back(reference_format_value("{}{}{}{}{}{}{}{}", INT64_MIN, view, '\0', text,
                                                      UINT64_MAX, false, 42u, -42));
            logger.info("{}{}{}{}{}{}{}{}", INT64_MIN, view, '\0', text, UINT64_MAX, false, 42u, -42);
        }
        logger.shutdown();
        CHECK(logger.stats().errors == 0 && output->events.size() == expected.size());
        for (const auto& event : output->events) CHECK(event.payload == expected.at(event.seq));
    }
    for (int mode = 0; mode < 3; ++mode) {
        auto cfg = config();
        cfg.async.enabled = mode == 2;
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_view_sink>();
        logger.add_sink(output);
        if (mode == 1) logger.add_sink(std::make_shared<counter_sink>());
        std::vector<std::string> expected;
        auto check = [&](auto value) {
            for (const auto& text : std::vector<std::string>{
                     "{}", "v {}", "{} ms", "a{}b", "{:x}", "value {:x}",
                     std::string(28, 'p') + "{:x}", std::string(29, 'p') + "{:x}",
                     "{{literal}} {:x}", "{:x}!", "{:#x}", "{:08x}", "{:X}", std::string("p\0{:x}", 6)}) {
                expected.push_back(reference_format_value(text, value));
                logger.info(std::string_view(text), value);
            }
            expected.push_back(reference_format_value("value {:x}", value));
            logger.info("value {:x}", value);
        };
        check(0);
        check(static_cast<signed char>(-1));
        check((std::numeric_limits<std::int64_t>::min)());
        check((std::numeric_limits<std::uint64_t>::max)());
        for (auto length : {3u, 2030u, 8192u, 16384u}) {
            std::string path(length, 'x');
            path[length / 2] = '\0';
            const auto status = (std::numeric_limits<std::int64_t>::min)();
            expected.push_back(reference_format_value("id={} path={} status={}", 42, path, status));
            logger.info("id={} path={} status={}", 42, path, status);
        }
        logger.shutdown();
        CHECK(logger.stats().errors == 0 && output->events.size() == expected.size());
        for (const auto& event : output->events) CHECK(event.payload == expected.at(event.seq));
    }
    for (bool owning : {false, true}) {
        // Exercise the public single-string routing, including malformed and
        // escaped braces. Backend exceptions must produce one fallback record
        // and exactly one error, without consuming a second sequence number.
        chlog::logger logger(config());
        auto output = std::make_shared<recording_view_sink>();
        logger.add_sink(output);
        if (owning) logger.add_sink(std::make_shared<counter_sink>());
        std::vector<std::string> expected;
        std::size_t errors = 0;
        const std::string value("x\0y", 3);
        for (std::size_t length = 0; length <= 6; ++length) {
            std::size_t combinations = 1;
            for (std::size_t i = 0; i < length; ++i) combinations *= 3;
            for (std::size_t bits = 0; bits < combinations; ++bits) {
                std::string text(length, 'a');
                auto digits = bits;
                for (auto& c : text) { c = "a{}"[digits % 3]; digits /= 3; }
                try { expected.push_back(reference_format_value(text, value)); }
                catch (...) { expected.push_back(text); ++errors; }
                logger.info(std::string_view(text), value);
            }
        }
        logger.shutdown();
        CHECK(logger.stats().errors == errors && output->events.size() == expected.size());
        for (const auto& event : output->events) CHECK(event.payload == expected.at(event.seq));
    }
    // Types and shapes the fast path accepts.
    static_assert(chlog::detail::bare_field_arguments<int, unsigned, long long>);
    static_assert(chlog::detail::bare_field_arguments<bool, char>);
    static_assert(chlog::detail::bare_field_arguments<std::string, std::string_view, const char*>);
    static_assert(chlog::detail::bare_field_arguments<const char (&)[4], char (&)[4]>);
    // Types it must decline: none has a representation that is provably the
    // default format spec, so those calls fall back to the general formatter.
    static_assert(!chlog::detail::bare_field_arguments<void*>);
    static_assert(!chlog::detail::bare_field_arguments<int*>);
    static_assert(!chlog::detail::bare_field_arguments<std::vector<int>>);
    static_assert(!chlog::detail::bare_field_arguments<custom_value>);
    static_assert(!chlog::detail::bare_field_arguments<wchar_t>);
    static_assert(!chlog::detail::bare_field_arguments<char16_t>);
    static_assert(!chlog::detail::bare_field_arguments<int, void*>);

    // A failure here must name the text, otherwise the reason is invisible.
    // `compare` requires the fast path to take the call; `compare_or_decline`
    // also accepts a decline, but still checks the bytes whenever it was taken.
    const auto compare_impl = [](std::string_view text, auto&&... args) {
        std::string fast;
        if (!chlog::detail::format_bare_fields(fast, text, args...)) return false;
        const auto expected = reference_format_value(text, args...);
        if (fast != expected)
            throw std::runtime_error("fast path mismatch for [" + std::string(text) + "]: got [" + fast +
                                     "] want [" + expected + "]");
        return true;
    };
    const auto compare = [&](std::string_view text, auto&&... args) {
        if (!compare_impl(text, args...))
            throw std::runtime_error("fast path declined a supported text: [" + std::string(text) + "]");
    };
    [[maybe_unused]] const auto compare_or_decline = [&](std::string_view text, auto&&... args) {
        return compare_impl(text, args...);
    };
    // A declined text must be reported as declined and must not write anything,
    // because the caller then runs the general formatter into the same buffer.
    const auto declined = [](std::string_view text, auto&&... args) {
        std::string out = "untouched";
        CHECK(!chlog::detail::format_bare_fields(out, text, args...));
        CHECK(out == "untouched");
    };

    // Literals only, and every placement of a field relative to the literal runs.
    compare("");
    compare("no fields at all");
    compare("{}", 7);
    compare("{}", -7);
    compare("v {}", 12345u);
    compare("{}:", std::string("x"));
    compare("a{}b", 1);
    compare("{} {} {}", 1, 2u, 3ll);
    compare("a{}b{}c{}d", 1, 2, 3);
    compare("  {}  {}  ", 'x', true);
    compare("[{}|{}]", std::string_view("s"), std::string("t"));
    compare(std::string_view("a\0{}b\0", 6), 7);
    compare("{}{}{}{}{}{}{}{}", 1, 2u, 3ll, true, 'x', std::string_view("y"), 4, 5);
    compare(std::string(33, 'x') + "{}" + std::string(34, 'y') + "{} {}",
            -5, std::string_view("end"), true);
    // The stack path accepts formats up to 32 bytes. Place the integer at
    // either end and in the middle, including NULs and the fallback boundary.
    {
        chlog::logger logger(config());
        auto output = std::make_shared<recording_view_sink>();
        logger.add_sink(output);
        std::vector<std::string> expected;
        for (std::size_t length : {31u, 32u, 33u}) {
            for (std::size_t prefix : {std::size_t{0}, length / 2, length - 2}) {
                auto pattern = std::string(prefix, '\0') + "{}" + std::string(length - prefix - 2, 'z');
                const auto value = (std::numeric_limits<long long>::min)();
                compare(pattern, value);
                expected.push_back(reference_format_value(pattern, value));
                logger.info(std::string_view(pattern), value);
            }
        }
        logger.shutdown();
        CHECK(logger.stats().errors == 0 && output->events.size() == expected.size());
        for (const auto& event : output->events) CHECK(event.payload == expected.at(event.seq));
    }
    // Exhaust short brace layouts against the backend. The specialized
    // one-field planner must decline without touching output on every mismatch.
    for (std::size_t length = 0; length <= 6; ++length) {
        const auto combinations = std::size_t{1} << (2 * length);
        for (std::size_t bits = 0; bits < combinations; ++bits) {
            std::string text(length, 'a');
            for (std::size_t i = 0; i < length; ++i) text[i] = "ab{}"[(bits >> (2 * i)) & 3];
            std::string fast = "prefix";
            if (chlog::detail::format_bare_fields(fast, text, 42))
                CHECK(fast == "prefix" + reference_format_value(text, 42));
            else CHECK(fast == "prefix");
            fast = "prefix";
            if (chlog::detail::format_bare_fields(fast, text, "xyz"))
                CHECK(fast == "prefix" + reference_format_value(text, "xyz"));
            else CHECK(fast == "prefix");
        }
    }

    // Integers across the full range, both signs.
    for (auto v : {0, 1, 9, 10, 42, 99, 100, 999, 1000, 12345, 2147483647, -1, -9, -100, -2147483647})
        compare("{}", v);
    compare("{}", (std::numeric_limits<int>::min)());
    for (auto v : {0u, 1u, 9u, 4294967295u}) compare("{}", v);
    for (auto v : {0ull, 1ull, 18446744073709551615ull}) compare("{}", v);
    for (auto v : {(short)-32768, (short)32767}) compare("{}", v);
    for (auto v : {(signed char)-128, (signed char)127}) compare("{}", v);
    compare("{}", static_cast<unsigned char>(255));
    compare("{}", 0x7FFFFFFFFFFFFFFFll);
    compare("{}", (std::numeric_limits<long long>::min)());

    // Characters, booleans, and the fixed representations they must produce.
    for (int c = 1; c < 128; ++c) compare("{}", static_cast<char>(c));
    compare("{}", char{0});
    compare("{} {} {}", true, false, true);

    // Strings and C strings, including embedded NUL through the string types.
    compare("{}", std::string());
    compare("{}", std::string_view());
    compare("{}", std::string("embedded\0nul", 12));
    compare("{}", std::string_view("embedded\0nul", 12));
    compare("{}", static_cast<const char*>("a c string"));
    char mutable_array[] = "mutable";
    compare("x{}y", mutable_array);
    compare("{}", std::string_view("padding"));

    // Floating point. The standard formatter's empty spec is defined as the
    // shortest round-tripping std::to_chars form, so every finite value must
    // match it byte for byte. fmt's default floating-point format is not that
    // form (it switches to scientific notation where to_chars stays fixed), so
    // with fmt floating point is declined entirely and the general formatter
    // decides; the decline is asserted instead.
#if defined(CHLOG_USE_FMT)
    static_assert(!chlog::detail::bare_field_arguments<double>);
    static_assert(!chlog::detail::bare_field_arguments<float>);
    static_assert(!chlog::detail::bare_field_arguments<long double>);
    static_assert(!chlog::detail::bare_field_arguments<int, double>);
    // The policy is applied at the call site, so the owning formatter must still
    // produce fmt's own default spelling for a floating-point argument.
    CHECK(chlog::detail::format_payload("{}", 1.5) == reference_format_value("{}", 1.5));
    CHECK(chlog::detail::format_payload("{}", -398377568.0f) ==
          reference_format_value("{}", -398377568.0f));
    CHECK(chlog::detail::format_payload("{}", 1e300) == reference_format_value("{}", 1e300));
    CHECK(chlog::detail::format_payload("d {}", 3.25) == reference_format_value("d {}", 3.25));
#else
    static_assert(chlog::detail::bare_field_arguments<double, float>);
    for (auto v : {0.0, -0.0, 1.0, -1.0, 0.5, 3.141592653589793, 1e-300, 1e300, 1.7976931348623157e308,
                   2.2250738585072014e-308, 4.9e-324, 1.0 / 3.0, 123456789.123456789})
        compare("{}", v);
    for (auto v : {0.0f, -0.0f, 1.0f, 0.1f, 3.1415927f, 1e38f, 1.17549435e-38f, 1.4e-45f,
                   -398377568.0f, 3.98377568e8f})
        compare("{}", v);
    declined("{}", std::numeric_limits<double>::infinity());
    declined("{}", -std::numeric_limits<double>::infinity());
    declined("{}", std::numeric_limits<double>::quiet_NaN());
    declined("{}", -std::numeric_limits<double>::quiet_NaN());
    declined("{}", std::numeric_limits<float>::infinity());
    declined("{}", std::numeric_limits<float>::quiet_NaN());
    // A deterministic bit-pattern sweep: thousands of doubles and floats, most
    // of them finite, so the equivalence check itself stays well exercised.
    std::uint64_t state = 0x9E3779B97F4A7C15ull;
    std::size_t accepted = 0;
    for (int i = 0; i < 40000; ++i) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        if (i % 2) accepted += compare_or_decline("{}", std::bit_cast<double>(state));
        else accepted += compare_or_decline("{}", std::bit_cast<float>(static_cast<std::uint32_t>(state)));
    }
    CHECK(accepted > 39000); // the sweep must actually reach the fast path
#endif

    // Shapes the fast path must decline, so the general formatter keeps running
    // and the surrounding error handling is unchanged.
    declined("{} {:04}", 42);   // format spec
    declined("{:>9}", 1);       // alignment spec
    declined("{0} {0}", 1);     // positional index
    declined("a{{b}}");         // escaped braces
    declined("a}}b");
    declined("{");
    declined("}");
    declined("{} {}", 1);       // fewer arguments than fields
    declined("{}", 1, 2);       // more arguments than fields
    declined("{}{}{{", 1, 2);
    declined("}prefix {} {}", 1, 2);
    declined("", 1);
    declined("{} {} {} {} {} {} {} {} {}", 1, 2, 3, 4, 5, 6, 7, 8, 9); // beyond the run budget

    // A null C string is rejected rather than dereferenced, so the general
    // formatter still decides what it reports.
    const char* null_string = nullptr;
    declined("{}", null_string);
    declined("prefix {} suffix", null_string);
    declined("{} {} {}", 42, null_string, true);

    // The owning formatter and the runtime-format overload use the same fast
    // path, and it must agree with the general formatter through the public API.
    CHECK(chlog::detail::format_payload("v {}", 12345u) == reference_format_value("v {}", 12345u));
    CHECK(chlog::detail::vformat_payload(std::string_view("v {}"), 12345u) ==
          reference_format_value("v {}", 12345u));
    CHECK(chlog::detail::format_payload("plain literal") == reference_format_value("plain literal"));
    CHECK(chlog::detail::format_payload("spec {:04}", 7) == reference_format_value("spec {:04}", 7));
    CHECK(chlog::detail::format_payload("{}", 3.5) == reference_format_value("{}", 3.5));

    // Same bytes whether the record is written inline into a view sink or owns
    // its payload, for every destination mode.
    for (int mode = 0; mode < 4; ++mode) {
        auto cfg = config();
        cfg.single_threaded = mode == 0;
        cfg.async.enabled = mode == 2;
        cfg.async.drop_when_full = false;
        cfg.parallel_sinks = mode == 3;
        chlog::logger logger(cfg);
        auto legacy = std::make_shared<recording_sink>();
        auto viewed = std::make_shared<recording_view_sink>();
        logger.add_sink(legacy);
        logger.add_sink(viewed);
        std::string runtime_text = "runtime {} {}";
        logger.info("plain {}", 42);
        logger.info("two {} {}", std::string("a"), 7u);
        logger.info("double {}", 1.5);
        logger.info(runtime_text, 1, std::string("b"));
        logger.info("{}", true);
        logger.flush();
        const std::array<std::string, 5> expected = {
            "plain 42", "two a 7", "double 1.5", "runtime 1 b", "true"};
        CHECK(legacy->lines.size() == expected.size());
        CHECK(viewed->events.size() == expected.size());
        std::multiset<std::string> observed_legacy(legacy->lines.begin(), legacy->lines.end());
        std::multiset<std::string> observed_viewed;
        for (const auto& event : viewed->events) observed_viewed.insert(event.payload);
        const std::multiset<std::string> wanted(expected.begin(), expected.end());
        CHECK(observed_legacy == wanted);
        CHECK(observed_viewed == wanted);
        // Only the parallel pool may complete records out of order, because its
        // workers drain batches independently. Every other mode is ordered.
        if (mode != 3) {
            for (std::size_t i = 0; i < expected.size(); ++i) {
                CHECK(legacy->lines.at(i) == expected[i]);
                CHECK(viewed->events.at(i).payload == expected[i]);
            }
        }
        CHECK(logger.stats().errors == 0);
        logger.shutdown();
    }

    // Argument mismatches still surface as formatting errors, and the record
    // falls back to the unformatted text exactly as before. A compile-time
    // format string is already checked against its arguments, so this needs the
    // runtime overload, where the fast path's count check is what keeps the
    // call on the general formatter.
    {
        auto cfg = config();
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>();
        logger.add_sink(output);
        std::string missing_argument = "a {} b {}";
        logger.info(missing_argument, 1);
        logger.info(std::string_view("[{:>{}}] {:08x}"), "abc", -1, 42);
        logger.shutdown();
        CHECK(output->lines.at(0) == "a {} b {}");
        CHECK(output->lines.at(1) == "[{:>{}}] {:08x}");
        CHECK(logger.stats().errors == 2);
    }
    // A format spec outside the accepted grammar still formats correctly.
    {
        auto cfg = config();
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>();
        logger.add_sink(output);
        logger.info("{:04}", 1);
        logger.shutdown();
        CHECK(output->lines.at(0) == "0001");
        CHECK(logger.stats().errors == 0);
    }
}

// Records longer than the inline area take their heap block from a per-thread
// free list and hand it back when the record is done. These tests pin down that
// the recycling is invisible: every record must still carry exactly its own
// bytes whatever shape the previous record had, two buffers alive at once (a
// sink that logs) must not alias, and the list must not outlive its thread.
void reuse_tests() {
    const auto filled = [](std::size_t size, char fill) { return std::string(size, fill); };

    // Sink-side rendering: every consume() call renders through its own buffer.
    // The sizes cross the inline boundary (2048) and the retention limit (8192).
    {
        auto cfg = config();
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>();
        logger.add_sink(output);
        const std::size_t sizes[] = {700, 2047, 2048, 2049, 3000, 700, 400, 8000, 8300, 700, 900, 900};
        for (std::size_t i = 0; i < std::size(sizes); ++i)
            logger.info("{}", std::to_string(i) + filled(sizes[i], 'a' + static_cast<char>(i % 26)));
        logger.shutdown();
        CHECK(output->lines.size() == std::size(sizes));
        for (std::size_t i = 0; i < std::size(sizes); ++i)
            CHECK(output->lines.at(i) == std::to_string(i) + filled(sizes[i], 'a' + static_cast<char>(i % 26)));
    }
    // A pattern with a literal prefix forces the grow to copy the bytes written
    // before the current append. That happens in the sink's buffer when the sink
    // renders the record, and in the logger's own buffer when the format string
    // carries the prefix on the view path.
    {
        auto cfg = config();
        cfg.pattern = "L{msg}R";
        chlog::logger logger(cfg);
        auto owning = std::make_shared<recording_sink>();
        logger.add_sink(owning);
        for (int i = 0; i < 6; ++i) logger.info("{}", filled(static_cast<std::size_t>(400 + i * 900), 'x'));
        logger.shutdown();
        for (int i = 0; i < 6; ++i)
            CHECK(owning->lines.at(static_cast<std::size_t>(i)) ==
                  "L" + filled(static_cast<std::size_t>(400 + i * 900), 'x') + "R");
    }
    {
        auto cfg = config();
        chlog::logger logger(cfg);
        auto viewing = std::make_shared<recording_view_sink>();
        logger.add_sink(viewing);
        for (int i = 0; i < 6; ++i) logger.info("v {}", filled(static_cast<std::size_t>(400 + i * 900), 'v'));
        logger.shutdown();
        for (int i = 0; i < 6; ++i)
            CHECK(viewing->events.at(static_cast<std::size_t>(i)).payload ==
                  "v " + filled(static_cast<std::size_t>(400 + i * 900), 'v'));
    }
    // Two loggers on one thread: while an outer record is still being rendered,
    // the sink logs to a second logger, which needs a second block. Both records
    // must be intact afterwards, whatever the free list held at that point.
    {
        struct nested_sink : chlog::sink {
            chlog::logger* inner = nullptr;
            std::vector<std::string> outer;
            void log(const chlog::log_event& e) override {
                chlog::detail::text_buffer line;
                render_to(e, line);
                if (inner) inner->info("inner {}", std::string(3000, 'i'));
                outer.emplace_back(line.data(), line.size());
            }
        };
        auto cfg = config();
        auto inner_sink = std::make_shared<recording_sink>();
        chlog::logger inner(cfg);
        inner.add_sink(inner_sink);
        auto outer_sink = std::make_shared<nested_sink>();
        chlog::logger outer(cfg);
        outer.add_sink(outer_sink);
        // Warm the thread-local list with two long records first, so the nested
        // call competes with blocks that are resident but not in use.
        outer.info("warm {}", filled(4000, 'w'));
        outer.info("warm {}", filled(4000, 'w'));
        outer_sink->inner = &inner;
        const auto message = filled(2500, 'o');
        outer.info("outer {}", message);
        outer.shutdown();
        inner.shutdown();
        CHECK(outer_sink->outer.at(0) == "warm " + filled(4000, 'w'));
        CHECK(outer_sink->outer.at(1) == "warm " + filled(4000, 'w'));
        CHECK(outer_sink->outer.at(2) == "outer " + message);
        CHECK(inner_sink->lines.at(0) == "inner " + filled(3000, 'i'));
    }
    // A record logged from a thread_local destructor that outlives this thread's
    // free list must not touch the list: the block is released directly. The
    // destructor object is created before the list (the list appears with the
    // first long record), so it is destroyed after it.
    {
        struct late_logger {
            chlog::logger* logger;
            ~late_logger() {
                logger->info("late {}", std::string(2000, 'l'));
                logger->info("late {}", std::string(3000, 'm'));
            }
        };
        auto cfg = config();
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>();
        logger.add_sink(output);
        std::thread worker([&logger] {
            static thread_local late_logger late{&logger};
            (void)late;
            logger.info("warm {}", std::string(4000, 'w')); // list appears after `late`
        });
        worker.join();
        logger.shutdown();
        std::set<std::string> got(output->lines.begin(), output->lines.end());
        const std::set<std::string> want{"warm " + std::string(4000, 'w'),
                                         "late " + std::string(2000, 'l'),
                                         "late " + std::string(3000, 'm')};
        CHECK(got == want);
    }
    // Long records from several threads, each thread recycling its own blocks:    // the payload must be per-record exact and nothing may leak between threads.
    {
        auto cfg = config();
        chlog::logger logger(cfg);
        auto output = std::make_shared<recording_sink>();
        logger.add_sink(output);
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&logger, t] {
                for (int i = 0; i < 8; ++i) {
                    const auto size = 600 + static_cast<std::size_t>((t * 8 + i) % 5) * 700;
                    logger.info("t{}-{} {}", t, i, std::string(size, static_cast<char>('a' + t)));
                }
            });
        for (auto& thread : threads) thread.join();
        logger.shutdown();
        std::set<std::string> got(output->lines.begin(), output->lines.end());
        std::set<std::string> want;
        for (int t = 0; t < 4; ++t)
            for (int i = 0; i < 8; ++i) {
                const auto size = 600 + static_cast<std::size_t>((t * 8 + i) % 5) * 700;
                want.insert("t" + std::to_string(t) + "-" + std::to_string(i) + " " +
                            std::string(size, static_cast<char>('a' + t)));
            }
        CHECK(output->lines.size() == want.size());
        CHECK(got == want);
    }
}

void hotpath_tests() {
    // More live IDs than the bounded cache holds: verify hits, eviction, the
    // default ID, and independent caches on several rendering threads.
    std::array<std::thread::id, 96> ids;
    std::binary_semaphore release{0};
    std::vector<std::thread> owners;
    for (std::size_t i = 0; i < ids.size(); ++i) owners.emplace_back([&] {
        release.acquire();
        release.release();
    });
    for (std::size_t i = 0; i < ids.size(); ++i) ids[i] = owners[i].get_id();
    std::array<std::string, 96> expected_ids;
    for (std::size_t i = 0; i < ids.size(); ++i) expected_ids[i] = chlog::thread_id_string(ids[i]);
    const auto empty_id = chlog::thread_id_string({});
    std::atomic<bool> valid{true};
    auto verify_ids = [&] {
        // Shrink and expand the working set after filling the cache. An odd
        // stride coprime to all the set sizes visits every live ID.
        for (unsigned active : {96u, 8u, 64u, 96u, 32u}) {
            for (unsigned i = 0; i < 20 * active; ++i) {
                const auto index = (i * 37) % active;
                for (int repeat = 0; repeat < 2; ++repeat)
                    if (chlog::cached_thread_id(ids[index]) != expected_ids[index]) valid = false;
                if (i % 11 == 0 && chlog::cached_thread_id({}) != empty_id) valid = false;
            }
        }
    };
    std::thread reader1(verify_ids), reader2(verify_ids);
    verify_ids();
    reader1.join(); reader2.join();
    release.release();
    for (auto& owner : owners) owner.join();
    CHECK(valid);

    {
        struct verifying_sink : chlog::view_sink {
            std::size_t count = 0, mismatches = 0;
            void consume(const chlog::log_event_view& event) override {
                chlog::detail::text_buffer line;
                render_to(event, line);
                const auto expected = std::string(event.payload) + '|' + std::string(event.payload);
                if (line.view() != expected) ++mismatches;
                ++count;
            }
        };
        auto settings = config();
        settings.pattern = "{tid}|{msg}";
        settings.async.enabled = true;
        settings.async.drop_when_full = false;
        chlog::logger async(settings);
        auto rendered = std::make_shared<verifying_sink>();
        async.add_sink(rendered);
        std::vector<std::thread> producers;
        for (int t = 0; t < 8; ++t) producers.emplace_back([&] {
            const auto id = chlog::thread_id_string(std::this_thread::get_id());
            for (int i = 0; i < 200; ++i) async.log_raw(chlog::level::info, id);
        });
        for (auto& producer : producers) producer.join();
        async.shutdown();
        CHECK(rendered->count == 1600 && rendered->mismatches == 0);
    }

    // Format specifications, custom formatters and errors must behave exactly
    // like the selected backend. Cross both the inline and retention limits.
    auto cfg = config();
    chlog::logger logger(cfg);
    auto output = std::make_shared<recording_view_sink>();
    logger.add_sink(output);
    for (auto size : {0u, 24u, 249u, 250u, 511u, 512u, 1024u, 8000u, 9000u, 32u}) {
        std::string text(size, 'x');
        if (size) text[size / 2] = '\0';
        const auto expected = chlog::detail::format_payload("[{:>40}] {:08x} {:.3f} {}", text, 123, 1.25, custom_value{7});
        logger.info("[{:>40}] {:08x} {:.3f} {}", text, 123, 1.25, custom_value{7});
        CHECK(output->events.back().payload == expected);
        logger.info(std::string_view("[{:>40}] {:08x} {:.3f} {}"), text, 123, 1.25, custom_value{7});
        CHECK(output->events.back().payload == expected);
    }
    for (auto size : {0u, 16u, 680u, 681u, 2728u, 2729u, 4096u, 16384u, 16u}) {
        std::string text(size, 'x');
        if (size) text[size / 2] = '\0';
        const std::string_view view = size ? std::string_view(text) : std::string_view{};
        const auto expected = "a " + text + " : " + text + " / " + text;
        logger.info("a {} : {} / {}", text, view, text);
        CHECK(output->events.back().payload == expected);
        logger.info(std::string_view("a {} : {} / {}"), text, view, std::move(text));
        CHECK(output->events.back().payload == expected);
        CHECK(text.size() == size);
    }
    const std::string_view broken = "{:>2048} {missing}";
    logger.info(broken, "partial");
    CHECK(output->events.back().payload == broken);
    logger.info("{:>30}", "clean");
    CHECK(output->events.back().payload == std::string(25, ' ') + "clean");
    CHECK(logger.stats().errors == 1);

    chlog::logger inner(cfg);
    auto nested_output = std::make_shared<recording_view_sink>();
    inner.add_sink(nested_output);
    const std::string long_text(2200, 'o');
    for (int repeat = 0; repeat < 3; ++repeat) {
        logger.info("outer [{:>2400}] suffix", nested_value{&inner, long_text});
        CHECK(output->events.back().payload == "outer [" + std::string(200, ' ') + long_text + "] suffix");
        CHECK(nested_output->events.back().payload == "inner [" + std::string(100, ' ') + std::string(3000, 'i') + "]");
    }
    CHECK(nested_output->events.size() == 3); // A custom formatter runs once.

    // The borrowed format buffer must remain usable during late TLS teardown.
    struct late_format {
        chlog::logger* target;
        ~late_format() { target->info("late [{:>2048}]", "goodbye"); }
    };
    std::thread late([&] {
        static thread_local late_format final_message{&logger};
        (void)final_message;
        logger.info("warm [{:>2048}]", "warmup");
    });
    late.join();
    CHECK(output->events.back().payload == "late [" + std::string(2041, ' ') + "goodbye]");
    logger.shutdown();
    inner.shutdown();

    // The daily fast path writes exact bytes and still switches to compiled
    // patterns and other dates, including empty records and embedded NULs.
    const auto dir = std::filesystem::temp_directory_path() /
        ("chlog-hotpath-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct cleanup { std::filesystem::path dir; ~cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); } } clean{dir};
    for (bool thread_safe : {false, true}) {
        const auto path = dir / (thread_safe ? "mt" : "st");
        chlog::daily_file_sink daily(path);
        daily.set_thread_safe(thread_safe);
        chlog::log_event event;
        event.ts = std::chrono::system_clock::now();
        std::string expected;
        for (auto pattern : {"{msg}", "[{msg}]", "{msg}"}) {
            daily.set_pattern(pattern);
            for (auto size : {0u, 1u, 511u, 512u, 4095u, 4096u, 4097u, 16384u}) {
                event.payload.assign(size, 'd');
                if (size) event.payload[size / 2] = '\0';
                daily.log(event);
                expected += std::string_view(pattern) == "{msg}" ? event.payload + '\n' : '[' + event.payload + "]\n";
            }
        }
        daily.flush();
        CHECK(read_file(path / (chlog::date_string(event.ts) + ".log")) == expected);
    }
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        const std::string_view suite = argv[1];
        if (suite == "formatting") formatting();
        else if (suite == "fastformat") fastformat_tests();
        else if (suite == "queue") queue_tests();
        else if (suite == "async") async_tests();
        else if (suite == "parallel") parallel_tests();
        else if (suite == "files") file_tests();
        else if (suite == "concurrent") concurrent_tests();
        else if (suite == "configuration") configuration_tests();
        else if (suite == "registration") registration_tests();
        else if (suite == "reuse") reuse_tests();
        else if (suite == "hotpaths") hotpath_tests();
        else return 2;
        std::cout << "PASS " << suite << '\n';
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
