// Supplementary driver for the JSON block-density measurements in round 14.
#include <chlog/chlog.hpp>

#include <iostream>

namespace {
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
unsigned sample(std::string_view output, std::size_t iteration) {
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return static_cast<unsigned char>(output[iteration % output.size()]);
}

template <class Output>
void measure(std::string_view name, const std::string& input, std::string_view expected,
             std::size_t iterations) {
    Output check;
    chlog::detail::append_json_escaped(check, input);
    if (std::string_view(check.data(), check.size()) != expected)
        throw std::runtime_error("incorrect JSON bytes");
    std::size_t checksum = 0, wanted = 0;
    for (std::size_t i = 0; i < iterations; ++i)
        wanted += static_cast<unsigned char>(expected[i % expected.size()]);
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        Output out;
        chlog::detail::append_json_escaped(out, input);
        checksum += sample({out.data(), out.size()}, i);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (checksum != wanted) throw std::runtime_error("incorrect JSON checksum");
    std::cout << "HOTPATH case=" << name << " iterations=" << iterations
              << " seconds=" << std::chrono::duration<double>(elapsed).count()
              << " checksum=" << checksum << '\n';
}
} // namespace

int main(int argc, char** argv) {
    const auto iterations = argc > 1 ? std::stoull(argv[1]) : 100000;
    const auto requested = argc > 2 ? std::string_view(argv[2]) : std::string_view{};
    constexpr std::string_view controls[] = {
        "\\u0000", "\\u0001", "\\u0002", "\\u0003", "\\u0004", "\\u0005", "\\u0006", "\\u0007",
        "\\b", "\\t", "\\n", "\\u000B", "\\f", "\\r", "\\u000E", "\\u000F",
        "\\u0010", "\\u0011", "\\u0012", "\\u0013", "\\u0014", "\\u0015", "\\u0016", "\\u0017",
        "\\u0018", "\\u0019", "\\u001A", "\\u001B", "\\u001C", "\\u001D", "\\u001E", "\\u001F"};
    for (unsigned count : {0u, 1u, 8u, 9u, 16u, 32u, 64u}) {
        std::string input(1024, 'x'), expected;
        for (std::size_t i = 0; i < input.size(); ++i) {
            if ((i * 23) % 64 >= count) {
                expected += 'x';
                continue;
            }
            const auto code = i % 34;
            input[i] = code < 32 ? static_cast<char>(code) : code == 32 ? '"' : '\\';
            expected += code < 32 ? controls[code] : code == 32 ? "\\\"" : "\\\\";
        }
        const auto suffix = std::to_string(count);
        const auto buffer = "buffer_" + suffix, own = "own_" + suffix;
        if (requested.empty() || requested == buffer)
            measure<chlog::detail::text_buffer>(buffer, input, expected, iterations);
        if (requested.empty() || requested == own)
            measure<std::string>(own, input, expected, iterations);
    }
}
