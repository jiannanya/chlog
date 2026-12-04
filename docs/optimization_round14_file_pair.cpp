// Build this source once per header with -DCHLOG_FILE_PROBE=baseline or
// current and a unique -Dchlog namespace. Link both objects with this
// source compiled without CHLOG_FILE_PROBE. The report includes commands.
#if defined(CHLOG_FILE_PROBE)
#define CHLOG_JOIN_IMPL(a, b) a##b
#define CHLOG_JOIN(a, b) CHLOG_JOIN_IMPL(a, b)
#define main CHLOG_JOIN(CHLOG_FILE_PROBE, _benchmark_main)
#include "../benchmarks/output_bench.cpp"
#undef main

extern "C" double CHLOG_FILE_PROBE(std::uint64_t calls, unsigned size, int mode, bool pattern,
                                   const std::filesystem::path& directory) {
    return run("chlog", mode, pattern, size, calls, directory, false);
}
#else
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

using probe = double(std::uint64_t, unsigned, int, bool, const std::filesystem::path&);
extern "C" probe baseline, current;
#ifdef CHLOG_COMPARE_VARIANT
extern "C" probe variant;
#endif

int main(int argc, char** argv) {
    if (argc != 5) {
        std::cerr << "usage: file_pair PAYLOAD_BYTES MODE_0_TO_2 PATTERN_0_OR_1 CALLS_PER_BATCH\n";
        return 2;
    }
    const unsigned size = std::stoul(argv[1]);
    const int mode = std::stoi(argv[2]), pattern = std::stoi(argv[3]);
    const auto calls = std::stoull(argv[4]);
    if (mode < 0 || mode > 2 || pattern < 0 || pattern > 1 || !calls) return 2;
    const auto directory = std::filesystem::temp_directory_path() /
        ("chlog-file-pair-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(directory)) return 1;
    struct cleanup {
        std::filesystem::path directory;
        ~cleanup() { std::error_code ec; std::filesystem::remove_all(directory, ec); }
    } clean{directory};
#ifdef CHLOG_COMPARE_VARIANT
    constexpr std::array<probe*, 4> measure{baseline, baseline, current, variant};
    constexpr std::array labels{"base", "ctrl", "r14", "variant"};
#else
    constexpr std::array<probe*, 3> measure{baseline, baseline, current};
    constexpr std::array labels{"base", "ctrl", "r14"};
#endif
    const auto name = std::string(std::array{"sync_st", "sync_mt", "async_mt"}[mode]) +
        (pattern ? "_pattern_" : "_message_") + std::to_string(size);
    constexpr int batches = static_cast<int>(measure.size());
    std::cout << "revision,run,case,calls,seconds\n";
    for (int round = 0; round < 12; ++round) {
        std::array<double, batches> times{};
        for (int batch = 0; batch < batches; ++batch) {
            for (int position = 0; position < batches; ++position) {
                const int slot = round % 2 ? batches - 1 - position : position;
                const int revision = (round + batch + slot) % batches;
                times[revision] += measure[revision](calls, size, mode, pattern != 0, directory);
            }
        }
        for (int i = 0; i < batches; ++i)
            std::cout << labels[i] << ',' << round + 1 << ',' << name << ',' << calls * batches
                      << ',' << times[i] << '\n';
    }
}
#endif
