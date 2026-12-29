#pragma once

#if defined(_MSC_VER)
    #pragma warning(push)
    #pragma warning(disable : 4324) // Deliberate cache-line padding for contended atomics.
#endif

// chlog: header-only logging library
// C++20 required (std::format, std::source_location)

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <limits>
#include <new>
#include <queue>
#include <semaphore>
#include <source_location>
#include <sstream>
#include <string>
#include <string_view>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

#ifdef _WIN32
    #include <share.h>
#endif

#if defined(__APPLE__)
    #include <sys/time.h>
    #if defined(_LIBCPP_VERSION) && defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && \
        __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 140400 && __has_include(<os/os_sync_wait_on_address.h>)
        #include <os/os_sync_wait_on_address.h>
        #define CHLOG_DETAIL_ADDRESS_WAIT 1
    #endif
#endif

#if defined(CHLOG_USE_FMT)
    #include <fmt/format.h>
#else
    #include <format>
#endif

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)
#include <arm_neon.h>
#elif !defined(CHLOG_DISABLE_SIMD) && (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#define CHLOG_DETAIL_JSON_SSE2 1
#include <emmintrin.h>
#endif

namespace chlog {

namespace detail {

// Borrow directly only for the exact built-in type. A subclass may override the
// owning log() callback; it must keep receiving that callback through log_view().
template <class T>
bool exact_sink_type(const T& output) noexcept {
#if defined(__cpp_rtti) || defined(_CPPRTTI)
    return typeid(output) == typeid(T);
#else
    (void)output;
    return false;
#endif
}

// Configuration locks are cold and do not need a platform mutex per object.
// Atomic waiting parks contending threads without retaining a spinning waiter.
class compact_mutex {
public:
    void lock() noexcept {
        unsigned char expected = 0;
        if (state_.compare_exchange_strong(expected, 1, std::memory_order_acquire)) return;
        while (state_.exchange(2, std::memory_order_acquire) != 0)
            state_.wait(2, std::memory_order_relaxed);
    }
    void unlock() noexcept {
        if (state_.exchange(0, std::memory_order_release) == 2) state_.notify_one();
    }
private:
    // 0: unlocked, 1: locked, 2: locked with possible waiters. A slow-path
    // owner preserves state 2 so every remaining waiter receives a handoff.
    std::atomic<unsigned char> state_{0};
};

#if defined(CHLOG_USE_FMT)
template <class... Args> using format_string = fmt::format_string<Args...>;
#else
template <class... Args> using format_string = std::format_string<Args...>;
#endif

template <class... Args>
inline std::string_view format_view(format_string<Args...> f) {
#if defined(CHLOG_USE_FMT)
    const auto view = fmt::string_view(f);
    return {view.data(), view.size()};
#else
    return f.get();
#endif
}

template <class... Args>
inline constexpr bool plain_string_argument = sizeof...(Args) == 1 &&
    ((std::is_same_v<std::remove_cvref_t<Args>, std::string> ||
      std::is_same_v<std::remove_cvref_t<Args>, std::string_view>) && ...);

// ---------------------- Restricted-grammar fast formatting ----------------------
//
// The formatting functions re-parse their format string on every call: the
// compile-time check performed by format_string only validates the string, it
// does not pre-compile it. For a record like "v {}" that parse and its generic
// dispatch dominate the whole logging call, so the common shape - literal text
// with bare "{}" replacement fields and no format specs - is recognized here and
// executed directly.
//
// The subset is deliberately narrow, and everything else falls back to the
// general formatter, so behaviour is unchanged:
//   * a '{' must be immediately followed by '}' (no spec, no '{N}', no "{{"),
//   * a '}' outside a field, and any escaped brace, end the fast path,
//   * the number of fields must equal the number of arguments, so argument
//     mismatches keep reporting exactly what the general formatter reports,
//   * every argument type must have a representation that is provably identical
//     to the default (empty) format spec: integers and floating-point values via
//     std::to_chars (the shortest round-tripping decimal form the default spec
//     is defined to produce), bool as true/false, char as itself, and the string
//     types as their bytes.
//
// Types without such a guarantee (pointers, enums, custom formatters, types
// without a to_chars overload) disable the whole call at compile time, so the
// general formatter is used exactly once, and its exceptions still propagate.

// True when std::to_chars can produce the default representation of T. This
// excludes bool, char, and anything the implementation has no overload for (for
// example an extended 128-bit integer).
template <class T>
inline constexpr bool to_chars_default = requires(char* first, const T& value) {
    std::to_chars(first, first, value);
};

// The character-like integral types are excluded explicitly: their default
// representation depends on the formatting context, and an implementation may
// provide to_chars for them without the two agreeing. They do not occur in log
// format strings, and declining them costs nothing.
template <class T>
inline constexpr bool character_like = std::is_same_v<T, wchar_t> || std::is_same_v<T, char8_t> ||
    std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t>;

template <class T>
inline constexpr bool bare_field_argument = [] {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool> || std::is_same_v<U, char>) return true;
    else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) return true;
    else if constexpr (std::is_array_v<U>)
        return std::is_same_v<std::remove_cv_t<std::remove_extent_t<U>>, char>;
    else if constexpr (std::is_pointer_v<U>)
        return std::is_same_v<std::remove_cv_t<std::remove_pointer_t<U>>, char>;
    else if constexpr (character_like<U>) return false;
#if defined(CHLOG_USE_FMT)
    // fmt's default floating-point format is not std::to_chars' general format:
    // it switches to scientific notation in places where to_chars stays fixed
    // ("-3.9837757e+08" against "-398377568" for a float). Only the standard
    // formatter defines its empty spec as the shortest round-tripping to_chars
    // form, so with fmt every floating-point argument keeps the general
    // formatter. The equivalence test asserts this decline.
    else if constexpr (std::is_floating_point_v<U>) return false;
#else
    else if constexpr (std::is_floating_point_v<U> && to_chars_default<U>) return true;
#endif
    else if constexpr (std::is_integral_v<U> && to_chars_default<U>) return true;
    else return false;
}();

template <class... Args>
inline constexpr bool bare_field_arguments = (bare_field_argument<Args> && ...);

// One literal run of the format string. Fields sit between consecutive runs, so
// n fields are described by n + 1 runs.
struct bare_run {
    std::uint32_t begin;
    std::uint32_t size;
};

inline constexpr std::size_t bare_max_fields = 8;

template <class Word>
inline Word brace_mask(const char* data) noexcept {
    Word word;
    std::memcpy(&word, data, sizeof(word));
    constexpr Word ones = (std::numeric_limits<Word>::max)() / 255;
    const auto open = word ^ (ones * static_cast<unsigned char>('{'));
    const auto close = word ^ (ones * static_cast<unsigned char>('}'));
    return (((open - ones) & ~open) | ((close - ones) & ~close)) & (ones * 128);
}

inline std::size_t first_brace(std::string_view text) noexcept {
    std::size_t pos = 0;
    if constexpr (std::endian::native == std::endian::little) {
        // A borrow can mark a byte after a match. The first marked byte
        // is always an actual brace, in input order on little-endian targets.
        while (text.size() - pos >= 8) {
            const auto mask = brace_mask<std::uint64_t>(text.data() + pos);
            if (mask) return pos + static_cast<unsigned>(std::countr_zero(mask)) / 8;
            pos += 8;
        }
    }
    while (pos < text.size() && text[pos] != '{' && text[pos] != '}') ++pos;
    return pos;
}

// True when the text contains no brace at all, in which case there is nothing to
// substitute and the text itself is the payload. A single pass beats
// string_view::find_first_of, which builds a 256-entry lookup table per call:
// for the short format strings used in logging that setup costs more than
// reading the text outright.
inline bool has_no_braces(std::string_view text) noexcept {
    if (text.size() < 8) {
        if (text.size() >= 4)
            return !(brace_mask<std::uint32_t>(text.data()) |
                     brace_mask<std::uint32_t>(text.data() + (text.size() - 4)));
        for (const char c : text)
            if (c == '{' || c == '}') return false;
        return true;
    }
    const auto last = text.size() - 8;
    for (std::size_t pos = 0; pos < last; pos += 8)
        if (brace_mask<std::uint64_t>(text.data() + pos)) return false;
    return !brace_mask<std::uint64_t>(text.data() + last);
}

// Returns the number of replacement fields, or -1 when the text uses anything
// outside the subset. Nothing is written, so a rejected text leaves the output
// untouched for the general formatter.
inline int plan_bare_fields(std::string_view text, bare_run* runs, std::size_t max_runs) noexcept {
    if (text.size() > 0xFFFFFFFFu) return -1;
    std::size_t pos = 0, literal = 0, count = 0;
    while (pos < text.size()) {
        const char c = text[pos];
        if (c == '{') {
            if (pos + 1 >= text.size() || text[pos + 1] != '}') return -1;
            if (count + 2 > max_runs) return -1;
            runs[count].begin = static_cast<std::uint32_t>(literal);
            runs[count].size = static_cast<std::uint32_t>(pos - literal);
            ++count;
            pos += 2;
            literal = pos;
        } else if (c == '}') {
            return -1; // Escapes and stray braces keep the general formatter.
        } else {
            ++pos;
        }
    }
    if (count + 1 > max_runs) return -1;
    runs[count].begin = static_cast<std::uint32_t>(literal);
    runs[count].size = static_cast<std::uint32_t>(text.size() - literal);
    return static_cast<int>(count);
}

template <std::size_t Fields, bool StringFields = false>
inline bool plan_bare_arguments(std::string_view text, bare_run* runs) noexcept {
    if constexpr (Fields == 1) {
        if (text.size() > 0xFFFFFFFFu) return false;
        // One field needs no variable run counter or indexed stores. Check the
        // two literal spans directly, including stray/escaped braces in either.
        const auto pos = first_brace(text);
        if (text.size() - pos < 2 || text[pos] != '{' || text[pos + 1] != '}') return false;
        if (!has_no_braces(text.substr(pos + 2))) return false;
        runs[0] = {0, static_cast<std::uint32_t>(pos)};
        runs[1] = {static_cast<std::uint32_t>(pos + 2), static_cast<std::uint32_t>(text.size() - pos - 2)};
        return true;
    } else if constexpr (Fields >= 3 && Fields <= bare_max_fields) {
        if (text.size() > 0xFFFFFFFFu) return false;
        if (!StringFields && text.size() <= 16)
            return plan_bare_fields(text, runs, Fields + 1) == static_cast<int>(Fields);
        constexpr std::size_t scan = StringFields ? 4 : 3;
        std::size_t begin = 0;
        auto tail = text;
        for (std::size_t field = 0; field < Fields; ++field) {
            std::size_t pos = 0;
            // Short separators and an immediately adjacent field need no
            // word scan. This also declines nearby format specs cheaply.
            while (pos < scan && pos < tail.size() && tail[pos] != '{' && tail[pos] != '}') ++pos;
            if (pos == scan) pos += first_brace(tail.substr(pos));
            if (tail.size() - pos < 2 || tail[pos] != '{' || tail[pos + 1] != '}') return false;
            runs[field] = {static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(pos)};
            begin += pos + 2;
            tail.remove_prefix(pos + 2);
        }
        if (!has_no_braces(tail)) return false;
        runs[Fields] = {static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(tail.size())};
        return true;
    } else if constexpr (Fields <= bare_max_fields) {
        return plan_bare_fields(text, runs, Fields + 1) == static_cast<int>(Fields);
    } else {
        return false;
    }
}

// Appends bytes with a member the output type actually provides. std::string
// takes (pointer, size); fmt's memory buffer takes a pointer pair. Both also
// provide push_back, which is all the fast path needs besides this.
inline void buffer_append(std::string& out, const char* data, std::size_t size) { out.append(data, size); }
#if defined(CHLOG_USE_FMT)
inline void buffer_append(fmt::basic_memory_buffer<char, 250>& out, const char* data, std::size_t size) {
    out.append(data, data + size);
}
#endif

template <class Output>
inline void append_literal(Output& out, const char* text, const bare_run& run) {
    if (run.size) buffer_append(out, text + run.begin, run.size);
}

template <class T, class = void>
struct reserve_tail_aware : std::false_type {};
template <class T>
struct reserve_tail_aware<T, std::void_t<decltype(std::declval<T&>().reserve_tail(std::size_t{})),
                                         decltype(std::declval<T&>().commit_tail(std::size_t{}))>>
    : std::true_type {};

// True for an output that can hand out a writable tail. Numbers are then written
// where they belong instead of into a scratch buffer and copied.
template <class T>
inline constexpr bool has_reserve_tail = reserve_tail_aware<T>::value;

template <bool AfterFirst = false, class Output, class T>
inline void append_bare_value(Output& out, const T& value) {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool>) {
        static constexpr char yes[] = "true", no[] = "false";
        buffer_append(out, value ? yes : no, value ? 4u : 5u);
    } else if constexpr (std::is_same_v<U, char>) {
        out.push_back(value);
    } else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) {
        if (!value.empty()) buffer_append(out, value.data(), value.size());
    } else if constexpr (std::is_array_v<U> || std::is_pointer_v<U>) {
        const auto* text = value;
        const auto size = std::char_traits<char>::length(text);
        if (size) buffer_append(out, text, size);
    } else if constexpr (has_reserve_tail<Output>) {
        // After a long field, asking for 64 bytes can exhaust the growth
        // headroom even for a short suffix. Allow for one leading digit
        // beyond digits10 and a sign. Keep the single-field path unchanged.
        constexpr auto room = AfterFirst && std::is_integral_v<U>
            ? std::numeric_limits<U>::digits10 + 2 : 64;
        auto* digits = out.reserve_tail(room);
        const auto result = std::to_chars(digits, digits + room, value);
        out.commit_tail(static_cast<std::size_t>(result.ptr - digits));
    } else {
        char digits[64];
        const auto result = std::to_chars(digits, digits + sizeof(digits), value);
        buffer_append(out, digits, static_cast<std::size_t>(result.ptr - digits));
    }
}

// A null C string is undefined behaviour for the general formatter too, but fmt
// prints "(null)" for it. Rejecting it here keeps that diagnostic reachable by
// falling back instead of dereferencing the pointer.
//
// Non-finite floating point is rejected for a different reason: to_chars appends
// the NaN payload ("nan(snan)", "-nan(ind)"), while the default format spec must
// print just "nan" / "-nan", and the exact spelling is the implementation's. The
// general formatter settles it, and infinity and NaN are rare enough that losing
// the fast path for them costs nothing.
template <class T>
inline bool bare_argument_valid(const T& value) noexcept {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_pointer_v<U> &&
                  std::is_same_v<std::remove_cv_t<std::remove_pointer_t<U>>, char>)
        return value != nullptr;
    else if constexpr (std::is_floating_point_v<U>)
        return std::isfinite(value);
    else return true;
}

template <class... Args>
inline bool bare_arguments_valid(const Args&... args) noexcept {
    return (bare_argument_valid(args) && ...);
}

// Emits the literal that precedes one field and then the field itself, so a
// comma fold over the arguments walks the runs and the fields in lockstep.
template <class Output, class... Args, std::size_t... I>
inline void emit_bare_fields_impl(Output& out, const char* text, const bare_run* runs,
                                  std::index_sequence<I...>, const Args&... args) {
    ((append_literal(out, text, runs[I]), append_bare_value<(I != 0)>(out, args)), ...);
    append_literal(out, text, runs[sizeof...(Args)]);
}

// Emits a plan produced by plan_bare_arguments() for arguments already checked with
// bare_arguments_valid(). Declining and rendering are separate steps so a caller
// can decide before it takes any per-record bookkeeping (a log_guard must be
// entered exactly once per accepted record).
template <class Output, class... Args>
inline void emit_bare_fields(Output& out, const char* text, const bare_run* runs, const Args&... args) {
    emit_bare_fields_impl(out, text, runs, std::index_sequence_for<Args...>{}, args...);
}

// For Width <= count <= 2 * Width the ends cover the whole run. Both
// reads stay in range and overlapping stores write identical bytes.
template <std::size_t Width>
inline void copy_ends(char* dest, const char* source, std::size_t count) noexcept {
    std::memcpy(dest, source, Width);
    std::memcpy(dest + (count - Width), source + (count - Width), Width);
}

// Copies a short run inline instead of calling the C library. Record rendering is
// a long series of small copies (literal runs, field separators, digits), and on
// a dynamically linked target the call plus its lazy-binding stub costs more than
// the handful of bytes it moves. Longer runs are still handed to memcpy.
inline void copy_bytes(char* destination, const char* source, std::size_t count) noexcept {
    // For short variable-length runs, copy the first and last word. The
    // stores may overlap each other, and both loads stay inside the source.
    if (count > 16) std::memcpy(destination, source, count);
    else if (count >= 8) copy_ends<8>(destination, source, count);
    else if (count >= 4) copy_ends<4>(destination, source, count);
    else if (count) {
        destination[0] = source[0];
        destination[count / 2] = source[count / 2];
        destination[count - 1] = source[count - 1];
    }
}

template <class... Args>
inline constexpr bool one_integer_field = sizeof...(Args) == 1 &&
    ((std::is_integral_v<std::remove_cvref_t<Args>> &&
      !std::is_same_v<std::remove_cvref_t<Args>, char> &&
      !std::is_same_v<std::remove_cvref_t<Args>, bool>) && ...);

// Writable tail for a bare record whose maximum size has already
// been checked, including the scratch space for to_chars.
struct bare_cursor {
    char* next;
    char* reserve_tail(std::size_t) const noexcept { return next; }
    void commit_tail(std::size_t n) noexcept { next += n; }
    void push_back(char c) noexcept { *next++ = c; }
};
inline void buffer_append(bare_cursor& out, const char* data, std::size_t size) noexcept {
    copy_bytes(out.next, data, size);
    out.next += size;
}

// Avoid a memcpy call for 17-32 byte string values, without adding a
// length test to every separator copied by buffer_append.
template <bool>
inline void append_bare_value(bare_cursor& out, std::string_view value) noexcept {
    const auto n = value.size();
    if (n > 16 && n <= 32) copy_ends<16>(out.next, value.data(), n);
    else copy_bytes(out.next, value.data(), n);
    out.next += n;
}

// For a short format, both literal spans and the formatted integer fit on the
// stack. The caller can borrow the result for immediate synchronous dispatch.
template <int Base = 10, class Integer>
inline std::string_view short_integer_message(char (&buffer)[96], std::string_view text,
                                              const bare_run* runs, Integer value) noexcept {
    copy_bytes(buffer, text.data(), runs[0].size);
    auto* first = buffer + runs[0].size;
    auto* end = std::to_chars(first, first + 64, value, Base).ptr;
    copy_bytes(end, text.data() + runs[1].begin, runs[1].size);
    return {buffer, static_cast<std::size_t>(end - buffer) + runs[1].size};
}

// With only string arguments the parsed plan gives the exact rendered
// length. Reserve once for both the owning and the borrowed-message paths.
template <class Output, class... Args>
inline void emit_string_fields(Output& out, std::string_view text, const bare_run* runs, const Args&... args) {
    constexpr bool owned = std::is_same_v<Output, std::string>;
    const auto limit = [&] {
        if constexpr (owned) return out.max_size();
        else return static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
    }();
    const auto start = out.size();
    auto size = start;
    const auto add = [&](std::size_t n) {
        if (n > limit - size) throw std::length_error("chlog: rendered record too large");
        size += n;
    };
    add(text.size() - 2 * sizeof...(Args));
    (add(args.size()), ...);
    const auto length = size - start;
    char* dest;
    if constexpr (owned) {
        // Avoid zero-filling long strings immediately before copying them.
        if (length > 2048) {
            out.reserve(size);
            emit_bare_fields(out, text.data(), runs, args...);
            return;
        }
        out.resize(size);
        dest = out.data() + start;
    } else if constexpr (requires { out.reserve_final_tail(length); }) {
        dest = out.reserve_final_tail(length);
    } else dest = out.reserve_tail(length);

    const auto* literal = runs;
    const auto copy = [&](std::string_view value) {
        copy_bytes(dest, text.data() + literal->begin, literal->size);
        dest += literal->size;
        ++literal;
        copy_bytes(dest, value.data(), value.size());
        dest += value.size();
    };
    (copy(args), ...);
    copy_bytes(dest, text.data() + literal->begin, literal->size);
    if constexpr (!owned) out.commit_tail(length);
}

// For mixed text and integer fields, convert each number once and
// measure C strings once before reserving the complete record.
template <class T>
inline constexpr bool bare_text = plain_string_argument<T> ||
    std::is_pointer_v<std::remove_cvref_t<T>> || std::is_array_v<std::remove_cvref_t<T>>;

// A terminal string can grow the result directly. Measure longer
// argument lists when a variable-length string precedes another field.
template <class... Args>
inline constexpr bool measure_mixed_fields = [] {
    if constexpr (sizeof...(Args) >= 3 && sizeof...(Args) <= bare_max_fields &&
                  ((bare_text<Args> || std::is_integral_v<Args>) && ...)) {
        constexpr bool text[] = {(plain_string_argument<Args> || std::is_pointer_v<Args>)...};
        for (std::size_t i = 0; i + 1 < sizeof...(Args); ++i)
            if (text[i]) return true;
    }
    return false;
}();

template <class T, bool Text = bare_text<T>>
struct measured_field {
    char digits[std::numeric_limits<T>::digits10 + 2];
    std::string_view get(T value) noexcept {
        if constexpr (std::is_same_v<std::remove_cv_t<T>, bool>) return value ? "true" : "false";
        else if constexpr (std::is_same_v<std::remove_cv_t<T>, char>) {
            digits[0] = value;
            return {digits, 1};
        } else {
            auto* last = std::to_chars(digits, digits + sizeof(digits), value).ptr;
            return {digits, static_cast<std::size_t>(last - digits)};
        }
    }
};

template <class T>
struct measured_field<T, true> {
    std::string_view get(const T& value) noexcept { return std::string_view(value); }
};

template <class Output, class... Args>
inline bool format_bare_fields(Output& out, std::string_view text, const Args&... args) {
    constexpr auto max_runs = (std::min)(sizeof...(Args), bare_max_fields) + 1;
    bare_run runs[max_runs];
    if constexpr (std::is_same_v<Output, std::string> && sizeof...(Args) == 1 &&
                  (bare_text<Args> && ...)) {
        // Do not measure a C string until both the pointer and the format
        // are valid. A terminal field needs no suffix plan.
        if (!bare_arguments_valid(args...) || text.size() > 0xFFFFFFFFu) return false;
        if (text == "{}") {
            out.append(std::string_view(args)...);
            return true;
        }
        if (text.ends_with("{}")) {
            const auto prefix = text.substr(0, text.size() - 2);
            if (!has_no_braces(prefix)) return false;
            out.append(prefix);
            out.append(std::string_view(args)...);
            return true;
        }
        if (!plan_bare_arguments<1>(text, runs)) return false;
        emit_string_fields(out, text, runs, std::string_view(args)...);
        return true;
    }
    if (!plan_bare_arguments<sizeof...(Args)>(text, runs)) return false;
    if (!bare_arguments_valid(args...)) return false;
    if constexpr (std::is_same_v<Output, std::string> && one_integer_field<Args...>) {
        if (text.size() <= 32) {
            char storage[96];
            out.append(short_integer_message(storage, text, runs, args...));
            return true;
        }
    }
    if constexpr (std::is_same_v<Output, std::string> && sizeof...(Args) > 1 &&
                  (plain_string_argument<Args> && ...)) {
        emit_string_fields(out, text, runs, args...);
        return true;
    } else if constexpr (std::is_same_v<Output, std::string> && measure_mixed_fields<Args...>) {
        // The temporary digit buffers live through the entire emission.
        emit_string_fields(out, text, runs, measured_field<Args>{}.get(args)...);
        return true;
    }
    emit_bare_fields(out, text.data(), runs, args...);
    return true;
}

// Subtracting space maps printable ASCII to [0, 94]. Control bytes wrap
// above that range. A maximum reduction lets the compiler scan in vectors.
inline bool printable_ascii(std::string_view value) noexcept {
    unsigned char largest = 0;
    for (unsigned char c : value) {
        const auto offset = static_cast<unsigned char>(c - 32);
        largest = (std::max)(largest, offset);
    }
    return largest <= 94;
}

template <class Output>
inline void append_padding(Output& out, std::size_t count, char fill) {
    if (!count) return;
    if constexpr (has_reserve_tail<Output>) {
        std::memset(out.reserve_tail(count), fill, count);
        out.commit_tail(count);
    } else out.append(count, fill);
}

struct padded_string_plan {
    std::size_t prefix = 0, suffix = 0;
#if defined(CHLOG_USE_FMT)
    // fmt benefits from the smaller routing frame; the std path keeps native
    // counts to avoid slowing short padded fields with extra unpacking.
    using padding_size = std::uint16_t;
#else
    using padding_size = std::size_t;
#endif
    padding_size left = 0, right = 0;
    char fill = ' ';
};

// Restrict the shortcut to backends whose narrow formatter uses UTF-8 widths.
#if (defined(CHLOG_USE_FMT) && defined(FMT_UNICODE) && FMT_UNICODE && FMT_VERSION >= 120000) || \
    (!defined(CHLOG_USE_FMT) && defined(_LIBCPP_HAS_UNICODE) && _LIBCPP_HAS_UNICODE)
inline constexpr bool unicode_padding = true;
#else
inline constexpr bool unicode_padding = false;
#endif

// Reject other Unicode shapes before parsing a width or entering the emitter.
inline bool padding_candidate(std::string_view value) noexcept {
    if (value.empty()) return true;
    const auto first = static_cast<unsigned char>(value.front());
    if (first < 128) return true;
#if defined(CHLOG_USE_FMT)
    // The fmt route benefits from deferring the continuation-byte checks
    // to basic_han_width. Keep the early rejection on the std route.
    return unicode_padding && first >= 0xe4 && first <= 0xe9;
#else
    return unicode_padding && first >= 0xe4 && first <= 0xe9 && value.size() % 3 == 0 &&
           (static_cast<unsigned char>(value.back()) & 0xc0) == 0x80;
#endif
}

// Basic Han ideographs each occupy two columns and break between characters.
// Validate every byte so combining marks and malformed input reach the backend.
inline bool basic_han_width(std::string_view value, std::size_t& columns) noexcept {
    if (value.size() % 3 != 0) return false;
    const auto* bytes = reinterpret_cast<const unsigned char*>(value.data());
    for (std::size_t left = value.size(); left; left -= 3, bytes += 3) {
        const unsigned head = (static_cast<unsigned>(bytes[0]) << 8) | bytes[1];
        if (head - 0xe4b8u > 0xe9bfu - 0xe4b8u ||
            ((bytes[1] ^ 0x80u) | (bytes[2] ^ 0x80u)) >= 64) return false;
    }
    columns = value.size() / 3 * 2;
    return true;
}

template <bool Last = true>
inline bool plan_padded_field(std::string_view text, std::string_view value, std::size_t begin,
                              padded_string_plan& plan) noexcept {
    if (text.size() - begin < 4 || text[begin + 1] != ':') return false;
    auto pos = begin + 2;
    const auto aligned = [](char c) { return c == '<' || c == '>' || c == '^'; };
    char alignment = '<', fill = ' ';
    if (pos + 1 < text.size() && aligned(text[pos + 1])) {
        fill = text[pos++];
        if (fill < 32 || fill > 126 || fill == '{' || fill == '}') return false;
        alignment = text[pos++];
    } else if (aligned(text[pos])) alignment = text[pos++];
    // Zero flags, dynamic widths, precision and large widths keep the backend.
    if (pos == text.size()) return false;
    unsigned width = static_cast<unsigned>(text[pos++] - '0');
    if (width - 1 > 8) return false;
    while (pos < text.size()) {
        const auto digit = static_cast<unsigned>(text[pos] - '0');
        if (digit > 9) break;
        width = width * 10 + digit;
        if (width > 65535) return false;
        ++pos;
    }
    if (pos == text.size() || text[pos] != '}') return false;
    if constexpr (Last) {
        if (!has_no_braces(text.substr(pos + 1))) return false;
    }
    auto columns = value.size();
    if (!value.empty() && static_cast<unsigned char>(value.front()) >= 128) {
        if constexpr (!unicode_padding) return false;
        if (value.size() > width * 3 || !basic_han_width(value, columns)) return false;
    } else if (!printable_ascii(value)) return false;
    const auto padding = width > columns ? width - columns : 0;
    const auto left = alignment == '>' ? padding : alignment == '^' ? padding / 2 : 0;
    plan = {begin, pos + 1, static_cast<padded_string_plan::padding_size>(left), static_cast<padded_string_plan::padding_size>(padding - left), fill};
    return true;
}

// Include both literal spans and the padding before reserving any space.
inline std::size_t padded_size(std::size_t literals, std::string_view value, std::size_t padding) {
    constexpr auto limit = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
    if (value.size() > limit - padding || literals > limit - padding - value.size())
        throw std::length_error("chlog: rendered record too large");
    return literals + padding + value.size();
}

// Single-byte delimiters need no variable-length append.
template <class Output>
inline void append_string_literal(Output& out, const char* text, std::size_t size) {
    if constexpr (std::is_same_v<Output, std::string>) {
        if (size == 1) out.push_back(*text);
        else if (size) out.append(text, size);
    } else buffer_append(out, text, size);
}

template <class Output>
inline void emit_padded_string(Output& out, std::string_view text, std::string_view value,
                               const padded_string_plan& plan) {
    append_string_literal(out, text.data(), plan.prefix);
    append_padding(out, plan.left, plan.fill);
    if (!value.empty()) buffer_append(out, value.data(), value.size());
    append_padding(out, plan.right, plan.fill);
    append_string_literal(out, text.data() + plan.suffix, text.size() - plan.suffix);
}

template <class Output>
inline bool format_padded_string_at(Output& out, std::string_view text, std::string_view value, std::size_t begin) {
    padded_string_plan plan;
    if (!padding_candidate(value)) return false;
    if (begin == text.size() || text[begin] != '{' || !plan_padded_field(text, value, begin, plan)) return false;
    if constexpr (std::is_same_v<Output, std::string>) {
        const auto padding = static_cast<std::size_t>(plan.left) + plan.right;
        // A wide field or pad can force a second allocation for
        // the suffix. Reserve once when either is substantial.
        if (padding > 16 || value.size() >= 16)
            out.reserve(out.size() + (text.size() - plan.suffix) + plan.prefix + value.size() + padding);
    }
    emit_padded_string(out, text, value, plan);
    return true;
}

template <class Output>
inline bool format_padded_string(Output& out, std::string_view text, std::string_view value) {
    return format_padded_string_at(out, text, value, first_brace(text));
}

inline bool format_owned_string(std::string& out, std::string_view text, std::string_view value) {
    out.clear();
    // A leading field followed by a single byte needs no literal scan.
    if (text.size() == 3 && text.starts_with("{}")) {
        if (text.back() == '{' || text.back() == '}') return false;
        out.append(value);
        out.push_back(text.back());
        return true;
    }
    // A short prefix fits inline. With no suffix, appending the
    // value is the only operation that can grow the string.
    if (text.size() <= 16 && text.ends_with("{}")) {
        const auto prefix = text.size() - 2;
        if (!has_no_braces(text.substr(0, prefix))) return false;
        out.assign(text.data(), prefix);
        out.append(value);
        return true;
    }
    // Check a single opening delimiter before doing a full scan.
    const auto prefix = text.size() > 1 && text[0] != '}' && text[0] != '{' && text[1] == '{'
        ? std::size_t{1} : first_brace(text);
    if (text.size() - prefix < 2 || text[prefix] != '{') return false;
    if (text[prefix + 1] != '}')
        return format_padded_string_at(out, text, value, prefix);
    if (!has_no_braces(text.substr(prefix + 2))) return false;
    const auto suffix = text.size() - prefix - 2;
    if (text.size() - 2 > out.max_size() || value.size() > out.max_size() - (text.size() - 2))
        throw std::length_error("chlog: rendered record too large");
    const auto size = prefix + value.size() + suffix;
    // For short records one assignment avoids three string appends.
    // Copy larger values directly into the final allocation.
    if (size <= 64) {
        char storage[64];
        copy_bytes(storage, text.data(), prefix);
        copy_bytes(storage + prefix, value.data(), value.size());
        copy_bytes(storage + prefix + value.size(), text.data() + prefix + 2, suffix);
        out.assign(storage, size);
    } else {
        out.reserve(size);
        append_string_literal(out, text.data(), prefix);
        out.append(value);
        append_string_literal(out, text.data() + prefix + 2, suffix);
    }
    return true;
}

// A single padded string before or after numeric fields. A leading
// string can take its width from the next argument. Other field orders
// and explicit indexing stay with the backend.
template <class T>
inline constexpr bool padded_argument = (bare_field_argument<T> && (bare_text<T> || one_integer_field<T>)) ||
    ((std::is_same_v<T, float> || std::is_same_v<T, double>) &&
     requires(char* p, T value) { std::to_chars(p, p, value, std::chars_format::fixed, 0); });

enum class padded_layout { none, leading, trailing };
template <class... Args>
inline constexpr auto padded_layout_for = [] {
    if constexpr (sizeof...(Args) >= 2 && sizeof...(Args) <= bare_max_fields &&
                  (padded_argument<std::remove_cvref_t<Args>> && ...) &&
                  (0 + ... + int(bare_text<Args>)) == 1) {
        constexpr bool strings[] = {bare_text<Args>...};
        if (strings[sizeof...(Args) - 1]) return padded_layout::trailing;
        if (strings[0] && !(std::is_floating_point_v<std::remove_cvref_t<Args>> || ...))
            return padded_layout::leading;
    }
    return padded_layout::none;
}();

template <class... Args>
inline bool padded_candidate(std::string_view text) noexcept {
    if constexpr (padded_layout_for<Args...> == padded_layout::trailing) {
        return text.size() >= 6 && text.back() == '}' &&
            static_cast<unsigned>(text[text.size() - 2] - '0') <= 9;
    } else if constexpr (padded_layout_for<Args...> == padded_layout::leading) {
        if (text.size() < 5) return false;
        const auto p = first_brace(text);
        return text.size() - p >= 5 && text[p + 1] == ':' && text[p + 2] != '}';
    } else return false;
}

// Only the numeric fields and literal spans use scratch space. Keep the
// potentially long string borrowed and reuse the single-field emitter.
struct padded_record {
    char storage[256];
    std::size_t used = 0;
    std::string_view value;
    padded_string_plan plan;
    char pending = 0; // Alignment waiting for a dynamic width.

    bool append(std::string_view s) noexcept {
        if (s.size() > sizeof(storage) - used) return false;
        copy_bytes(storage + used, s.data(), s.size());
        used += s.size();
        return true;
    }

    static bool parse_number(std::string_view& s, unsigned& n) noexcept {
        if (s.empty() || static_cast<unsigned>(s.front() - '0') > 9) return false;
        n = 0;
        do {
            n = n * 10 + static_cast<unsigned>(s.front() - '0');
            if (n > 255) return false;
            s.remove_prefix(1);
        } while (!s.empty() && static_cast<unsigned>(s.front() - '0') <= 9);
        return true;
    }

    template <class T>
    bool parse_field(std::string_view& text, const T& arg) {
        if (pending) {
            if constexpr (std::is_same_v<T, int> || std::is_same_v<T, unsigned>) {
                if (arg < 1 || arg > 65535) return false;
                const auto width = static_cast<std::size_t>(arg);
                const auto extra = width > value.size() ? width - value.size() : 0;
                const auto left = pending == '>' ? extra : pending == '^' ? extra / 2 : 0;
                plan.left = static_cast<padded_string_plan::padding_size>(left);
                plan.right = static_cast<padded_string_plan::padding_size>(extra - left);
                pending = 0;
                return true;
            }
            return false;
        }
        const auto pos = first_brace(text);
        if (text.size() - pos < 2 || text[pos] != '{' || !append(text.substr(0, pos))) return false;
        text.remove_prefix(pos);
        if constexpr (bare_text<T>) {
            if (text.size() < 4 || !text.starts_with("{:") || !bare_argument_valid(arg)) return false;
            if constexpr (std::is_array_v<T>) {
                // Backends differ on embedded NULs in arrays. Require the
                // first terminator to be the final byte of a known extent.
                constexpr auto n = std::extent_v<T>;
                if constexpr (n == 0) return false;
                else {
                    if (std::char_traits<char>::find(arg, n, '\0') != arg + n - 1) return false;
                    value = {arg, n - 1};
                }
            } else value = std::string_view(arg);
            const char c = text[2];
            const auto body = c == '<' || c == '>' || c == '^' ? 3u : 2u;
            if (text.substr(body).starts_with("{}}")) {
                if (!printable_ascii(value)) return false;
                pending = body == 2 ? '<' : c;
                text.remove_prefix(body + 3);
            } else {
                if (!plan_padded_field<false>(text, value, 0, plan)) return false;
                text.remove_prefix(plan.suffix);
            }
            plan.prefix = plan.suffix = used;
            return true;
        } else {
            if (text[1] != ':' && text[1] != '}') return false;
            text.remove_prefix(text[1] == ':' ? 2 : 1);
            auto* first = storage + used;
            auto* end = storage + sizeof(storage);
            if constexpr (std::is_floating_point_v<T>) {
                if (!text.starts_with('.') || !std::isfinite(arg)) return false;
                text.remove_prefix(1);
                unsigned precision;
                // Do not accept arbitrarily long runs of leading zeroes.
                if (text.starts_with('0') && !text.starts_with("0f}")) return false;
                if (!parse_number(text, precision) || precision > 18 || !text.starts_with("f}")) return false;
                text.remove_prefix(2);
                auto r = std::to_chars(first, end, arg, std::chars_format::fixed, static_cast<int>(precision));
                if (r.ec != std::errc{}) return false;
                used += static_cast<std::size_t>(r.ptr - first);
            } else {
                unsigned width = 0;
                if (text.starts_with('0')) {
                    text.remove_prefix(1);
                    if (text.starts_with('0') || !parse_number(text, width)) return false;
                    if constexpr (std::is_signed_v<T>) {
                        if (arg < 0) return false;
                    }
                }
                const bool upper = text.starts_with('X');
                const bool hex = upper || text.starts_with('x');
                if (hex || text.starts_with('d')) text.remove_prefix(1);
                if (!text.starts_with('}')) return false;
                text.remove_prefix(1);
                if (width > sizeof(storage) - used) return false;
                auto r = std::to_chars(first, end, arg, hex ? 16 : 10);
                if (r.ec != std::errc{}) return false;
                if (upper) {
                    for (auto* p = first; p != r.ptr; ++p)
                        if (*p >= 'a' && *p <= 'f') *p = static_cast<char>(*p - 'a' + 'A');
                }
                const auto count = static_cast<std::size_t>(r.ptr - first);
                if (count < width) {
                    std::memmove(first + (width - count), first, count);
                    std::memset(first, '0', width - count);
                }
                used += (std::max)(std::size_t{width}, count);
            }
            return true;
        }
    }

    template <class... Args>
    bool parse(std::string_view text, const Args&... args) {
        // Neither the destination nor the logger is touched on rejection.
        return (parse_field(text, args) && ...) && !pending && has_no_braces(text) && append(text);
    }

    std::size_t size() const { return padded_size(used, value, plan.left + plan.right); }

    std::string_view literals() const noexcept { return {storage, used}; }
};

template <class... Args>
inline bool format_padded_record(std::string& out, std::string_view text, const Args&... args) {
    padded_record record;
    if (!record.parse(text, args...)) return false;
    out.clear();
    out.reserve(record.size());
    emit_padded_string(out, record.literals(), record.value, record.plan);
    return true;
}

// Format into the event's final owning string. Bare fields and literal/string
// messages avoid returning and then moving another small-string buffer.
template <class... Args>
inline void format_payload_to(std::string& out, format_string<Args...> fmt, Args&&... args) {
    if constexpr (plain_string_argument<Args...>) {
        // Formatting an rvalue still does not consume the caller's argument.
        if (format_view<Args...>(fmt) == "{}") { out.assign(std::string_view(args)...); return; }
    }
    if constexpr (sizeof...(Args) == 0) {
        const auto text = format_view<>(fmt);
        if (has_no_braces(text)) { out.assign(text); return; }
    }
    if constexpr (plain_string_argument<Args...>) {
        if (format_owned_string(out, format_view<Args...>(fmt), std::string_view(args)...)) return;
    } else if constexpr (bare_field_arguments<Args...>) {
        out.clear();
        if (format_bare_fields(out, format_view<Args...>(fmt), args...)) return;
    }
    if constexpr (padded_layout_for<Args...> != padded_layout::none) {
        const auto text = format_view<Args...>(fmt);
        if (padded_candidate<Args...>(text) && format_padded_record(out, text, args...)) return;
    }
#if defined(CHLOG_USE_FMT)
    out = fmt::format(fmt, std::forward<Args>(args)...);
#else
    out = std::format(fmt, std::forward<Args>(args)...);
#endif
}

template <class... Args>
inline void vformat_payload_to(std::string& out, std::string_view fmt, Args&&... args) {
    if constexpr (plain_string_argument<Args...>) {
        if (fmt == "{}") { out.assign(std::string_view(args)...); return; }
    }
    if constexpr (sizeof...(Args) == 0) {
        if (has_no_braces(fmt)) { out.assign(fmt); return; }
    }
    if constexpr (plain_string_argument<Args...>) {
        if (format_owned_string(out, fmt, std::string_view(args)...)) return;
    } else if constexpr (bare_field_arguments<Args...>) {
        out.clear();
        if (format_bare_fields(out, fmt, args...)) return;
    }
    if constexpr (padded_layout_for<Args...> != padded_layout::none) {
        if (padded_candidate<Args...>(fmt) && format_padded_record(out, fmt, args...)) return;
    }
#if defined(CHLOG_USE_FMT)
    out = fmt::vformat(fmt::string_view(fmt.data(), fmt.size()), fmt::make_format_args(args...));
#else
    out = std::vformat(fmt, std::make_format_args(args...));
#endif
}

template <class... Args>
inline std::string format_payload(format_string<Args...> fmt, Args&&... args) {
    std::string out;
    format_payload_to(out, fmt, std::forward<Args>(args)...);
    return out;
}

template <class... Args>
inline std::string vformat_payload(std::string_view fmt, Args&&... args) {
    std::string out;
    vformat_payload_to(out, fmt, std::forward<Args>(args)...);
    return out;
}


}  // namespace detail

// =========================== Levels & Config ===========================

enum class level : int { trace, debug, info, warn, error, critical, off };

inline constexpr std::string_view level_name(level lv) noexcept {
    switch (lv) {
        case level::trace: return "TRACE";
        case level::debug: return "DEBUG";
        case level::info: return "INFO";
        case level::warn: return "WARN";
        case level::error: return "ERROR";
        case level::critical: return "CRITICAL";
        case level::off: return "OFF";
    }
    return "UNKNOWN";
}

inline constexpr int level_weight(level lv) noexcept {
    switch (lv) {
        case level::trace: return 1;
        case level::debug: return 1;
        case level::info: return 2;
        case level::warn: return 3;
        case level::error: return 4;
        case level::critical: return 5;
        case level::off: return 0;
    }
    return 0;
}

namespace detail {
inline constexpr char sink_pattern[] = "[{date} {time}.{ms}][{lvl}][{name}] {msg}";
inline constexpr char logger_pattern[] = "[{date} {time}.{ms}][{lvl}][tid={tid}][{name}] {msg}";
} // namespace detail

struct logger_config {
    std::string name = "default";
    chlog::level level = chlog::level::info;

    // Single-threaded mode:
    // - Optimized for the case where ALL logging calls happen from a single thread.
    // - Not thread-safe by design (do not call logger/sinks from multiple threads).
    // - Forces async + parallel_sinks off to avoid background threads and cross-thread sink writes.
    bool single_threaded = false;

    // Pattern tokens: {ts} {date} {time} {ms} {lvl} {tid} {name} {msg} {file} {line} {func}
    // Special pattern: {json} outputs a structured JSON line.
    std::string pattern = detail::logger_pattern;

    // Metadata capture controls.
    // These are performance-critical in tight loops. If your pattern is "{msg}" and your sinks
    // don't rely on metadata fields, disabling these avoids per-call work.
    bool capture_timestamp = true;
    bool capture_thread_id = true;
    bool capture_logger_name = true;
    bool capture_source_location = true;

    chlog::level flush_on_level = chlog::level::error;

    struct async_cfg {
        bool enabled = false;
        std::size_t queue_capacity = 1u << 14; // 16384
        std::size_t batch_max = 256;
        std::chrono::milliseconds flush_every{500};

        // When full:
        // - true: drop low priority first (trace/debug/info), keep warn+
        // - false: block producers
        bool drop_when_full = true;

        // true: reserve a separate queue for warn+; false: one FIFO queue.
        bool weighted_queue = true;
    } async;

    bool parallel_sinks = true;
    std::size_t sink_pool_size = 0; // 0 => one worker per sink (also forces a pool with one sink if > 0)
    std::size_t sink_queue_capacity = 1024; // bounded pending tasks; producers block when full
};

// =========================== Events & Metrics ===========================

struct log_event {
    std::chrono::system_clock::time_point ts;
    level lvl{};
    std::thread::id tid{};
    std::string name;
    std::string payload;
    std::uint64_t seq{};

    std::source_location loc{};
};

// Views are valid only during the sink callback. Copy to log_event to retain a
// record beyond that callback; asynchronous and parallel dispatch still own data.
struct log_event_view {
    std::chrono::system_clock::time_point ts{};
    level lvl{};
    std::thread::id tid{};
    std::string_view name, payload;
    std::uint64_t seq{};
    std::source_location loc{};
    log_event own() const { return {ts, lvl, tid, std::string(name), std::string(payload), seq, loc}; }
};

namespace detail {
// The logger name is immutable and owned by logger. Queue only its capture flag;
// materialize the public owning log_event on the consumer thread.
struct queued_payload {
    std::chrono::system_clock::time_point ts{};
    std::thread::id tid{};
    std::string payload;
    std::uint64_t seq{};
    std::source_location loc{};
};
struct queued_event : queued_payload {
    level lvl{};
    bool capture_name = false;
    queued_event() = default;
    queued_event(log_event&& e, bool named) noexcept
        : queued_payload{e.ts, e.tid, std::move(e.payload), e.seq, e.loc}, lvl(e.lvl), capture_name(named) {}
    queued_event(queued_payload&& data, std::size_t tag) noexcept
        : queued_payload(std::move(data)), lvl(static_cast<level>(static_cast<int>(tag >> 2))),
          capture_name((tag & 2) != 0) {}
};
} // namespace detail

struct metrics_snapshot {
    std::size_t dropped{};
    std::size_t enqueued{};
    std::size_t dequeued{};
    std::size_t flushed{};
    std::size_t queue_size{};
    std::size_t errors{}; // formatting and sink failures
};

struct metrics {
    std::atomic<std::size_t> dropped{0};
    std::atomic<std::size_t> enqueued{0};
    alignas(64) std::atomic<std::size_t> dequeued{0};
    std::atomic<std::size_t> flushed{0};
    std::atomic<std::size_t> queue_size{0};
    std::atomic<std::size_t> errors{0};
};

// =========================== Time / Formatting Utils ===========================

inline std::tm localtime_safe(std::time_t t) noexcept {
    std::tm tm{};
#ifdef _WIN32
    const bool valid = t >= 0 && ::localtime_s(&tm, &t) == 0;
#else
    const bool valid = ::localtime_r(&t, &tm) != nullptr;
#endif
    if (!valid) {
        // Windows CRT rejects pre-epoch timestamps. Fall back to a valid UTC
        // calendar instead of passing an invalid tm to strftime's CRT handler.
        const std::chrono::sys_seconds tp{std::chrono::seconds{t}};
        const auto day = std::chrono::floor<std::chrono::days>(tp);
        const std::chrono::year_month_day date{day};
        const std::chrono::hh_mm_ss time{tp - day};
        tm = {};
        tm.tm_year = static_cast<int>(date.year()) - 1900;
        tm.tm_mon = static_cast<int>(static_cast<unsigned>(date.month())) - 1;
        tm.tm_mday = static_cast<int>(static_cast<unsigned>(date.day()));
        tm.tm_hour = static_cast<int>(time.hours().count());
        tm.tm_min = static_cast<int>(time.minutes().count());
        tm.tm_sec = static_cast<int>(time.seconds().count());
    }
    return tm;
}

namespace detail {

// Storage blocks for records that outgrow the inline capacity of text_buffer.
//
// Without this, every record longer than the inline area costs one allocation
// and one free, even when the same thread immediately logs another record of
// the same shape - the buffer itself is a local, so its block died with it.
// Blocks up to block_retain_limit are therefore returned to a short per-thread
// free list instead of being deleted, and grow() takes one from that list
// before asking the allocator.
//
// Ownership stays exclusive: the list only ever holds blocks that no live
// buffer points at. A sink rendering while an enclosing record buffer is still
// alive (dispatch happens before the producer's buffer is destroyed) simply
// takes the second block, so nothing is ever shared and a sink that logs from
// inside its own log() cannot alias either. At most two blocks are kept and
// anything larger than block_retain_limit is freed at once, so a thread never
// pins more than 2 * block_retain_limit bytes no matter what it logged; the
// list is destroyed when the thread ends and releases everything it still holds.
inline constexpr std::size_t block_retain_limit = 8192;

class block_list;

// Whether this thread's list is still alive. A thread_local with a trivial
// destructor has a lifetime that lasts until the thread ends, with no
// destruction order to worry about, so this flag can still be read after the
// list's own destructor has run. That happens when a thread_local object that
// was created before the list logs a long record on its way out.
inline bool& local_blocks_alive() noexcept;

class block_list {
public:
    block_list() = default;
    ~block_list() noexcept {
        clear();
        local_blocks_alive() = false;
    }
    block_list(const block_list&) = delete;
    block_list& operator=(const block_list&) = delete;

    // Smallest retained block that can hold `need` bytes; nullptr when none
    // fits. Best fit keeps the larger blocks available for the longer record.
    char* take(std::size_t need, std::size_t& size) noexcept {
        std::size_t best = count_;
        for (std::size_t i = 0; i < count_; ++i)
            if (sizes_[i] >= need && (best == count_ || sizes_[i] < sizes_[best])) best = i;
        if (best == count_) return nullptr;
        char* block = blocks_[best];
        size = sizes_[best];
        --count_;
        blocks_[best] = blocks_[count_];
        sizes_[best] = sizes_[count_];
        return block;
    }
    void put(char* block, std::size_t size) noexcept {
        if (count_ == slots) {
            // Full. Keep the larger of the smallest resident block and the
            // incoming one instead of always dropping the newcomer: a record
            // whose length drifts by a byte (an extra digit in {seq}) would
            // otherwise leave two blocks that are each one byte too small and
            // evict every block that could have served the next record.
            std::size_t victim = 0;
            for (std::size_t i = 1; i < slots; ++i)
                if (sizes_[i] < sizes_[victim]) victim = i;
            if (sizes_[victim] >= size) {
                ::operator delete[](block);
                return;
            }
            ::operator delete[](blocks_[victim]);
            blocks_[victim] = block;
            sizes_[victim] = size;
            return;
        }
        blocks_[count_] = block;
        sizes_[count_] = size;
        ++count_;
    }
private:
    void clear() noexcept {
        for (std::size_t i = 0; i < count_; ++i) ::operator delete[](blocks_[i]);
        count_ = 0;
    }
    static constexpr std::size_t slots = 2;
    char* blocks_[slots]{};
    std::size_t sizes_[slots]{};
    std::size_t count_ = 0;
};

inline block_list& local_blocks() noexcept {
    static thread_local block_list list;
    return list;
}

inline bool& local_blocks_alive() noexcept {
    static thread_local bool alive = true;
    return alive;
}

// Returning a block to the thread-local list from the destructor.
//
// This is deliberately not inlined. text_buffer is destroyed once per record,
// including every record that stayed inside the inline area and never touched
// the free list, so the destructor must stay small enough that callers inline
// it down to the heap_ test; pulling the list bookkeeping (and the thread-local
// guard that reaches it) into the destructor body instead costs an out-of-line
// call per record.
//
// The alive test is what keeps a record logged from a thread_local destructor
// safe: if that destructor outlives the list, the block is released directly
// instead of being handed to a destroyed object.
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
inline void recycle_block(char* block, std::size_t size) noexcept {
    // Oversized blocks never enter the cache or initialize its TLS.
    if (size <= block_retain_limit && local_blocks_alive()) local_blocks().put(block, size);
    else ::operator delete[](block);
}

// A record-local buffer: short output stays on the stack. A record that
// outgrows the inline area takes its block from local_blocks() on the way up
// and hands it back on the way out, so only the first long record of a given
// shape on a thread touches the allocator.
class text_buffer {
public:
    static constexpr std::size_t inline_capacity = 2048;
    static constexpr std::size_t growth_headroom = 64;
    using value_type = char;
    text_buffer() = default;
    text_buffer(const text_buffer&) = delete;
    text_buffer& operator=(const text_buffer&) = delete;
    ~text_buffer() noexcept {
        // Guarded by the null test first: a record that stayed inline never
        // reaches the thread-local, which is the overwhelmingly common case.
        if (heap_) recycle_block(heap_.release(), capacity_);
    }
    const char* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }
    std::string_view view() const noexcept { return {data_, size_}; }
    void append(const char* text, std::size_t count) {
        if (count > capacity_ - size_) grow(count);
        if (count) copy_bytes(data_ + size_, text, count);
        size_ += count;
    }
    void append(std::string_view text) { append(text.data(), text.size()); }
    text_buffer& operator+=(std::string_view text) { append(text); return *this; }
    void push_back(char c) {
        if (size_ == capacity_) grow(1);
        data_[size_++] = c;
    }
    // Room for a producer that writes the bytes itself, for example std::to_chars
    // for a number: it skips both an intermediate buffer and the copy of it. Only
    // the bytes passed to commit_tail() are ever part of the value.
    char* reserve_tail(std::size_t count) {
        if (count > capacity_ - size_) grow(count);
        return data_ + size_;
    }
    // The last write knows the full record size. Growth headroom must
    // not make an otherwise reusable block too large for the cache.
    char* reserve_final_tail(std::size_t count) {
        if (count > capacity_ - size_) grow<true>(count);
        return data_ + size_;
    }
    char* available_tail(std::size_t count) noexcept {
        return count <= capacity_ - size_ ? data_ + size_ : nullptr;
    }
    void commit_tail(std::size_t count) noexcept { size_ += count; }
private:
    template <bool Complete = false>
    void grow(std::size_t extra) {
        constexpr auto limit = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
        if (extra > limit - size_) throw std::length_error("chlog: rendered record too large");
        const auto required = size_ + extra;
        // Leave room for the newline and small suffixes after a large payload.
        auto next = (std::max)(required + (std::min)(growth_headroom, limit - required),
                               capacity_ + (std::min)(capacity_ / 2, limit - capacity_));
        if constexpr (Complete) {
            next = required > block_retain_limit ? required : (std::min)(next, block_retain_limit);
        }
        std::size_t reused = 0;
        // Reuse asks only for the bytes actually needed, not for the growth
        // headroom above: a resident block that fits the record exactly is
        // still reusable, and rejecting it would allocate a fresh block (and
        // retain the old one) every time a record grows by a byte - an extra
        // digit in {seq} is enough. The headroom matters only when allocating.
        // A grow from a thread_local destructor can run after the list is gone,
        // in which case this allocates as it did before the free list existed.
        char* block = required <= block_retain_limit && local_blocks_alive()
            ? local_blocks().take(required, reused) : nullptr;
        if (block) {
            if (size_) copy_bytes(block, data_, size_);
            heap_.reset(block);
            data_ = block;
            capacity_ = reused;
            return;
        }
        auto storage = std::unique_ptr<char[]>(new char[next]);
        if (size_) copy_bytes(storage.get(), data_, size_);
        heap_ = std::move(storage);
        data_ = heap_.get();
        capacity_ = next;
    }
    char inline_[inline_capacity];
    std::unique_ptr<char[]> heap_;
    char* data_ = inline_;
    std::size_t size_ = 0, capacity_ = sizeof(inline_);
};

// The file sink consumes both spans before returning from the callback.
struct file_line : text_buffer {
    std::string_view payload_tail;
};

template <class Output>
inline void append_final_payload(Output& out, std::string_view payload) {
    if constexpr (std::is_same_v<Output, file_line>) out.payload_tail = payload;
    else out += payload;
}

// Overlapping fixed-width stores remain wholly inside the requested pad.
inline void fill_padding(char* dest, char fill, std::size_t count) noexcept {
    if (!count) return;
    if (count > 16) std::memset(dest, fill, count);
    else if (count >= 8) {
        std::memset(dest, fill, 8);
        std::memset(dest + (count - 8), fill, 8);
    } else if (count >= 4) {
        std::memset(dest, fill, 4);
        std::memset(dest + (count - 4), fill, 4);
    } else {
        dest[0] = dest[count / 2] = dest[count - 1] = fill;
    }
}

// Compile a single write for each destination. A raw span already has
// exactly the required room. A growing buffer reserves its own tail.
template <class Destination>
inline void write_padded_string(Destination* out, std::string_view text, std::string_view value,
                                const padded_string_plan& plan) {
    const auto suffix = text.size() - plan.suffix;
    const std::size_t padding = plan.left + plan.right;
    std::size_t size = 0;
    char* dest;
    if constexpr (std::is_same_v<Destination, text_buffer>) {
        size = padded_size(plan.prefix + suffix, value, padding);
        dest = out->reserve_final_tail(size);
    } else dest = out;
    copy_bytes(dest, text.data(), plan.prefix);
    dest += plan.prefix;
    const auto field_size = padding + value.size();
    if (plan.left && plan.right && value.size() <= 64) {
        // For a short centered payload, one fill covers both pads.
        std::memset(dest, plan.fill, field_size);
        copy_bytes(dest + plan.left, value.data(), value.size());
    } else {
        fill_padding(dest, plan.fill, plan.left);
        copy_bytes(dest + plan.left, value.data(), value.size());
        fill_padding(dest + plan.left + value.size(), plan.fill, plan.right);
    }
    copy_bytes(dest + field_size, text.data() + plan.suffix, suffix);
    if constexpr (std::is_same_v<Destination, text_buffer>) out->commit_tail(size);
}

inline void emit_padded_string(text_buffer& out, std::string_view text, std::string_view value,
                               const padded_string_plan& plan) {
    write_padded_string(&out, text, value, plan);
}

// The rendering helpers below are declared with the fast-formatting group much
// earlier in this namespace, but this overload can only be written once
// text_buffer is complete. Both are found by argument-dependent lookup at the
// point where the helper templates are instantiated, so the split is invisible
// to callers.
inline void buffer_append(text_buffer& out, const char* data, std::size_t size) { out.append(data, size); }

#if defined(CHLOG_USE_FMT)
// Preserve fmt's contiguous-buffer fast path while sharing the bounded block
// cache with text_buffer. A reused block can be larger than requested;
// advertise only the requested span on deallocation.
// This is conservative (never exposes unallocated bytes) and keeps the same
// two-block / 8192-byte-per-block retention bound.
template <class T>
struct buffer_allocator {
    using value_type = T;
    using is_always_equal = std::true_type;
    buffer_allocator() = default;
    template <class U> buffer_allocator(const buffer_allocator<U>&) noexcept {}
    T* allocate(std::size_t count) {
        if constexpr (std::is_same_v<T, char>) {
            std::size_t capacity = 0;
            if (local_blocks_alive())
                if (auto* block = local_blocks().take(count, capacity)) return block;
            return new char[count];
        } else return std::allocator<T>{}.allocate(count);
    }
    void deallocate(T* block, std::size_t count) noexcept {
        if constexpr (std::is_same_v<T, char>) recycle_block(block, count);
        else std::allocator<T>{}.deallocate(block, count);
    }
    template <class U> bool operator==(const buffer_allocator<U>&) const noexcept { return true; }
};
#endif

// The owning sink serializes access, or explicitly operates in single-threaded
// mode. Accumulate short records before entering the CRT; large writes bypass
// the buffer. Storage is allocated on first use and retained across rotation.
class file_writer {
public:
    explicit file_writer(std::size_t capacity = 64 * 1024) : buffer_capacity_(capacity) {
        if (!capacity) throw std::invalid_argument("chlog: write buffer must be positive");
    }
    file_writer(const file_writer&) = delete;
    file_writer& operator=(const file_writer&) = delete;
    ~file_writer() { try { close(); } catch (...) {} }
    bool is_open() const noexcept { return file_ != nullptr; }
    void open(const std::filesystem::path& path) {
        if (file_) throw std::logic_error("chlog: file already open");
#ifdef _WIN32
        // Preserve stream-style sharing so readers can tail an active log.
        file_ = ::_wfsopen(path.c_str(), L"ab", _SH_DENYNO);
#else
        file_ = std::fopen(path.c_str(), "ab");
#endif
        if (!file_) fail();
        error_ = 0;
        used_ = 0;
        // Use one buffering layer. The CRT still owns the file handle and keeps
        // platform path/sharing semantics, but allocates no second data buffer.
        if (std::setvbuf(file_, nullptr, _IONBF, 0) != 0) fail();
    }
    void write(const char* data, std::size_t size) {
        check();
        if (buffer_ && size <= buffer_size_ - used_) {
            if (size) std::memcpy(buffer_.get() + used_, data, size);
            used_ += size;
            return;
        }
        write_tail(data, size);
    }
    void write_line(std::string_view text) {
        const auto used = used_;
        if (!error_ && file_ && text.size() < buffer_size_ - used) {
            auto* dest = buffer_.get() + used;
            const auto count = text.size();
            if (count > 128) std::memcpy(dest, text.data(), count);
            else if (count >= 64) copy_ends<64>(dest, text.data(), count);
            else if (count >= 32) copy_ends<32>(dest, text.data(), count);
            else if (count >= 16) copy_ends<16>(dest, text.data(), count);
            else copy_bytes(dest, text.data(), count);
            dest[count] = '\n';
            used_ = used + count + 1;
            return;
        }
        write_line_slow(text);
    }
    void write_line(file_line& line) {
        const auto prefix = line.view();
        const auto payload = line.payload_tail;
        check();
        const auto size = prefix.size() + payload.size();
        const auto used = used_;
        if (size < buffer_size_ - used) {
            auto* dest = buffer_.get() + used;
            if (!prefix.empty()) std::memcpy(dest, prefix.data(), prefix.size());
            if (!payload.empty()) std::memcpy(dest + prefix.size(), payload.data(), payload.size());
            dest[size] = '\n';
            used_ = used + size + 1;
            return;
        }
        if (payload.size() > block_retain_limit && payload.size() >= buffer_capacity_) {
            write_large_line(prefix, payload);
            return;
        }
        if (size > text_buffer::inline_capacity && buffer_size_ == buffer_capacity_) {
            // A full-sized buffer can drain but cannot allocate again.
            write(prefix.data(), prefix.size());
            write_line(payload);
            return;
        }
        write_split_slow(line);
    }
    void flush() {
        check();
        drain();
#ifdef _WIN32
        const auto result = ::_fflush_nolock(file_);
#else
        const auto result = std::fflush(file_);
#endif
        if (result != 0) fail();
    }
    void close() {
        if (!file_) return;
        try { flush(); }
        catch (...) {
            std::fclose(std::exchange(file_, nullptr));
            used_ = 0;
            throw;
        }
        auto* file = std::exchange(file_, nullptr);
        error_ = 0;
        if (std::fclose(file) != 0) fail();
    }
private:
    // Keep partial writes and first allocation outside the buffered hot path.
#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void write_line_slow(std::string_view line) {
        write(line.data(), line.size());
        write("\n", 1);
    }
    void write_split_slow(file_line& line) {
        const auto prefix = line.view();
        const auto payload = line.payload_tail;
        const auto size = prefix.size() + payload.size();
        const auto used = used_;
        if (size < buffer_capacity_ - used) {
            // The complete record fits after initial allocation or growth.
            // Allocate before writing either span so failure leaves no prefix.
            const auto capacity = !buffer_ && size < 4096
                ? (std::min)(buffer_capacity_, std::size_t{4096}) : buffer_capacity_;
            auto storage = std::unique_ptr<char[]>(new char[capacity]);
            if (used) std::memcpy(storage.get(), buffer_.get(), used);
            buffer_ = std::move(storage);
            buffer_size_ = capacity;
            write(prefix.data(), prefix.size());
            write_line(payload);
            return;
        }
        // A drain can still require an allocation. Assemble before writing
        // any prefix to a buffer that could grow.
        line.append(payload);
        write_line(line.view());
    }
    void write_large_line(std::string_view prefix, std::string_view payload) {
        // Reserve space for the newline before emitting any part of the record.
        if (!buffer_) {
            const auto initial = (std::min)(buffer_capacity_, std::size_t{4096});
            buffer_.reset(new char[initial]);
            buffer_size_ = initial;
        }
        if (prefix.size() <= buffer_size_ - used_) {
            if (!prefix.empty()) std::memcpy(buffer_.get() + used_, prefix.data(), prefix.size());
            used_ += prefix.size();
            drain();
        } else {
            drain();
            write_direct(prefix.data(), prefix.size());
        }
        write_direct(payload.data(), payload.size());
        buffer_[0] = '\n';
        used_ = 1;
    }
    void write_direct(const char* data, std::size_t size) {
#ifdef _WIN32
        const auto written = ::_fwrite_nolock(data, 1, size, file_);
#elif defined(__GLIBC__) && defined(__USE_MISC)
        const auto written = ::fwrite_unlocked(data, 1, size, file_);
#else
        const auto written = std::fwrite(data, 1, size, file_);
#endif
        if (written != size) fail();
    }
    void drain() {
        // A failed partial write must never be replayed by close/destruction.
        const auto size = std::exchange(used_, 0);
        if (size) write_direct(buffer_.get(), size);
    }
    void write_tail(const char* data, std::size_t size) {
        // Sparse files keep the original 4 KiB allocation. A busy stream grows
        // once to its configured limit instead of draining every small block.
        if (buffer_ && buffer_size_ < buffer_capacity_ && size <= buffer_capacity_ - used_) {
            auto larger = std::unique_ptr<char[]>(new char[buffer_capacity_]);
            if (used_) std::memcpy(larger.get(), buffer_.get(), used_);
            if (size) std::memcpy(larger.get() + used_, data, size);
            buffer_ = std::move(larger);
            buffer_size_ = buffer_capacity_;
            used_ += size;
            return;
        }
        if (used_) {
            const auto count = (std::min)(size, buffer_size_ - used_);
            std::memcpy(buffer_.get() + used_, data, count);
            used_ += count;
            data += count;
            size -= count;
            drain();
        }
        if (size >= buffer_capacity_) { write_direct(data, size); return; }
        if (!size) return;
        if (!buffer_ || size > buffer_size_) {
            const auto initial = size >= 4096 ? buffer_capacity_ : (std::min)(buffer_capacity_, std::size_t{4096});
            buffer_.reset(new char[initial]);
            buffer_size_ = initial;
        }
        std::memcpy(buffer_.get(), data, size);
        used_ = size;
    }
    void check() const {
        if (error_ || !file_)
            throw std::ios_base::failure("chlog: log file unavailable",
                std::error_code(error_ ? error_ : EBADF, std::generic_category()));
    }
    [[noreturn]] void fail() {
        error_ = errno ? errno : EIO;
        throw std::ios_base::failure("chlog: log file I/O", std::error_code(error_, std::generic_category()));
    }
    std::FILE* file_ = nullptr;
    const std::size_t buffer_capacity_;
    std::unique_ptr<char[]> buffer_;
    std::size_t buffer_size_ = 0;
    std::size_t used_ = 0;
    int error_ = 0;
};

struct time_parts {
    std::chrono::sys_seconds second{};
    bool valid = false;
    int fraction = -1;
    std::array<char, 24> timestamp{};
};

// Wall-clock sample used for record timestamps.
//
// std::chrono::system_clock is specified to read CLOCK_REALTIME and, on this
// platform, has a 1/1_000_000 s period backed by gettimeofday(). Calling
// gettimeofday() directly therefore yields the exact same time_point value
// while skipping the extra libc chrono/clock_gettime wrapper hop, which showed
// up as ~75% of the compiled-pattern hot path. Everywhere else we keep using
// system_clock::now() so the observable timestamp source never changes.
inline std::chrono::system_clock::time_point wall_now() noexcept {
#if defined(__APPLE__)
    ::timeval tv{};
    ::gettimeofday(&tv, nullptr);
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{tv.tv_sec} + std::chrono::microseconds{tv.tv_usec}));
#else
    return std::chrono::system_clock::now();
#endif
}

inline time_parts& cached_time(std::chrono::system_clock::time_point tp) {
    thread_local time_parts cache;
    const auto second = std::chrono::floor<std::chrono::seconds>(tp);
    if (!cache.valid || cache.second != second) {
        const auto tm = localtime_safe(static_cast<std::time_t>(second.time_since_epoch().count()));
        if (tm.tm_year < -1900 || tm.tm_year > 8099 ||
            std::strftime(cache.timestamp.data(), 20, "%Y-%m-%d %H:%M:%S", &tm) == 0) {
            constexpr char unavailable[] = "0000-00-00 00:00:00";
            std::copy(std::begin(unavailable), std::end(unavailable), cache.timestamp.begin());
        }
        cache.fraction = -1; // strftime replaced the decimal point with NUL.
        cache.second = second;
        cache.valid = true;
    }
    return cache;
}

inline int millisecond_part(std::chrono::system_clock::time_point tp) noexcept {
    const auto ms = std::chrono::floor<std::chrono::milliseconds>(tp.time_since_epoch()).count() % 1000;
    return static_cast<int>(ms < 0 ? ms + 1000 : ms);
}

inline void write_milliseconds(char* digits, int ms) noexcept {
    digits[0] = static_cast<char>('0' + ms / 100);
    digits[1] = static_cast<char>('0' + ms / 10 % 10);
    digits[2] = static_cast<char>('0' + ms % 10);
}

template <class Output>
inline void append_milliseconds(Output& out, std::chrono::system_clock::time_point tp) {
    char digits[3];
    write_milliseconds(digits, millisecond_part(tp));
    out.append(digits, sizeof(digits));
}

// A full timestamp can be appended in one span. The calendar and fraction
// belong to the same thread-local entry, including across out-of-order events.
inline const char* cached_timestamp(std::chrono::system_clock::time_point tp) {
    auto& cache = cached_time(tp);
    const auto ms = millisecond_part(tp);
    if (cache.fraction != ms) {
        cache.timestamp[19] = '.';
        write_milliseconds(cache.timestamp.data() + 20, ms);
        cache.fraction = ms;
    }
    return cache.timestamp.data();
}

template <class Output, class T>
inline void append_number(Output& out, T value) {
    char buf[32];
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, static_cast<std::size_t>(result.ptr - buf));
}

template <class Word>
inline bool has_zero_byte(Word word) noexcept {
    constexpr auto ones = (std::numeric_limits<Word>::max)() / 255;
    return ((word - ones) & ~word & (ones * 128)) != 0;
}

template <class Word>
inline bool json_special_word(Word word) noexcept {
    // Evaluate all classifications together; logical short-circuit branches
    // cost more on the common all-plain path.
    constexpr auto ones = (std::numeric_limits<Word>::max)() / 255;
    return static_cast<unsigned>(has_zero_byte(word & (ones * 0xe0))) |
           static_cast<unsigned>(has_zero_byte(word ^ (ones * 0x22))) |
           static_cast<unsigned>(has_zero_byte(word ^ (ones * 0x5c)));
}
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)
inline uint8x16_t json_escape_flags(const char* ptr) noexcept {
    const auto bytes = vld1q_u8(reinterpret_cast<const unsigned char*>(ptr));
    return vorrq_u8(vcltq_u8(bytes, vdupq_n_u8(32)),
        vorrq_u8(vceqq_u8(bytes, vdupq_n_u8('"')), vceqq_u8(bytes, vdupq_n_u8('\\'))));
}
#elif defined(CHLOG_DETAIL_JSON_SSE2)
inline __m128i json_escape_flags(const char* ptr) noexcept {
    // Saturating subtraction detects controls without treating UTF-8 as signed.
    const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
    const auto controls = _mm_cmpeq_epi8(_mm_subs_epu8(bytes, _mm_set1_epi8(31)), _mm_setzero_si128());
    return _mm_or_si128(controls, _mm_or_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8('"')),
                                              _mm_cmpeq_epi8(bytes, _mm_set1_epi8('\\'))));
}
#endif
inline std::size_t scan_json_plain(std::string_view s, std::size_t pos) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)
    // Narrow the 16 byte flags to one nibble per byte. On little-endian
    // targets the first set bit then locates the exact escape.
    const auto first_escape = [](const char* ptr) {
        const auto flags = json_escape_flags(ptr);
        if constexpr (std::endian::native == std::endian::little) {
            const auto mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(flags), 4)), 0);
            return static_cast<unsigned>(std::countr_zero(mask)) / 4;
        } else {
            const auto halves = vreinterpretq_u64_u8(flags);
            return vgetq_lane_u64(halves, 0) ? 0u : vgetq_lane_u64(halves, 1) ? 8u : 16u;
        }
    };
    while (s.size() - pos >= 64) {
        for (unsigned i = 0; i < 64; i += 16) {
            const auto index = first_escape(s.data() + pos + i);
            if (index != 16) return pos + i + index;
        }
        pos += 64;
    }
    while (s.size() - pos >= 16) {
        const auto index = first_escape(s.data() + pos);
        if (index != 16) return pos + index;
        pos += 16;
    }
#else
    while (s.size() - pos >= 16) {
        std::uint64_t first, second;
        std::memcpy(&first, s.data() + pos, 8);
        if (json_special_word(first)) return pos;
        std::memcpy(&second, s.data() + pos + 8, 8);
        if (json_special_word(second)) return pos + 8;
        pos += 16;
    }
#endif
    if (s.size() - pos >= 8) {
        std::uint64_t word;
        std::memcpy(&word, s.data() + pos, 8);
        if (!json_special_word(word)) pos += 8;
    }
    return pos;
}

template <class Word>
inline bool json_plain_ends(std::string_view text) noexcept {
    constexpr auto width = sizeof(Word);
    Word first, last;
    std::memcpy(&first, text.data(), width);
    std::memcpy(&last, text.data() + (text.size() - width), width);
    return !(static_cast<unsigned>(json_special_word(first)) |
             static_cast<unsigned>(json_special_word(last)));
}

inline constexpr std::size_t short_json_field_size = 32;

inline bool json_plain_short(std::string_view text) noexcept {
    if (text.size() > short_json_field_size) return false;
    // At most two overlapping blocks cover the complete field.
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)
    if (text.size() >= 16) {
        const auto first = json_escape_flags(text.data());
        const auto last = json_escape_flags(text.data() + (text.size() - 16));
        return vmaxvq_u8(vorrq_u8(first, last)) == 0;
    }
#elif defined(CHLOG_DETAIL_JSON_SSE2)
    if (text.size() >= 16) {
        const auto first = json_escape_flags(text.data());
        const auto last = json_escape_flags(text.data() + (text.size() - 16));
        return _mm_movemask_epi8(_mm_or_si128(first, last)) == 0;
    }
#else
    if (text.size() >= 16) {
        const auto first = json_plain_ends<std::uint64_t>(text.substr(0, 16));
        const auto last = json_plain_ends<std::uint64_t>(text.substr(text.size() - 16));
        return (static_cast<unsigned>(first) & static_cast<unsigned>(last)) != 0;
    }
#endif
    if (text.size() >= 8) return json_plain_ends<std::uint64_t>(text);
    if (text.size() >= 4) return json_plain_ends<std::uint32_t>(text);
    for (unsigned char c : text)
        if (c < 0x20 || c == '"' || c == '\\') return false;
    return true;
}

template <class Output>
constexpr void append_json_escape(Output& out, unsigned char c) {
    constexpr char hex[] = "0123456789ABCDEF";
    char escaped = 0;
    switch (c) {
        case '"': escaped = '"'; break;
        case '\\': escaped = '\\'; break;
        case '\b': escaped = 'b'; break;
        case '\f': escaped = 'f'; break;
        case '\n': escaped = 'n'; break;
        case '\r': escaped = 'r'; break;
        case '\t': escaped = 't'; break;
        default:
            const char bytes[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            out.append(bytes, sizeof(bytes));
    }
    if (escaped) {
        const char bytes[] = {'\\', escaped};
        out.append(bytes, sizeof(bytes));
    }
}

#if (defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)) || defined(CHLOG_DETAIL_JSON_SSE2)
struct alignas(8) json_byte_encoding {
    char bytes[7]{};
    unsigned char length = 0;

    constexpr void append(const char* text, std::size_t size) {
        std::copy_n(text, size, bytes);
        length = static_cast<unsigned char>(size);
    }
};

static_assert(sizeof(json_byte_encoding) == 8);

inline constexpr auto json_byte_encodings = [] {
    std::array<json_byte_encoding, 256> table{};
    for (std::size_t i = 0; i < table.size(); ++i) {
        const char c = static_cast<char>(i);
        if (i < 32 || c == '"' || c == '\\') append_json_escape(table[i], static_cast<unsigned char>(i));
        else table[i].append(&c, 1);
    }
    return table;
}();

template <class Output>
inline void append_sparse_json_escape(Output& out, std::string_view plain, unsigned char c) {
    if constexpr (has_reserve_tail<Output>) {
        const auto& encoding = json_byte_encodings[c];
        const auto count = plain.size();
        auto* dest = out.reserve_tail(count + encoding.length);
        if (count >= 32 && count <= 64) copy_ends<32>(dest, plain.data(), count);
        else copy_bytes(dest, plain.data(), count);
        if (encoding.length == 2) std::memcpy(dest + count, encoding.bytes, 2);
        else std::memcpy(dest + count, encoding.bytes, 6);
        out.commit_tail(count + encoding.length);
    } else {
        if (!plain.empty()) out.append(plain.data(), plain.size());
        append_json_escape(out, c);
    }
}

inline std::size_t json_escaped_size(std::string_view s) {
    constexpr auto limit = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
    if (s.size() > limit / 6) return s.size(); // Fall back to normal growth for extreme inputs.
    std::size_t size = s.size();
    std::size_t i = 0;
#if defined(CHLOG_DETAIL_JSON_SSE2)
    // Bytes 8 through 13 except vertical tab have short escapes.
    const auto zero = _mm_setzero_si128();
    for (; s.size() - i >= 16; i += 16) {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.data() + i));
        const auto controls = _mm_cmpeq_epi8(_mm_subs_epu8(bytes, _mm_set1_epi8(31)), zero);
        const auto offset = _mm_sub_epi8(bytes, _mm_set1_epi8(8));
        const auto letters = _mm_cmpeq_epi8(_mm_subs_epu8(offset, _mm_set1_epi8(5)), zero);
        const auto simple = _mm_andnot_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(11)), letters);
        const auto flags = json_escape_flags(s.data() + i);
        size += std::popcount(static_cast<unsigned>(_mm_movemask_epi8(flags)));
        size += 4 * std::popcount(static_cast<unsigned>(_mm_movemask_epi8(_mm_andnot_si128(simple, controls))));
    }
#else
    // Controls add five bytes except for the five short escapes.
    // Table indices >= 32 produce zero. Subtracting a quote or backslash
    // mask (0xff) adds one in that lane.
    const uint8x16x2_t extra = {{
        {5, 5, 5, 5, 5, 5, 5, 5, 1, 1, 1, 5, 1, 1, 5, 5},
        vdupq_n_u8(5)
    }};
    for (; s.size() - i >= 16; i += 16) {
        const auto bytes = vld1q_u8(reinterpret_cast<const unsigned char*>(s.data() + i));
        const auto special = vorrq_u8(vceqq_u8(bytes, vdupq_n_u8(34)), vceqq_u8(bytes, vdupq_n_u8(92)));
        size += vaddlvq_u8(vsubq_u8(vqtbl2q_u8(extra, bytes), special));
    }
#endif
    for (; i < s.size(); ++i) size += json_byte_encodings[static_cast<unsigned char>(s[i])].length - 1;
    return size;
}

// Sample one vector before scanning a dense string twice. When rendering a
// full event, small expansions can fit in the existing metadata allowance.
inline bool json_dense_prefix(std::string_view s) noexcept {
    const auto flags = json_escape_flags(s.data());
#if defined(CHLOG_DETAIL_JSON_SSE2)
    return std::popcount(static_cast<unsigned>(_mm_movemask_epi8(flags))) >= 3;
#else
    return vaddvq_u8(vshrq_n_u8(flags, 7)) >= 3;
#endif
}

template <class Output>
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
inline void append_dense_json_block(Output& out, std::string_view s, std::size_t begin, std::size_t pos) {
    if (pos != begin) out.append(s.data() + begin, pos - begin);
    const char* input = s.data() + pos;
    // Overlapping eight-byte stores write up to two bytes past the
    // longest encoding. Use the destination only with room for all stores.
    char block[64 * 6 + 2];
    char* base = block;
    if constexpr (std::is_base_of_v<text_buffer, Output>) {
        if (auto* tail = out.available_tail(sizeof(block))) base = tail;
        else if (s.size() - pos >= sizeof(block) && out.size() <= text_buffer::inline_capacity) {
            // On the first spill each remaining input byte guarantees at
            // least one output byte. Keep normal growth near the cache
            // limit so headroom cannot push a reusable block over it.
            const auto remaining = json_escaped_size(s.substr(pos));
            const auto reusable = block_retain_limit - out.size();
            if (remaining > reusable || remaining <= reusable - text_buffer::growth_headroom)
                base = out.reserve_tail(remaining);
        }
    }
    char* dest = base;
    for (std::size_t i = 0; i < 64; i += 4) {
        const auto& e0 = json_byte_encodings[static_cast<unsigned char>(input[i + 0])];
        const auto& e1 = json_byte_encodings[static_cast<unsigned char>(input[i + 1])];
        const auto& e2 = json_byte_encodings[static_cast<unsigned char>(input[i + 2])];
        const auto& e3 = json_byte_encodings[static_cast<unsigned char>(input[i + 3])];
        // Sum lengths in pairs to shorten the dependency between stores.
        auto* second = dest + (e0.length + e1.length);
        std::memcpy(dest, &e0, sizeof(e0));
        std::memcpy(dest + e0.length, &e1, sizeof(e1));
        std::memcpy(second, &e2, sizeof(e2));
        std::memcpy(second + e2.length, &e3, sizeof(e3));
        dest = second + (e2.length + e3.length);
    }
    const auto size = static_cast<std::size_t>(dest - base);
    if constexpr (std::is_base_of_v<text_buffer, Output>) {
        if (base != block) {
            out.commit_tail(size);
            return;
        }
    }
    out.append(block, size);
}

#endif

template <class Output>
inline void append_json_escaped(Output& out, std::string_view s) {
    std::size_t begin = 0, pos = 0;
#if (defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)) || defined(CHLOG_DETAIL_JSON_SSE2)
    if constexpr (std::endian::native == std::endian::little) {
#if !defined(CHLOG_DETAIL_JSON_SSE2)
        // Pairwise sums pack four sets of sixteen byte flags into one bit per
        // input byte. Emit sparse escapes in order and encode dense blocks in bulk.
        constexpr uint8x16_t bits = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
#endif
        while (s.size() - pos >= 64) {
            const auto* data = s.data() + pos;
#if defined(CHLOG_DETAIL_JSON_SSE2)
            const auto a = json_escape_flags(data), b = json_escape_flags(data + 16);
            const auto c = json_escape_flags(data + 32), d = json_escape_flags(data + 48);
            if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(a, b), _mm_or_si128(c, d)))) {
                auto mask = static_cast<std::uint64_t>(_mm_movemask_epi8(a)) |
                           (static_cast<std::uint64_t>(_mm_movemask_epi8(b)) << 16) |
                           (static_cast<std::uint64_t>(_mm_movemask_epi8(c)) << 32) |
                           (static_cast<std::uint64_t>(_mm_movemask_epi8(d)) << 48);
#else
            const auto a = json_escape_flags(data), b = json_escape_flags(data + 16);
            const auto c = json_escape_flags(data + 32), d = json_escape_flags(data + 48);
            if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d)))) {
                const auto ab = vpaddq_u8(vandq_u8(a, bits), vandq_u8(b, bits));
                const auto cd = vpaddq_u8(vandq_u8(c, bits), vandq_u8(d, bits));
                const auto pairs = vpaddq_u8(ab, cd);
                auto mask = vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(pairs, pairs)), 0);
#endif
#if defined(CHLOG_DETAIL_JSON_SSE2)
                // Owned strings benefit earlier from one append for the block.
                constexpr int dense_threshold = has_reserve_tail<Output> ? 8 : 4;
#else
                constexpr int dense_threshold = 8;
#endif
                if (std::popcount(mask) > dense_threshold) [[unlikely]] {
                    append_dense_json_block(out, s, begin, pos);
                    pos += 64;
                    begin = pos;
                    continue;
                }
                do {
                    const auto index = pos + static_cast<unsigned>(std::countr_zero(mask));
                    append_sparse_json_escape(out, s.substr(begin, index - begin),
                                              static_cast<unsigned char>(s[index]));
                    begin = index + 1;
                    mask &= mask - 1;
                } while (mask);
            }
            pos += 64;
        }
    }

#endif
    while (pos < s.size()) {
        // Advance over plain words, then locate the exact escaped byte below.
        pos = scan_json_plain(s, pos);
        while (pos < s.size()) {
            const auto c = static_cast<unsigned char>(s[pos]);
            if (c < 0x20 || c == '"' || c == '\\') break;
            ++pos;
        }
        if (pos == s.size()) break;
        if (pos != begin) out.append(s.data() + begin, pos - begin);
        // Consecutive escapes need no ordinary-text scan between bytes.
        do {
            const auto c = static_cast<unsigned char>(s[pos++]);
            append_json_escape(out, c);
        } while (pos < s.size() && (static_cast<unsigned char>(s[pos]) < 0x20 ||
                                   s[pos] == '"' || s[pos] == '\\'));
        begin = pos;
    }
    if (pos != begin) out.append(s.data() + begin, pos - begin);
}

inline std::size_t json_reserve_hint(std::string_view s, [[maybe_unused]] std::size_t slack = 0) {
#if (defined(__aarch64__) && defined(__ARM_NEON) && !defined(CHLOG_DISABLE_SIMD)) || defined(CHLOG_DETAIL_JSON_SSE2)
    if (s.size() >= 64 + slack && json_dense_prefix(s)) [[unlikely]] {
        const auto size = json_escaped_size(s);
        if (size - s.size() > slack) return size;
    }
#endif
    return s.size();
}
} // namespace detail

#ifdef CHLOG_DETAIL_JSON_SSE2
#undef CHLOG_DETAIL_JSON_SSE2
#endif

inline std::string make_timestamp(std::chrono::system_clock::time_point tp) {
    return {detail::cached_timestamp(tp), 23};
}

inline std::string date_string(std::chrono::system_clock::time_point tp) {
    return {detail::cached_time(tp).timestamp.data(), 10};
}

inline std::string time_string(std::chrono::system_clock::time_point tp) {
    return {detail::cached_time(tp).timestamp.data() + 11, 8};
}

inline std::string thread_id_string(std::thread::id tid) {
    std::ostringstream oss;
    oss << tid;
    return oss.str();
}

namespace detail {
struct thread_id_cache {
    static constexpr std::size_t capacity = 64;
    struct entry {
        std::thread::id id{};
        std::string text;
    };
    std::array<entry, capacity> slots{};
    // Indices plus one, with zero ending the chain. Every occupied
    // slot belongs to exactly one bucket, even after replacement.
    // Byte-sized links leave room for more buckets than slots without
    // increasing the per-thread footprint.
    static constexpr std::size_t buckets = 112;
    std::array<unsigned char, buckets> heads{};
    std::array<unsigned char, capacity> next{};
    unsigned char used = 0, victim = 0, tick = 0;
    static constexpr unsigned window = 8;
    static_assert(std::has_single_bit(capacity) && capacity <= UINT8_MAX && window <= capacity);

    static std::size_t bucket(std::thread::id tid) noexcept {
        const auto hash = static_cast<std::uint64_t>(std::hash<std::thread::id>{}(tid));
        const auto mixed = (hash * 0x9e3779b97f4a7c15ULL) >> 32;
        return static_cast<std::size_t>((mixed * buckets) >> 32);
    }

    entry& insert(std::thread::id tid, std::size_t home) {
        auto text = thread_id_string(tid);
        std::size_t i = used;
        if (used < capacity) ++used;
        else {
            // Recycle a small rotating window. A scan longer than the
            // cache does not displace every entry on every pass, while
            // a change of active IDs eventually reaches all slots.
            i = victim;
            victim = (victim + 1) & (capacity - 1);
            if (++tick == window) {
                tick = 0;
                victim = (victim + capacity - (window - 1)) & (capacity - 1);
            }
            auto* link = &heads[bucket(slots[i].id)];
            while (*link != i + 1) link = &next[*link - 1];
            *link = next[i];
        }
        auto& slot = slots[i];
        slot.text = std::move(text);
        slot.id = tid;
        next[i] = heads[home];
        heads[home] = static_cast<unsigned char>(i + 1);
        return slot;
    }
};
} // namespace detail

inline const std::string& cached_thread_id(std::thread::id tid) {
    // A repeated ID needs neither hashing nor the TLS initialization guard.
    struct local_cache {
        detail::thread_id_cache::entry* recent = nullptr;
        detail::thread_id_cache* cache = nullptr;
    };
    thread_local local_cache local;
    if (local.recent) [[likely]] {
        if (local.recent->id == tid) [[likely]] return local.recent->text;
    } else {
        thread_local detail::thread_id_cache owned;
        local.cache = &owned;
    }
    auto& cache = *local.cache;
    const auto home = cache.bucket(tid);
    for (auto link = cache.heads[home]; link; link = cache.next[link - 1]) {
        auto& slot = cache.slots[link - 1];
        if (slot.id == tid) {
            local.recent = &slot;
            return slot.text;
        }
    }
    local.recent = &cache.insert(tid, home);
    return local.recent->text;
}

inline std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(detail::json_reserve_hint(s));
    detail::append_json_escaped(out, s);
    return out;
}

namespace detail {
template <class Output, std::size_t N>
inline void append_json_field(Output& out, std::string_view text, const char (&suffix)[N]) {
    if constexpr (has_reserve_tail<Output> || std::is_same_v<Output, std::string>) {
        // The short unescaped fields can share their reservation with the
        // next key. The general encoder handles all lengths and escapes.
        if (json_plain_short(text)) {
            const auto size = text.size() + N - 1;
            const auto copy_field = [&](char* dest) {
                copy_bytes(dest, text.data(), text.size());
                std::memcpy(dest + text.size(), suffix, N - 1);
            };
            if constexpr (has_reserve_tail<Output>) {
                copy_field(out.reserve_tail(size));
                out.commit_tail(size);
            } else {
                char field[short_json_field_size + N - 1];
                copy_field(field);
                out.append(field, size);
            }
            return;
        }
    }
    append_json_escaped(out, text);
    out.append(suffix, N - 1);
}

template <class Event, class Output>
inline void render_json_to(const Event& e, Output& out) {
    if constexpr (std::is_same_v<Output, std::string>) {
        constexpr std::size_t metadata = 160;
        const auto base = out.size() + metadata + e.name.size() +
                          std::char_traits<char>::length(e.loc.file_name()) +
                          std::char_traits<char>::length(e.loc.function_name());
        if (base + e.payload.size() > out.capacity())
            out.reserve(base + json_reserve_hint(e.payload, metadata));
    }
    out += "{\"ts\":\"";
    out.append(cached_timestamp(e.ts), 23);
    out += "\",\"lvl\":\"";
    out += level_name(e.lvl);
    out += "\",\"tid\":\"";
    append_json_field(out, cached_thread_id(e.tid), "\",\"name\":\"");
    append_json_field(out, e.name, "\",\"seq\":");
    append_number(out, e.seq);
    out += ",\"file\":\"";
    append_json_field(out, e.loc.file_name(), "\",\"line\":");
    append_number(out, e.loc.line());
    out += ",\"func\":\"";
    append_json_field(out, e.loc.function_name(), "\",\"msg\":\"");
    append_json_field(out, e.payload, "\"}");
}
template <class Event>
inline std::string render_json(const Event& e) {
    std::string out;
    render_json_to(e, out);
    return out;
}

// The two built-in defaults have fixed structure. Rendering them directly
// needs neither a per-sink compiled allocation nor shared snapshot ownership.
// Precompute the level and its delimiters once for each built-in layout.
// Include a final entry for unrecognized level values.
template <bool ThreadId>
inline std::string_view default_level_field(level lv) noexcept {
    static constexpr auto fields = [] {
        struct field { char text[16]{}; unsigned char size = 0; };
        std::array<field, static_cast<unsigned>(level::off) + 2> result{};
        for (unsigned i = 0; i < result.size(); ++i) {
            auto& part = result[i];
            const auto append = [&](std::string_view s) {
                for (char c : s) part.text[part.size++] = c;
            };
            append("][");
            append(level_name(static_cast<level>(i)));
            append("][");
            if constexpr (ThreadId) append("tid=");
        }
        return result;
    }();
    const auto& item = fields[(std::min)(static_cast<std::size_t>(lv), fields.size() - 1)];
    return {item.text, item.size};
}

template <bool ThreadId, class Event>
inline void write_default_prefix(char* dest, const Event& e, std::string_view field, std::string_view tid) {
    dest[0] = '[';
    std::memcpy(dest + 1, cached_timestamp(e.ts), 23);
    // Only "][OFF][" without a thread ID is shorter than eight bytes.
    if (ThreadId || field.size() >= 8) copy_ends<8>(dest + 24, field.data(), field.size());
    else copy_ends<4>(dest + 24, field.data(), field.size());
    dest += 24 + field.size();
    if constexpr (ThreadId) {
        copy_bytes(dest, tid.data(), tid.size());
        dest += tid.size();
        std::memcpy(dest, "][", 2);
        dest += 2;
    }
    copy_bytes(dest, e.name.data(), e.name.size());
    std::memcpy(dest + e.name.size(), "] ", 2);
}

template <bool ThreadId, class Event, class Output>
inline void render_default_to(const Event& e, Output& out) {
    if constexpr (std::is_same_v<Output, text_buffer> || std::is_same_v<Output, file_line> ||
                  std::is_same_v<Output, std::string>) {
        const auto field = default_level_field<ThreadId>(e.lvl);
        std::string_view tid;
        if constexpr (ThreadId) tid = cached_thread_id(e.tid);
        // The first 24 bytes precede the level field. The name ends with "] ".
        const auto fixed = 26 + (ThreadId ? 2 : 0) + field.size() + tid.size();
        const auto name_size = e.name.size();
        constexpr auto limit = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
        if (name_size > limit - fixed) throw std::length_error("chlog: rendered record too large");
        const auto prefix = fixed + name_size;
        if constexpr (std::is_same_v<Output, file_line>) {
            write_default_prefix<ThreadId>(out.reserve_tail(prefix), e, field, tid);
            out.commit_tail(prefix);
            append_final_payload(out, e.payload);
            return;
        } else if constexpr (std::is_same_v<Output, text_buffer>) {
            if (e.payload.size() > limit - prefix) throw std::length_error("chlog: rendered record too large");
            const auto size = prefix + e.payload.size();
            auto* dest = out.reserve_tail(size);
            write_default_prefix<ThreadId>(dest, e, field, tid);
            copy_bytes(dest + prefix, e.payload.data(), e.payload.size());
            out.commit_tail(size);
            return;
        } else {
            char storage[128];
            if (prefix <= sizeof(storage)) {
                write_default_prefix<ThreadId>(storage, e, field, tid);
                if (e.payload.size() > out.max_size() - prefix ||
                    out.size() > out.max_size() - prefix - e.payload.size())
                    throw std::length_error("chlog: rendered record too large");
                out.reserve(out.size() + prefix + e.payload.size());
                out.append(storage, prefix);
                out += e.payload;
                return;
            }
        }
    }
    if constexpr (std::is_same_v<Output, std::string>)
        out.reserve(out.size() + e.payload.size() + e.name.size() + 80);
    out.push_back('[');
    out.append(cached_timestamp(e.ts), 23);
    out += "][";
    out += level_name(e.lvl);
    if constexpr (ThreadId) {
        out += "][tid=";
        out += cached_thread_id(e.tid);
    }
    out += "][";
    out += e.name;
    out += "] ";
    append_final_payload(out, e.payload);
}

class compiled_pattern {
    enum class token { literal, ts, date, time, ms, lvl, tid, name, msg, file, line, func };
    struct field { token kind; unsigned char length, hint; };
    // Match through the closing brace. A date/time pair is also a single
    // timestamp, so try the longer spelling first.
    static field match_field(std::string_view tail) noexcept {
        if (tail.empty()) return {};
        field result{};
        const auto match = [&](std::string_view spelling, token kind, unsigned char hint) {
            if (!tail.starts_with(spelling)) return false;
            result = {kind, static_cast<unsigned char>(spelling.size()), hint};
            return true;
        };
        switch (tail.front()) {
            case 'd':
                if (!match("date} {time}.{ms}", token::ts, 23)) match("date}", token::date, 10);
                break;
            case 'f':
                if (!match("file}", token::file, 32)) match("func}", token::func, 32);
                break;
            case 'l':
                if (!match("lvl}", token::lvl, 8)) match("line}", token::line, 10);
                break;
            case 'm':
                if (!match("msg}", token::msg, 0)) match("ms}", token::ms, 3);
                break;
            case 'n': match("name}", token::name, 0); break;
            case 't':
                if (!match("ts}", token::ts, 23) && !match("tid}", token::tid, 32)) match("time}", token::time, 8);
                break;
        }
        return result;
    }
    struct part { token kind; std::uint32_t size; std::size_t begin; };
    std::string pattern_;
    std::vector<part> parts_;
    // Compile the owning renderer's reservation once. Fields omitted from the
    // pattern can be arbitrarily large without affecting the result.
    std::uint32_t fixed_hint_ = 0;
    std::uint8_t messages_ = 0, names_ = 0;
    // Layouts before fields have no descriptors. For interpolated strings
    // fixed_hint_ stores the offset of the first opening brace.
    enum class layout : unsigned char { literal, message, json, single_message, single_name,
                                        message_pair, name_message, fields, calendar };
    layout layout_ = layout::literal;
    unsigned char timestamp_prefix_parts_ = 0;

public:
    explicit compiled_pattern(std::string pattern) : pattern_(std::move(pattern)) {
        if (pattern_.empty()) return;
        if (pattern_ == "{msg}") { layout_ = layout::message; return; }
        if (pattern_ == "{json}") { layout_ = layout::json; return; }
        const auto first = pattern_.front() == '{' ? 0 : pattern_.find('{');
        if (first != std::string::npos) compile(first);
    }

private:
    // Only the last opening brace before a closing brace can start a
    // recognized field. Skip earlier unknown openings as a single literal.
    std::size_t skip_unknown(std::size_t pos) const noexcept {
        const auto close = pattern_.find('}', pos + 1);
        if (close == std::string::npos) return std::string::npos;
        const auto last = pattern_.rfind('{', close - 1);
        return last == pos ? pattern_.find('{', close + 1) : last;
    }

    // Most separators are a few bytes. Use the library search for longer runs.
    std::size_t next_open(std::size_t from) const noexcept {
        for (unsigned i = 0; i < 4; ++i) {
            if (from == pattern_.size()) return std::string::npos;
            if (pattern_[from] == '{') return from;
            ++from;
        }
        return pattern_.find('{', from);
    }
    // A single field, optionally preceded by a literal or followed by a
    // terminal field, fits directly into one or two final descriptors.
    void compile(std::size_t pos) {
        const std::string_view text = pattern_;
        auto first = match_field(text.substr(pos + 1));
        while (first.kind == token::literal) {
            pos = skip_unknown(pos);
            if (pos == std::string::npos) return;
            first = match_field(text.substr(pos + 1));
        }
        const auto end = pos + 1 + first.length;
        const auto size = pattern_.size();
        const auto next = next_open(end);
        if (size <= UINT32_MAX && next == std::string::npos) {
            // A lone string field needs just its kind and prefix length.
            if (first.kind == token::msg || first.kind == token::name) {
                fixed_hint_ = static_cast<std::uint32_t>(pos);
                layout_ = first.kind == token::msg ? layout::single_message : layout::single_name;
                return;
            }
            const part item{first.kind, static_cast<std::uint32_t>(size - end), end};
            if (pos) parts_ = {{token::literal, static_cast<std::uint32_t>(pos), 0}, item};
            else parts_ = {item};
            set_hints(size - (end - pos) + first.hint, 0, 0);
            layout_ = calendar_field(first.kind) ? layout::calendar : layout::fields;
            return;
        }
        // A terminal message fixes the end of the separator. The
        // first offset is sufficient for both fields, even with a prefix.
        if (size <= UINT32_MAX && size - next == sizeof("{msg}") - 1 &&
            (first.kind == token::name || first.kind == token::msg) && text.substr(next) == "{msg}") {
            fixed_hint_ = static_cast<std::uint32_t>(pos);
            layout_ = first.kind == token::name ? layout::name_message : layout::message_pair;
            return;
        }
        // A terminal token such as {name} fits in six bytes. Longer
        // sequences, including a combined timestamp, use the general parser.
        if (size <= UINT32_MAX && !pos && size - next <= 6) {
            const auto second = match_field(text.substr(next + 1));
            if (second.kind != token::literal && next + 1 + second.length == size) {
                parts_ = {{first.kind, static_cast<std::uint32_t>(next - end), end}, {second.kind, 0, 0}};
                set_hints(next - end + first.hint + second.hint,
                          (first.kind == token::msg) + (second.kind == token::msg),
                          (first.kind == token::name) + (second.kind == token::name));
                layout_ = calendar_field(first.kind) || calendar_field(second.kind) ? layout::calendar : layout::fields;
                return;
            }
        }
        compile_many(pos, first, next);
    }

    static bool calendar_field(token t) noexcept { return t == token::date || t == token::time; }

    void compile_many(std::size_t pos, field matched, std::size_t next) {
        // Stage common patterns on the stack. The final snapshot needs
        // only one exactly sized allocation, even with unknown braces.
        layout_ = layout::fields;
        part local[12];
        std::size_t count = 0;
        part* last = nullptr;
        const auto push = [&](token kind) {
            if (count < std::size(local)) {
                last = &local[count++];
                *last = {kind, 0, 0};
            } else {
                if (parts_.empty()) {
                    // Spill at the same capacities as doubling from two
                    // fields, or three when there is a leading literal.
                    parts_.reserve(local[0].kind == token::literal ? 2 * count : std::bit_ceil(count));
                    parts_.assign(local, local + count);
                }
                last = &parts_.emplace_back(part{kind, 0, 0});
            }
        };
        // A field carries the literal span following it. Only leading
        // literals and spans over UINT32_MAX need a separate descriptor.
        const auto add_literal = [&](std::size_t begin, std::size_t size) {
            if (!last) push(token::literal);
            while (size > UINT32_MAX) {
                last->begin = begin;
                last->size = UINT32_MAX;
                begin += UINT32_MAX;
                size -= UINT32_MAX;
                push(token::literal);
            }
            last->begin = begin;
            last->size = static_cast<std::uint32_t>(size);
        };
        std::size_t fixed = pattern_.size(), messages = 0, names = 0, literal = 0;
        for (;;) {
            const auto after = pos + 1 + matched.length;
            if (pos > literal) add_literal(literal, pos - literal);
            push(matched.kind);
            fixed = fixed - (1 + matched.length) + matched.hint;
            messages += matched.kind == token::msg;
            names += matched.kind == token::name;
            if (calendar_field(matched.kind)) layout_ = layout::calendar;
            literal = after;
            if (next == std::string::npos) break;
            pos = next;
            while (pos != std::string::npos) {
                matched = match_field(std::string_view(pattern_).substr(pos + 1));
                if (matched.kind != token::literal) break;
                pos = skip_unknown(pos);
            }
            if (pos == std::string::npos) break;
            next = next_open(pos + 1 + matched.length);
        }
        if (literal < pattern_.size()) add_literal(literal, pattern_.size() - literal);
        if (parts_.empty()) parts_.assign(local, local + count);
        set_hints(fixed, messages, names);
    }

    void set_hints(std::size_t fixed, std::size_t messages, std::size_t names) noexcept {
        // These are allocation hints only. Saturation for extreme patterns
        // keeps the compiled object compact; normal appends still grow as needed.
        fixed_hint_ = static_cast<std::uint32_t>((std::min<std::size_t>)(fixed, UINT32_MAX));
        messages_ = static_cast<std::uint8_t>((std::min<std::size_t>)(messages, UINT8_MAX));
        names_ = static_cast<std::uint8_t>((std::min<std::size_t>)(names, UINT8_MAX));
        // A leading timestamp and its adjacent literals have a fixed size.
        // The file renderer can produce the whole prefix in one reservation.
        const std::size_t first = parts_[0].kind == token::literal ? 1 : 0;
        if (first < parts_.size() && parts_[first].kind == token::ts)
            timestamp_prefix_parts_ = static_cast<unsigned char>(first + 1);
    }

    template <bool Pair, class Event, class Output>
    void render_strings(const Event& e, Output& out) const {
        const bool message = layout_ == (Pair ? layout::message_pair : layout::single_message);
        const auto prefix = static_cast<std::size_t>(fixed_hint_);
        const auto width = message ? sizeof("{msg}") - 1 : sizeof("{name}") - 1;
        constexpr auto tail = Pair ? sizeof("{msg}") - 1 : 0;
        // A moved-from pattern can have empty storage and stale hints.
        if (prefix > pattern_.size() || width + tail > pattern_.size() - prefix) return;
        const auto suffix = prefix + width;
        const auto size = pattern_.size() - suffix - tail;
        // An owning field may itself be the destination. Refer to the string
        // object across reserve and prefix appends because its data can move.
        const auto& value = message ? e.payload : e.name;
        if constexpr (std::is_same_v<Output, std::string>)
            out.reserve(out.size() + prefix + value.size() + size + (Pair ? e.payload.size() : 0));
        if (prefix) out.append(pattern_.data(), prefix);
        if (!Pair && message && !size) {
            append_final_payload(out, value);
            return;
        }
        out += value;
        if (size) out.append(pattern_.data() + suffix, size);
        if constexpr (Pair) append_final_payload(out, e.payload);
    }

public:
    template <class Event, class Output>
    void render_to(const Event& e, Output& out) const {
        if (layout_ < layout::message_pair) {
            if (layout_ == layout::literal) out += pattern_;
            else if (layout_ == layout::message) append_final_payload(out, e.payload);
            else if (layout_ == layout::json) render_json_to(e, out);
            else render_strings<false>(e, out);
            return;
        }
        if (layout_ < layout::fields) return render_strings<true>(e, out);
        if constexpr (std::is_same_v<Output, std::string>)
            out.reserve(out.size() + fixed_hint_ + messages_ * e.payload.size() + names_ * e.name.size());
        const auto* calendar = layout_ == layout::calendar ? cached_time(e.ts).timestamp.data() : nullptr;
        auto first = parts_.begin();
        if constexpr (std::is_same_v<Output, file_line>) {
            if (timestamp_prefix_parts_ && !parts_.empty()) {
                const auto& ts = parts_[timestamp_prefix_parts_ - 1];
                const auto leading = timestamp_prefix_parts_ == 2 ? parts_[0].size : 0;
                const auto size = std::size_t{23} + leading + ts.size;
                const auto* stamp = cached_timestamp(e.ts);
                auto* dest = out.reserve_tail(size);
                copy_bytes(dest, pattern_.data(), leading);
                std::memcpy(dest + leading, stamp, 23);
                copy_bytes(dest + leading + 23, pattern_.data() + ts.begin, ts.size);
                out.commit_tail(size);
                first += timestamp_prefix_parts_;
            }
        }
        for (; first != parts_.end(); ++first) {
            const auto& p = *first;
            switch (p.kind) {
                case token::literal: break;
                case token::ts: out.append(cached_timestamp(e.ts), 23); break;
                case token::date: out.append(calendar, 10); break;
                case token::time: out.append(calendar + 11, 8); break;
                case token::ms: append_milliseconds(out, e.ts); break;
                case token::lvl: out += level_name(e.lvl); break;
                case token::tid: out += cached_thread_id(e.tid); break;
                case token::name: out += e.name; break;
                case token::msg:
                    if constexpr (std::is_same_v<Output, file_line>) {
                        if (!p.size && &p == &parts_.back()) {
                            out.payload_tail = e.payload;
                            return;
                        }
                    }
                    out += e.payload;
                    break;
                case token::file: out += e.loc.file_name(); break;
                case token::line: append_number(out, e.loc.line()); break;
                case token::func: out += e.loc.function_name(); break;
            }
            if (p.size) out.append(pattern_.data() + p.begin, p.size);
        }
    }
    template <class Event>
    std::string render(const Event& e) const {
        std::string out;
        render_to(e, out);
        return out;
    }
};
} // namespace detail

// =========================== Sink Interface ===========================

class sink {
    enum class pattern_kind : unsigned char { default_pattern, logger_pattern, message, json, compiled };
public:
    enum metadata : unsigned { timestamp = 1, thread_id = 2, logger_name = 4, source_location = 8, all_metadata = 15 };
    sink() = default;
    explicit sink(std::string pattern) : pattern_() { set_pattern(std::move(pattern)); }
    virtual ~sink() = default;
    virtual void set_pattern(std::string pat) {
        std::lock_guard<detail::compact_mutex> lock(pattern_mutex_);
        const auto kind = pat == "{msg}" ? pattern_kind::message
                        : pat == "{json}" ? pattern_kind::json
                        : pat == detail::sink_pattern ? pattern_kind::default_pattern
                        : pat == detail::logger_pattern ? pattern_kind::logger_pattern
                        : pattern_kind::compiled;
        auto compiled = kind == pattern_kind::compiled
            ? std::make_shared<const detail::compiled_pattern>(pat) : nullptr;
        // pattern_ remains available to derived sinks. Custom sinks reading it directly
        // must synchronize those reads with set_pattern themselves.
        pattern_.swap(pat); // Release the previous string's unused capacity.
        compiled_ = std::move(compiled);
        pattern_kind_.store(kind, std::memory_order_release);
    }
    virtual void set_level(level lv) { level_.store(lv, std::memory_order_relaxed); }
    // Configure before publishing the sink to logging threads.
    virtual void set_thread_safe(bool enabled) noexcept { thread_safe_ = enabled; }
    virtual level level_threshold() const { return level_.load(std::memory_order_relaxed); }
    // Override when a sink needs metadata even with a message-only pattern.
    virtual unsigned required_metadata() const noexcept { return 0; }
    virtual void log(const log_event& e) = 0;
    // Existing sinks retain their owning-event callback without modification.
    virtual void log_view(const log_event_view& e) { log(e.own()); }
    virtual bool uses_views() const noexcept { return false; }
    virtual void flush() {}

protected:
    std::string pattern_ = detail::sink_pattern;
    std::atomic<level> level_{level::trace};
    bool thread_safe_ = true;

    bool message_pattern() const noexcept {
        return pattern_kind_.load(std::memory_order_acquire) == pattern_kind::message;
    }

    template <class Event>
    bool accepts(const Event& e) const {
        const auto threshold = level_threshold();
        return e.lvl != level::off && threshold != level::off && e.lvl >= threshold;
    }
    // Appends one record; callers may reuse a string or use a local buffer.
    template <class Event, class Output>
    void render_to(const Event& e, Output& out) const {
        for (;;) {
            switch (pattern_kind_.load(std::memory_order_acquire)) {
                case pattern_kind::message: out += e.payload; return;
                case pattern_kind::json: detail::render_json_to(e, out); return;
                case pattern_kind::default_pattern: detail::render_default_to<false>(e, out); return;
                case pattern_kind::logger_pattern: detail::render_default_to<true>(e, out); return;
                case pattern_kind::compiled: {
                    if (!thread_safe_) { compiled_->render_to(e, out); return; }
                    if constexpr (std::is_same_v<Output, detail::text_buffer> || std::is_same_v<Output, detail::file_line>) {
                        // Local rendering has no user callback or I/O. Keep the
                        // snapshot alive with the lock instead of two refcounts.
                        std::lock_guard<detail::compact_mutex> lock(pattern_mutex_);
                        if (compiled_) { compiled_->render_to(e, out); return; }
                    } else {
                        std::shared_ptr<const detail::compiled_pattern> compiled;
                        {
                            std::lock_guard<detail::compact_mutex> lock(pattern_mutex_);
                            compiled = compiled_;
                        }
                        if (compiled) { compiled->render_to(e, out); return; }
                    }
                    // A simple pattern replaced the snapshot before the lock.
                    break;
                }
            }
        }
    }
    template <class Event>
    std::string render(const Event& e) const {
        for (;;) {
            switch (pattern_kind_.load(std::memory_order_acquire)) {
                case pattern_kind::message: return std::string(e.payload);
                case pattern_kind::json: return detail::render_json(e);
                case pattern_kind::default_pattern: {
                    std::string out; detail::render_default_to<false>(e, out); return out;
                }
                case pattern_kind::logger_pattern: {
                    std::string out; detail::render_default_to<true>(e, out); return out;
                }
                case pattern_kind::compiled: {
                    if (!thread_safe_) return compiled_->render(e);
                    std::shared_ptr<const detail::compiled_pattern> compiled;
                    {
                        std::lock_guard<detail::compact_mutex> lock(pattern_mutex_);
                        compiled = compiled_;
                    }
                    if (compiled) return compiled->render(e);
                    break;
                }
            }
        }
    }
private:
    mutable detail::compact_mutex pattern_mutex_;
    std::atomic<pattern_kind> pattern_kind_{pattern_kind::default_pattern};
    // Only custom patterns need independent compiled snapshots.
    mutable std::shared_ptr<const detail::compiled_pattern> compiled_;
};

// Implement consume() for synchronous inspection without an owning string copy.
// The same callback also works with owned async and parallel events.
class view_sink : public sink {
public:
    view_sink() : sink("{msg}") {}
    bool uses_views() const noexcept override { return true; }
    void log(const log_event& e) override { consume({e.ts, e.lvl, e.tid, e.name, e.payload, e.seq, e.loc}); }
    void log_view(const log_event_view& e) override { consume(e); }
    virtual void consume(const log_event_view& e) = 0;
};

class console_sink : public sink {
public:
    enum class style { plain, color };
    explicit console_sink(style s = style::plain) : style_(s) {}

    bool uses_views() const noexcept override { return detail::exact_sink_type(*this); }
    void log(const log_event& e) override { consume(e); }
    void log_view(const log_event_view& e) override {
        if (detail::exact_sink_type(*this)) consume(e);
        else sink::log_view(e);
    }

private:
    template <class Event>
    void consume(const Event& e) {
        if (!accepts(e)) return;
        detail::text_buffer line;
        if (style_ == style::color) line += color_of(e.lvl);
        render_to(e, line);
        if (style_ == style::color) line += "\x1b[0m";
        line.push_back('\n');
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        std::cout.write(line.data(), static_cast<std::streamsize>(line.size()));
    }

public:
    void flush() override {
        if (thread_safe_) {
            std::lock_guard<std::mutex> lk(m_);
            std::cout << std::flush;
        } else {
            std::cout << std::flush;
        }
    }

private:
    static const char* color_of(level lv) noexcept {
        switch (lv) {
            case level::trace: return "\x1b[37m";
            case level::debug: return "\x1b[36m";
            case level::info: return "\x1b[32m";
            case level::warn: return "\x1b[33m";
            case level::error: return "\x1b[31m";
            case level::critical: return "\x1b[1;31m";
            case level::off: return "\x1b[0m";
        }
        return "\x1b[0m";
    }

    style style_;
    std::mutex m_;
};

class rotating_file_sink : public sink {
public:
    rotating_file_sink(std::filesystem::path path, std::size_t max_bytes, std::size_t max_files,
                       std::size_t write_buffer_bytes = 64 * 1024)
        : path_(std::move(path)), max_bytes_(max_bytes), max_files_(max_files ? max_files : 1), file_(write_buffer_bytes) {
        if (max_bytes_ == 0) throw std::invalid_argument("chlog: max_bytes must be positive");
        if (!path_.parent_path().empty()) std::filesystem::create_directories(path_.parent_path());
        open();
    }

    bool uses_views() const noexcept override { return detail::exact_sink_type(*this); }
    void log(const log_event& e) override { consume(e); }
    void log_view(const log_event_view& e) override {
        if (detail::exact_sink_type(*this)) consume(e);
        else sink::log_view(e);
    }

private:
    template <class Event>
    void consume(const Event& e) {
        if (!accepts(e)) return;
        if (message_pattern()) write_record(std::string_view(e.payload));
        else write_rendered(e);
    }

    // Keep the rendering buffer off the message-only call path.
    template <class Event>
#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void write_rendered(const Event& e) {
        detail::file_line line;
        render_to(e, line);
        if (line.payload_tail.empty()) write_record(line.view());
        else write_record<detail::file_line&>(line);
    }

public:
    void flush() override {
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        if (file_.is_open()) file_.flush();
    }

private:
    // Pass a plain view by value. The split record borrows its render buffer.
    template <class Line>
    void write_record(Line line) {
        auto size = line.size();
        if constexpr (std::is_same_v<Line, detail::file_line&>) size += line.payload_tail.size();
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        if (!file_.is_open()) open();
        // Account for the newline before rotation; never split a record across files.
        if (bytes_ > 0 && (bytes_ >= max_bytes_ || size >= max_bytes_ - bytes_)) rotate();
        file_.write_line(line);
        bytes_ += size + 1;
    }
    std::filesystem::path numbered(std::size_t n) const {
        auto result = path_;
        result += "." + std::to_string(n);
        return result;
    }
    void open() {
        file_.open(path_);
        bytes_ = static_cast<std::size_t>(std::filesystem::file_size(path_));
    }
    void rotate() {
        file_.flush();
        file_.close();
        std::filesystem::remove(numbered(max_files_));
        for (std::size_t i = max_files_ - 1; i > 0; --i) {
            const auto src = numbered(i);
            if (std::filesystem::exists(src)) std::filesystem::rename(src, numbered(i + 1));
        }
        std::filesystem::rename(path_, numbered(1));
        open();
    }

    std::filesystem::path path_;
    std::size_t max_bytes_{};
    std::size_t max_files_{};
    detail::file_writer file_;
    std::size_t bytes_ = 0;
    std::mutex m_;
};

class daily_file_sink : public sink {
public:
    explicit daily_file_sink(std::filesystem::path dir, std::size_t write_buffer_bytes = 64 * 1024)
        : dir_(std::move(dir)), file_(write_buffer_bytes) {
        if (!dir_.empty()) std::filesystem::create_directories(dir_);
        open(date_string(std::chrono::system_clock::now()));
    }
    unsigned required_metadata() const noexcept override { return timestamp; }

    bool uses_views() const noexcept override { return detail::exact_sink_type(*this); }
    void log(const log_event& e) override { consume(e); }
    void log_view(const log_event_view& e) override {
        if (detail::exact_sink_type(*this)) consume(e);
        else sink::log_view(e);
    }

private:
    template <class Event>
    void consume(const Event& e) {
        if (!accepts(e)) return;
        if (message_pattern()) write_record(e.ts, std::string_view(e.payload));
        else if (e.payload.size() > detail::text_buffer::inline_capacity) write_large(e);
        else {
            detail::text_buffer line;
            render_to(e, line);
            write_record(e.ts, line.view());
        }
    }

    // Only large records benefit from splitting out the payload.
    template <class Event>
    void write_large(const Event& e) {
        detail::file_line line;
        render_to(e, line);
        if (line.payload_tail.empty()) write_record(e.ts, line.view());
        else write_record<detail::file_line&>(e.ts, line);
    }

    template <class Line>
    void write_record(std::chrono::system_clock::time_point timestamp, Line line) {
        const auto* day = detail::cached_time(timestamp).timestamp.data();
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        if (!file_.is_open() || std::memcmp(day, current_day_.data(), current_day_.size()) != 0)
            change_day(std::string(day, current_day_.size()));
        file_.write_line(line);
    }

public:
    void flush() override {
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        if (file_.is_open()) file_.flush();
    }

private:
    void change_day(const std::string& day) {
        if (file_.is_open()) file_.close();
        open(day);
    }
    void open(const std::string& day) {
        file_.open(dir_ / (day + ".log"));
        std::copy_n(day.data(), current_day_.size(), current_day_.data());
    }
    std::filesystem::path dir_;
    std::array<char, 10> current_day_{};
    detail::file_writer file_;
    std::mutex m_;
};

class json_sink : public sink {
public:
    explicit json_sink(std::filesystem::path path, std::size_t write_buffer_bytes = 64 * 1024)
        : file_(write_buffer_bytes) {
        if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
        file_.open(path);
    }
    unsigned required_metadata() const noexcept override { return all_metadata; }

    bool uses_views() const noexcept override { return detail::exact_sink_type(*this); }
    void log(const log_event& e) override { consume(e); }
    void log_view(const log_event_view& e) override {
        if (detail::exact_sink_type(*this)) consume(e);
        else sink::log_view(e);
    }

private:
    template <class Event>
    void consume(const Event& e) {
        if (!accepts(e)) return;
        detail::text_buffer line;
        detail::render_json_to(e, line);
        line.push_back('\n');
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        file_.write(line.data(), line.size());
    }

public:
    void flush() override {
        std::unique_lock<std::mutex> lk(m_, std::defer_lock);
        if (thread_safe_) lk.lock();
        file_.flush();
    }
private:
    detail::file_writer file_;
    std::mutex m_;
};

// =========================== Bounded MPSC Queues ===========================
template <class T> class dual_queue;

namespace detail {
inline constexpr bool is_pow2(std::size_t x) noexcept { return x != 0 && ((x & (x - 1)) == 0); }
inline constexpr std::size_t round_up_pow2(std::size_t x) {
    if (x <= 1) return 1;
    constexpr auto largest = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
    if (x > largest) throw std::length_error("chlog: queue capacity overflow");
    --x;
    for (std::size_t i = 1; i < sizeof(std::size_t) * 8; i <<= 1) x |= x >> i;
    return x + 1;
}

// Bounded spin-wait relaxation. The readiness check is an acquire load, so the
// loop already re-reads memory; this helper only keeps that loop opaque to the
// optimizer. It deliberately uses no CPU-specific instruction and no inline
// assembly: a target that provides a "pause"/"yield" hint is not required, and
// every architecture compiles the same code. Correctness never depends on the
// hint - the queue handshake below covers every sleep transition - so the
// spin phase is a latency optimization only.
inline void spin_backoff(unsigned iteration) noexcept {
    if (iteration < 32u) std::atomic_signal_fence(std::memory_order_seq_cst);
    else std::this_thread::yield();
}

// Lock for extremely short critical sections (a few pointer or index updates).
// Parking a thread and waking it again costs far more than the work it protects,
// so the contending thread spins instead and only yields after a bounded number
// of attempts. Never used for critical sections that can block or allocate.
class spin_mutex {
public:
    void lock() noexcept {
        unsigned retry = 0;
        while (flag_.exchange(true, std::memory_order_acquire)) {
            while (flag_.load(std::memory_order_relaxed)) {
                spin_backoff(retry);
                if (retry < 32u) ++retry;
            }
        }
    }
    void unlock() noexcept { flag_.store(false, std::memory_order_release); }
private:
    std::atomic<bool> flag_{false};
};

// On AArch64 SC load/store pairs avoid an unconditional read-modify-write
// on the shared wake flag. Other architectures retain the exchange handshake.
#if defined(__aarch64__)
inline constexpr auto queue_publish_order = std::memory_order_seq_cst;
inline constexpr auto queue_check_order = std::memory_order_seq_cst;
#else
inline constexpr auto queue_publish_order = std::memory_order_release;
inline constexpr auto queue_check_order = std::memory_order_acquire;
#endif

struct queue_wait {
#if defined(CHLOG_DETAIL_ADDRESS_WAIT)
    // macOS can park directly on a naturally aligned 32-bit word. Checking
    // the expected value and parking are atomic with respect to a wake.
    std::atomic<std::uint32_t> sleeping{0};
    static_assert(sizeof(sleeping) == 4 && decltype(sleeping)::is_always_lock_free);
#else
    std::atomic<bool> sleeping{false};
#endif
#if defined(_LIBCPP_VERSION)
    static constexpr unsigned spin_limit = 768;
    std::atomic<bool> stop{false};
    #if !defined(CHLOG_DETAIL_ADDRESS_WAIT)
    // Timed semaphore waits in libc++ poll with increasing sleeps.
    std::condition_variable data;
    std::mutex park_mutex;
    #endif
    std::atomic<std::size_t> space_waiters{0};
    std::atomic<std::size_t> space_epoch{0};
#else
    std::binary_semaphore sem_not_empty{0};
    std::atomic<bool> stop{false};
    alignas(64) std::atomic<std::size_t> space_epoch{0};
    std::atomic<std::size_t> space_waiters{0};
    static constexpr unsigned spin_limit = 32;
#endif

    void notify_data() noexcept {
#if defined(__aarch64__)
        // Publication precedes this SC load. If it misses the consumer's SC
        // arm, the subsequent SC readiness (or stop) check sees publication.
        if (!sleeping.load(std::memory_order_seq_cst)) return;
#endif
        if (!sleeping.exchange(false, std::memory_order_acq_rel)) return;
#if defined(CHLOG_DETAIL_ADDRESS_WAIT)
        os_sync_wake_by_address_any(&sleeping, sizeof(sleeping), OS_SYNC_WAKE_BY_ADDRESS_NONE);
#elif defined(_LIBCPP_VERSION)
        // Only the publisher that disarmed a sleeper takes the mutex.
        // If the consumer has checked the predicate but not yet parked,
        // wait for it to release the mutex. Signal with the mutex unlocked.
        { std::lock_guard<std::mutex> lock(park_mutex); }
        data.notify_one();
#else
        sem_not_empty.release();
#endif
    }
    void notify_space() noexcept {
#if defined(__aarch64__)
        // The SC free-slot (or stop) store precedes this load. If the load
        // misses a new waiter, its SC retry sees the release. Avoid writing
        // the epoch on every batch when no producer has to block.
        if (!space_waiters.load(std::memory_order_seq_cst)) return;
        space_epoch.fetch_add(1, std::memory_order_seq_cst);
        space_epoch.notify_all();
#else
        space_epoch.fetch_add(1, std::memory_order_seq_cst);
        if (space_waiters.load(std::memory_order_seq_cst)) space_epoch.notify_all();
#endif
    }
    template <class Ready>
    void wait_for_data(std::chrono::milliseconds duration, Ready ready) {
        // Bridge short gaps between adjacent calls. Direct waits lack
        // the timed semaphore's internal polling phase.
        for (unsigned retry = 0; retry < spin_limit && duration.count() > 0; ++retry) {
            if (ready() || stop.load(std::memory_order_acquire)) return;
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
#if defined(_LIBCPP_VERSION) && !defined(CHLOG_DETAIL_ADDRESS_WAIT)
        std::unique_lock<std::mutex> lock(park_mutex);
#endif
#if defined(__aarch64__)
        sleeping.store(true, std::memory_order_seq_cst);
#else
        sleeping.exchange(true, std::memory_order_acq_rel);
#endif
#if defined(CHLOG_DETAIL_ADDRESS_WAIT)
        if (duration.count() > 0 && !ready() && !stop.load(queue_check_order)) {
            using namespace std::chrono;
            constexpr auto limit = duration_cast<milliseconds>(nanoseconds::max());
            const auto ns = duration_cast<nanoseconds>((std::min)(duration, limit));
            // A timeout or interruption just returns to the queue predicate.
            os_sync_wait_on_address_with_timeout(&sleeping, 1, sizeof(sleeping), OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                                OS_CLOCK_MACH_ABSOLUTE_TIME, static_cast<std::uint64_t>(ns.count()));
        }
        sleeping.store(false, std::memory_order_release);
#elif defined(_LIBCPP_VERSION)
        if (!ready() && !stop.load(queue_check_order)) {
            data.wait_for(lock, duration, [&] { return !sleeping.load(std::memory_order_acquire); });
        }
        // A timed-out wait owns no permit. A late notification can at
        // most recheck the predicate of the next wait.
        sleeping.store(false, std::memory_order_release);
#else
        if (ready() || stop.load(queue_check_order)) {
            // A producer may already own a pending release. Consume it before
            // arming another wait, so the binary semaphore never overflows.
            if (!sleeping.exchange(false, std::memory_order_acq_rel)) sem_not_empty.acquire();
            return;
        }
        if (!sem_not_empty.try_acquire_for(duration)) {
            if (!sleeping.exchange(false, std::memory_order_acq_rel)) sem_not_empty.acquire();
        }
#endif
    }
    void signal_stop() noexcept {
        stop.store(true, queue_publish_order);
        notify_data();
        notify_space();
    }
};

#ifdef CHLOG_DETAIL_ADDRESS_WAIT
#undef CHLOG_DETAIL_ADDRESS_WAIT
#endif

template <class T>
class mpsc_ring {
    // A free slot needs its exact producer ticket. A published slot only
    // needs a ready bit: the sole consumer released its previous occupant,
    // so atomic coherence excludes an old publication. Use the rest of the
    // word for the event level and name flag on 64-bit systems. The logger
    // already reserves the top bit of its admission counter for shutdown.
    static constexpr bool packed = std::is_same_v<T, queued_event> &&
        std::numeric_limits<std::size_t>::digits >= 64 && std::numeric_limits<unsigned>::digits <= 32;
    using stored_type = std::conditional_t<packed, queued_payload, T>;
    static constexpr std::size_t ticket(std::size_t pos) noexcept {
        if constexpr (packed) return pos << 1;
        else return pos;
    }
    static bool published(std::size_t seq, std::size_t pos) noexcept {
        if constexpr (packed) return (seq & 1) != 0;
        else return seq == pos + 1;
    }
    static_assert(std::is_nothrow_move_constructible_v<T>);
public:
    mpsc_ring(std::size_t cap, queue_wait* wait)
        : cap_(std::max<std::size_t>(2, cap)), index_shift_(std::countr_zero(cap_)),
          index_mask_((std::size_t{1} << index_shift_) - 1),
          index_factor_(cap_ >> index_shift_), wait_(wait) {
        if (cap_ > static_cast<std::size_t>((std::numeric_limits<std::intptr_t>::max)()) / sizeof(cell))
            throw std::length_error("chlog: queue capacity too large");
        buffer_.reset(new cell[cap_]);
        for (std::size_t i = 0; i < cap_; ++i)
            std::construct_at(&buffer_[i].seq, ticket(i));
    }
    ~mpsc_ring() {
        if (!buffer_) return;
        // Destruction is exclusive. Destroy remaining objects in place
        // without rebuilding events or publishing free slots.
        auto pos = head_.load(std::memory_order_relaxed);
        const auto end = tail_.load(std::memory_order_relaxed);
        for (; pos != end; ++pos) {
            auto& c = buffer_[index(pos)];
            std::destroy_at(std::launder(reinterpret_cast<stored_type*>(c.storage)));
        }
    }
    mpsc_ring(const mpsc_ring&) = delete;
    mpsc_ring& operator=(const mpsc_ring&) = delete;

    bool try_push(T&& value) { return try_publish<false>(std::move(value)); }
    bool push_blocking(T&& value) {
        if (try_push(std::move(value))) return true;
        return wait_for_space(std::move(value));
    }
private:
    // Only a registered space waiter needs the SC retry on AArch64.
    // Ordinary reservations acquire the slot without ordering unrelated stores.
    template <bool waiting>
    bool try_publish(T&& value) {
        if (wait_ && wait_->stop.load(std::memory_order_acquire)) return false;
        std::size_t pos = tail_.load(std::memory_order_relaxed);
        cell* c;
        unsigned conflicts = 0;
        for (;;) {
            c = &buffer_[index(pos)];
            const auto seq = c->seq.load(waiting ? queue_check_order : std::memory_order_acquire);
            if (seq == ticket(pos)) {
                if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
                // A producer that repeatedly loses its reservation lets another
                // runnable thread progress before contending for the tail again.
                if (++conflicts == 4) {
                    std::this_thread::yield();
                    conflicts = 0;
                }
            } else {
                // A published tag carries no ticket. Recheck the tail to
                // distinguish a full queue from losing a race to a producer.
                if constexpr (packed) {
                    const auto next = tail_.load(std::memory_order_relaxed);
                    if (next == pos) return false;
                    pos = next;
                } else {
                    if (static_cast<std::intptr_t>(seq - pos) < 0) return false;
                    pos = tail_.load(std::memory_order_relaxed);
                }
            }
        }
        std::construct_at(reinterpret_cast<stored_type*>(c->storage), std::move(value));
        if constexpr (packed) {
            const auto tag = (static_cast<std::size_t>(value.lvl) << 2) | (value.capture_name ? 3u : 1u);
            c->seq.store(tag, queue_publish_order);
        } else c->seq.store(pos + 1, queue_publish_order);
        if (wait_) wait_->notify_data();
        return true;
    }

public:
    std::size_t pop_batch(std::vector<T>& out, std::size_t max_batch) {
        const auto n = pop_batch_unnotified(out, max_batch);
        if (n && wait_) wait_->notify_space();
        return n;
    }
    // The dual queue releases both tiers before sending one shared space
    // notification. Standalone ring consumers use pop_batch() above.
    std::size_t pop_batch_unnotified(std::vector<T>& out, std::size_t max_batch) {
        if (had_backlog_) return drain_batch<true>(out, max_batch);
        const auto n = drain_batch<false>(out, max_batch);
        if (n >= 128) had_backlog_ = true;
        return n;
    }
private:
    // A small or intermittently filled ring uses the simple ready-slot loop.
    // After a substantial backlog, bridge brief gaps in producer publication.
    template <bool bridge_gaps>
    std::size_t drain_batch(std::vector<T>& out, std::size_t max_batch) {
        const auto limit = (std::min)(max_batch, cap_);
        if (limit > out.max_size() - out.size()) throw std::length_error("chlog: batch too large");
        // Reserve before releasing any slots, so allocation failure leaves the
        // queue intact. The logger preallocates this storage once.
        if (out.capacity() - out.size() < limit) out.reserve(out.size() + limit);
        auto pos = head_.load(std::memory_order_relaxed);
        auto offset = index(pos);
        std::size_t n = 0;
        unsigned retries = 128; // Shared by all gaps in this batch.
        while (n < limit) {
            auto& c = buffer_[offset];
            const auto seq = c.seq.load(std::memory_order_acquire);
            if (!published(seq, pos)) {
                if constexpr (bridge_gaps) {
                    if (n >= 2 && retries != 0) {
                        --retries;
                        std::atomic_signal_fence(std::memory_order_seq_cst);
                        continue;
                    }
                }
                break;
            }
            auto* obj = std::launder(reinterpret_cast<stored_type*>(c.storage));
            if constexpr (packed) out.emplace_back(std::move(*obj), seq);
            else out.emplace_back(std::move(*obj));
            std::destroy_at(obj);
            c.seq.store(ticket(pos + cap_), queue_publish_order);
            ++pos;
            ++n;
            if (++offset == cap_) offset = 0;
        }
        if constexpr (bridge_gaps) had_backlog_ = n > 1;
        if (n) head_.store(pos, std::memory_order_release);
        return n;
    }
public:
    void wait_for_data(std::chrono::milliseconds duration) {
        if (wait_) wait_->wait_for_data(duration, [&] { return ready(); });
        else std::this_thread::sleep_for(duration);
    }
    void signal_stop() { if (wait_) wait_->signal_stop(); }
    // After joining the only consumer and all publishers, only the positions
    // and capacity are observable through logger statistics.
    void release_drained_storage() noexcept { buffer_.reset(); }
    std::size_t size_relaxed() const noexcept {
        const auto head = head_.load(std::memory_order_relaxed);
        return (std::min)(cap_, tail_.load(std::memory_order_relaxed) - head);
    }
    std::size_t capacity() const noexcept { return cap_; }
    std::size_t tail() const noexcept { return tail_.load(std::memory_order_acquire); }
    std::size_t head() const noexcept { return head_.load(std::memory_order_acquire); }
    bool ready() const noexcept {
        const auto pos = head_.load(std::memory_order_relaxed);
        return published(buffer_[index(pos)].seq.load(queue_check_order), pos);
    }
private:
    bool wait_for_space(T&& value) {
        // Small rings frequently release a slot while a producer is joining
        // the wait. Bound the retry count before entering the epoch protocol.
        if (cap_ <= 32) {
            for (unsigned retry = 0; retry < 8; ++retry) {
                spin_backoff(retry);
                if (try_push(std::move(value))) return true;
            }
        }
        if (!wait_) {
            while (!try_push(std::move(value))) std::this_thread::yield();
            return true;
        }
        // Join before sampling the epoch. In SC order, either the consumer
        // observes this waiter and notifies, or the retry observes the
        // released slot / stop flag, directly or via the epoch publication.
        // The usual non-full producer path never touches the waiter count.
        wait_->space_waiters.fetch_add(1, std::memory_order_seq_cst);
        bool accepted = false;
        for (;;) {
            const auto epoch = wait_->space_epoch.load(std::memory_order_seq_cst);
            if ((accepted = try_publish<true>(std::move(value)))) break;
            if (wait_->stop.load(queue_check_order)) break;
            wait_->space_epoch.wait(epoch, std::memory_order_acquire);
        }
        wait_->space_waiters.fetch_sub(1, std::memory_order_seq_cst);
        return accepted;
    }

    struct cell {
        // Leave the union inactive until the ring constructs seq with
        // its initial ticket. Default-constructing the atomic first would
        // zero every cache line in a separate pass over the entire ring.
        union { std::atomic<std::size_t> seq; };
        cell() noexcept {}
        static_assert(std::is_trivially_destructible_v<decltype(seq)>);
        alignas(stored_type) unsigned char storage[sizeof(stored_type)];
    };
    std::size_t index(std::size_t pos) const noexcept {
        if (index_factor_ == 1) return pos & index_mask_;
        // Default low-priority rings have 3 * 2^k slots. A constant remainder
        // by 3 avoids a hardware divide while keeping the exact capacity.
        if (index_factor_ == 3)
            return (((pos >> index_shift_) % 3) << index_shift_) | (pos & index_mask_);
        return pos % cap_;
    }
    std::size_t cap_;
    int index_shift_;
    std::size_t index_mask_;
    std::size_t index_factor_;
    std::unique_ptr<cell[]> buffer_;
    queue_wait* wait_;
    alignas(64) std::atomic<std::size_t> tail_{0};
    alignas(64) std::atomic<std::size_t> head_{0};
    bool had_backlog_ = false; // Single-consumer state.
    // Keep weighted scheduling next to the consumer head. Putting it next
    // to the wake flag invalidates the producers' cache line on every batch.
    friend class chlog::dual_queue<T>;
    bool low_first_ = false;
};
} // namespace detail

template <class T>
class dual_queue {
public:
    struct positions { std::size_t hi, lo; };
    explicit dual_queue(std::size_t total_cap, bool weighted = true)
        : hi_(weighted ? std::make_unique<detail::mpsc_ring<T>>(high_capacity(total_cap), &wait_) : nullptr),
          lo_(weighted ? std::max<std::size_t>(4, total_cap) - high_capacity(total_cap)
                       : std::max<std::size_t>(2, total_cap), &wait_) {}

    bool try_push(T&& value, int weight) { return ring(weight).try_push(std::move(value)); }
    bool push_blocking(T&& value, int weight) { return ring(weight).push_blocking(std::move(value)); }
    std::size_t pop_batch(std::vector<T>& out, std::size_t max_batch) {
        if (!hi_) return lo_.pop_batch(out, max_batch);
        // Give both tiers service, including batch_max == 1.
        std::size_t n = 0;
        struct notify_released {
            detail::queue_wait& wait;
            const std::size_t& count;
            // If a later tier fails to reserve output storage, slots released
            // by an earlier tier must still wake blocked producers.
            ~notify_released() { if (count) wait.notify_space(); }
        } notify{wait_, n};
        if (max_batch == 1 && hi_->low_first_) n += lo_.pop_batch_unnotified(out, 1);
        hi_->low_first_ = !hi_->low_first_;
        if (n < max_batch) n += hi_->pop_batch_unnotified(out, std::max<std::size_t>(1, max_batch - max_batch / 4) - n);
        if (n < max_batch) n += lo_.pop_batch_unnotified(out, max_batch - n);
        if (n < max_batch) n += hi_->pop_batch_unnotified(out, max_batch - n);
        return n;
    }
    void wait_for_data(std::chrono::milliseconds duration) {
        wait_.wait_for_data(duration, [&] { return lo_.ready() || (hi_ && hi_->ready()); });
    }
    void signal_stop() { wait_.signal_stop(); }
    std::size_t size_relaxed() const noexcept { return lo_.size_relaxed() + (hi_ ? hi_->size_relaxed() : 0); }
    std::size_t capacity() const noexcept { return lo_.capacity() + (hi_ ? hi_->capacity() : 0); }
    positions tails() const noexcept { return {hi_ ? hi_->tail() : 0, lo_.tail()}; }
    positions heads() const noexcept { return {hi_ ? hi_->head() : 0, lo_.head()}; }
private:
    friend class logger;
    void release_drained_storage() noexcept {
        lo_.release_drained_storage();
        if (hi_) hi_->release_drained_storage();
    }
    static std::size_t high_capacity(std::size_t total) { return std::max<std::size_t>(2, total / 4); }
    detail::mpsc_ring<T>& ring(int weight) { return hi_ && weight >= 3 ? *hi_ : lo_; }
    alignas(64) detail::queue_wait wait_;
    std::unique_ptr<detail::mpsc_ring<T>> hi_;
    detail::mpsc_ring<T> lo_;
};

// =========================== Parallel Sink Dispatch ===========================
//
// One record fanned out to N sinks used to cost N+ allocator calls plus a
// std::function, a queue node and a shared_ptr, and every task took a mutex and
// woke a condition variable. The structures below keep the same observable
// behaviour (one task per sink, bounded pending tasks, per-record level flushes,
// one dequeued count per record) with no per-record allocation:
//   * a task is a trivially copyable {job, sink} pair,
//   * jobs are recycled through a chunked free list, and
//   * pending tasks live in a bounded task ring drained in batches.
namespace detail {

// Unit of work for the parallel sink pool. Trivially copyable, so it can be
// stored in a ring directly instead of behind std::function.
struct sink_task {
    struct parallel_job* job;
    sink* output;
};

// One record in flight. Tasks keep it alive with an intrusive reference count;
// the last task to finish returns it to the pool.
struct parallel_job {
    log_event event;
    std::atomic<std::size_t> remaining{0};
    // Only the last completing worker links a job back onto the free list.
    union {
        parallel_job* next_free = nullptr;
        bool flush_event;
    };
};

// Chunks stay alive until the pool stops and every worker has joined.
// Storage grows with the high-water mark of records in flight.
//
// The free list is deliberately split so that no lock is shared between the
// logging threads and the workers:
//   * a worker retires a finished job onto a lock-free stack with one CAS; a
//     node is never unlinked individually (a producer takes the whole stack at
//     once), so no ABA tagging is needed on this path;
//   * a logging thread acquires from its own cached list and only touches the
//     shared stack - or allocates a chunk - when that list runs dry.
// The only lock is the one protecting the acquire cache, which workers never
// touch. It therefore stays on the logging threads' side instead of bouncing
// between producers and workers for every record.
class job_pool {
public:
    parallel_job* acquire() {
        std::lock_guard<spin_mutex> lock(mutex_);
        if (!cache_) {
            cache_ = returns_.exchange(nullptr, std::memory_order_acq_rel);
            if (!cache_) grow();
        }
        auto* job = cache_;
        cache_ = job->next_free;
        return job;
    }
    // Called only after all workers and submitters have finished.
    void release_storage() noexcept {
        cache_ = nullptr;
        returns_.store(nullptr, std::memory_order_relaxed);
        decltype(chunks_){}.swap(chunks_);
    }
    // Called by the worker that completes the record.
    void retire(parallel_job* job) noexcept {
        // Payload and name are not retained: the next record move-assigns a
        // freshly built string into the job, which frees these buffers anyway.
        // Releasing them here keeps a burst of large messages from pinning
        // memory for the pool's lifetime and moves the free off the producer.
        std::string{}.swap(job->event.payload);
        std::string{}.swap(job->event.name);
        auto* head = returns_.load(std::memory_order_relaxed);
        do {
            job->next_free = head;
        } while (!returns_.compare_exchange_weak(head, job, std::memory_order_release,
                                                 std::memory_order_relaxed));
    }
private:
    void grow() {
        constexpr std::size_t chunk = 32;
        std::unique_ptr<parallel_job[]> block(new parallel_job[chunk]);
        auto* jobs = block.get();
        chunks_.push_back(std::move(block));
        for (std::size_t i = 0; i < chunk; ++i) {
            jobs[i].next_free = cache_;
            cache_ = &jobs[i];
        }
    }
    mutable spin_mutex mutex_;
    parallel_job* cache_ = nullptr;
    alignas(64) std::atomic<parallel_job*> returns_{nullptr};
    std::vector<std::unique_ptr<parallel_job[]>> chunks_;
};

// Tasks are drained in batches; the buffer itself is reused by each worker.
inline constexpr std::size_t sink_batch_max = 64;

// Bounded multi-producer / multi-consumer queue of fixed-size sink tasks. Only a
// job pointer travels through the queue, so no record ever allocates here. A
// producer blocks once the pending count reaches the configured capacity - the
// documented backpressure contract - and a stopping queue releases every blocked
// producer so shutdown cannot hang behind a full pool.
//
// The ring itself is guarded by a spin lock: a push is a couple of index updates
// and a task copy, so a contending producer must not pay a kernel park and wakeup.
// Blocked producers wait on space_. Idle workers register under the lock,
// then park on a semaphore so a wake can be handed off after unlocking.
// Each permit removes exactly one registration, including during shutdown.
class task_queue {
public:
    explicit task_queue(std::size_t capacity)
        : capacity_((std::max)(std::size_t{1}, capacity)), buffer_(new sink_task[capacity_]) {}
    task_queue(const task_queue&) = delete;
    task_queue& operator=(const task_queue&) = delete;

    // Pushes tasks in chunks bounded by the batch size, so one record's fan-out
    // costs one lock acquisition instead of one per sink. Returns how many were
    // accepted; fewer only when the queue is stopping. A waiting producer is
    // released by stop() and reports every remaining task as rejected.
    std::size_t push_batch(const sink_task* tasks, std::size_t count) {
        std::size_t pushed = 0;
        while (pushed < count) {
            const auto chunk = (std::min)(count - pushed, (std::min)(capacity_, sink_batch_max));
            std::unique_lock<spin_mutex> lock(mutex_);
            ++space_waiters_;
            space_.wait(lock, [&] { return stopped_ || pending_ + chunk <= capacity_; });
            --space_waiters_;
            if (stopped_) return pushed;
            for (std::size_t i = 0; i < chunk; ++i) {
                buffer_[tail_] = tasks[pushed + i];
                tail_ = tail_ + 1 == capacity_ ? 0 : tail_ + 1;
            }
            pending_ += chunk;
            hint_.store(true, std::memory_order_relaxed);
            // Workers take up to sink_batch_max tasks. Request one worker
            // for each new batch, including the first task in an empty ring.
            const bool wake = parked_ != 0 && (pending_ - 1) % sink_batch_max < chunk;
            if (wake) --parked_;
            lock.unlock();
            pushed += chunk;
            if (wake) data_.release();
        }
        return pushed;
    }
    // Blocks until at least one task is available or the queue stops. Returns 0
    // only once the queue has stopped and drained. The drained tasks are counted
    // as active until the caller reports them with finish_batch() or the next
    // pop_batch()'s completed argument. Use exactly one completion path per batch.
    std::size_t pop_batch(sink_task* out, std::size_t max, std::size_t completed = 0) {
        for (unsigned retry = 0; retry < 128; ++retry) {
            if (completed || hint_.load(std::memory_order_relaxed)) {
                std::unique_lock<spin_mutex> lock(mutex_);
                // Retire the previous batch and take the next under one lock.
                // Account for completion before parking, so idle barriers also
                // finish when no more work arrives.
                active_ -= completed;
                completed = 0;
                const auto n = drain(out, max);
                notify_idle();
                const bool wake = n != 0 && space_waiters_ != 0;
                lock.unlock();
                if (wake) space_.notify_all();
                if (n) return n;
            }
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        std::unique_lock<spin_mutex> lock(mutex_);
        while (!pending_ && !stopped_) {
            ++parked_;
            lock.unlock();
            data_.acquire();
            lock.lock();
        }
        const auto n = drain(out, max);
        const bool wake = n != 0 && space_waiters_ != 0;
        lock.unlock();
        if (wake) space_.notify_all();
        return n;
    }
    // Reports tasks handed out by pop_batch() as fully processed.
    void finish_batch(std::size_t count) {
        std::unique_lock<spin_mutex> lock(mutex_);
        active_ -= count;
        notify_idle();
    }
    // Flush barrier: blocks until no task is queued and none is being processed.
    // A record that is still being submitted counts as concurrent with the
    // barrier, matching the documented flush contract.
    void wait_idle() {
        {
            std::lock_guard<spin_mutex> lock(mutex_);
            if (!pending_ && !active_) return;
            idle_requested_.store(true, std::memory_order_relaxed);
        }
        idle_requested_.wait(true, std::memory_order_acquire);
    }
    void stop() {
        std::size_t parked;
        {
            std::lock_guard<spin_mutex> lock(mutex_);
            parked = std::exchange(parked_, 0);
            stopped_ = true;
            hint_.store(false, std::memory_order_relaxed);
        }
        space_.notify_all();
        if (parked) data_.release(static_cast<std::ptrdiff_t>(parked));
    }
    // Statistics use the counters, never the task array.
    void release_drained_storage() noexcept { buffer_.reset(); }
    std::size_t pending() const {
        std::lock_guard<spin_mutex> lock(mutex_);
        return pending_;
    }
    // Tasks queued or being written by a worker; the "dequeued" statistic is
    // derived from it without touching the logging path.
    std::size_t outstanding() const {
        std::lock_guard<spin_mutex> lock(mutex_);
        return pending_ + active_;
    }
private:
    // Work and idle requests are serialized by mutex_. A single flag
    // covers every barrier waiting for the next fully drained queue.
    void notify_idle() {
        if (!active_ && !pending_ && idle_requested_.load(std::memory_order_relaxed)) {
            idle_requested_.store(false, std::memory_order_release);
            idle_requested_.notify_all();
        }
    }
    // Requires the lock. Copies up to `max` tasks out, oldest first, and moves
    // them from the pending count to the active count.
    std::size_t drain(sink_task* out, std::size_t max) {
        const auto count = (std::min)(max, pending_);
        const auto first = (std::min)(count, capacity_ - head_);
        std::copy_n(buffer_.get() + head_, first, out);
        std::copy_n(buffer_.get(), count - first, out + first);
        head_ += first;
        if (head_ == capacity_) head_ = count - first;
        pending_ -= count;
        active_ += count;
        // A caller taking less than a worker batch can leave part of a
        // signalled batch behind. Hand that work to another parked caller.
        if (max < sink_batch_max && pending_ && parked_) {
            --parked_;
            data_.release();
        }
        // Only this thread pushes the hint back down, and it holds the lock, so
        // no producer can be interleaved between the test and the store.
        if (pending_ == 0) hint_.store(false, std::memory_order_relaxed);
        return count;
    }
    const std::size_t capacity_;
    std::unique_ptr<sink_task[]> buffer_; // Each slot is assigned before it is read.
    // Producer-written and consumer-polled purely as a heuristic ("work may be
    // available"); relaxed suffices because a consumer that follows the hint
    // takes the lock and re-checks pending_ before touching the ring. Split onto
    // its own line to keep the ring indices and parked counter out of the same
    // coherence traffic.
    alignas(64) std::atomic<bool> hint_{false};
    mutable spin_mutex mutex_;
    std::condition_variable_any space_;
    std::atomic<bool> idle_requested_{false};
    std::counting_semaphore<> data_{0};
    std::size_t head_ = 0, tail_ = 0, pending_ = 0, space_waiters_ = 0;
    std::size_t active_ = 0;
    alignas(64) std::size_t parked_ = 0;
    bool stopped_ = false;
};

} // namespace detail

// =========================== Thread Pool ===========================

class thread_pool {
public:
    explicit thread_pool(std::size_t n, std::size_t capacity = 1024)
        : capacity_(std::max<std::size_t>(1, capacity)) {
        n = std::max<std::size_t>(1, n);
        workers_.reserve(n);
        try {
            for (std::size_t i = 0; i < n; ++i) workers_.emplace_back([this] { run(); });
        } catch (...) {
            shutdown();
            throw;
        }
    }
    ~thread_pool() { shutdown(); }

    bool enqueue(std::function<void()> task) {
        {
            std::unique_lock<std::mutex> lk(m_);
            space_.wait(lk, [&] { return stop_ || (!draining_ && tasks_.size() < capacity_); });
            if (stop_) return false;
            tasks_.push(std::move(task));
        }
        work_.notify_one();
        return true;
    }
    void wait_idle() {
        std::unique_lock<std::mutex> barrier(barrier_mu_);
        std::unique_lock<std::mutex> lk(m_);
        draining_ = true;
        idle_.wait(lk, [&] { return tasks_.empty() && active_ == 0; });
        draining_ = false;
        lk.unlock();
        space_.notify_all();
    }
    void shutdown() {
        std::lock_guard<std::mutex> join(join_mu_);
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        work_.notify_all();
        space_.notify_all();
        for (auto& worker : workers_) if (worker.joinable()) worker.join();
        workers_.clear();
    }
    std::size_t queue_size() const {
        std::lock_guard<std::mutex> lk(m_);
        return tasks_.size();
    }
private:
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(m_);
                work_.wait(lk, [&] { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop();
                ++active_;
            }
            space_.notify_one();
            try { task(); } catch (...) { /* User tasks must not terminate the worker. */ }
            task = {};
            {
                std::lock_guard<std::mutex> lk(m_);
                --active_;
                if (tasks_.empty() && active_ == 0) idle_.notify_all();
            }
        }
    }
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> tasks_;
    const std::size_t capacity_;
    mutable std::mutex m_;
    std::mutex join_mu_;
    std::mutex barrier_mu_;
    std::condition_variable work_, space_, idle_;
    std::size_t active_ = 0;
    bool stop_ = false;
    bool draining_ = false;
};

// =========================== Logger ===========================

class logger {
    template <class Fmt>
    static constexpr bool runtime_format = std::is_convertible_v<Fmt, std::string_view> &&
        !(std::is_array_v<std::remove_reference_t<Fmt>> &&
          std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>);
public:
    explicit logger(logger_config cfg)
        : name_(std::move(cfg.name)), pattern_(std::move(cfg.pattern)),
          level_(cfg.level), flush_level_(cfg.flush_on_level),
          allowed_metadata_(static_cast<unsigned char>((cfg.capture_timestamp ? sink::timestamp : 0u) |
                            (cfg.capture_thread_id ? sink::thread_id : 0u) |
                            (cfg.capture_logger_name ? sink::logger_name : 0u) |
                            (cfg.capture_source_location ? sink::source_location : 0u))),
          pool_size_(cfg.sink_pool_size),
          pool_capacity_(!cfg.single_threaded && !cfg.async.enabled && cfg.parallel_sinks
              ? (std::max)(std::size_t{2}, cfg.sink_queue_capacity) : 0),
          single_threaded_(cfg.single_threaded) {
        pattern_.shrink_to_fit();
        preset_ = classify_pattern(pattern_);
        capture_mask_.store(static_cast<unsigned char>(configured_metadata()), std::memory_order_relaxed);
        if (!single_threaded_ && cfg.async.enabled) {
            async_ = std::make_unique<async_state>(cfg.async);
            async_->worker = std::thread([this] { worker_loop(); });
        }
        // A queued logger always owns its records; otherwise the caller may
        // format into view sinks until proven wrong (see inline_dispatch()).
        inline_ok_.store(!async_, std::memory_order_relaxed);
    }
    ~logger() {
        shutdown();
        auto* node = first_sink_.next.load(std::memory_order_relaxed);
        while (node) {
            auto* next = node->next.load(std::memory_order_relaxed);
            delete node;
            node = next;
        }
    }
    logger(const logger&) = delete;
    logger& operator=(const logger&) = delete;

    void add_sink(std::shared_ptr<sink> s) {
        if (!s) throw std::invalid_argument("chlog: null sink");
        call_guard active(*this);
        if (!active) return;
        std::lock_guard<detail::compact_mutex> lk(sinks_mu_);
        s->set_pattern(pattern_for_sink());
        s->set_thread_safe(!single_threaded_);
        if (!s->uses_views()) {
            views_only_.store(false, std::memory_order_release);
            inline_ok_.store(false, std::memory_order_release);
        }
        required_metadata_ |= static_cast<unsigned char>(s->required_metadata());
        update_metadata();
        auto* previous = sinks_tail_.load(std::memory_order_relaxed);
        auto node = previous ? std::make_unique<sink_node>(std::move(s), previous->count + 1) : nullptr;
        auto* added = node ? node.get() : &first_sink_;
        // Only add_sink() creates the pool, under sinks_mu_. One destination
        // needs no queue, job pool or worker state unless explicitly requested.
        if (pool_capacity_ && !parallel_ &&
            (added->count >= 2 || pool_size_ != 0))
            start_parallel(added->count);
        if (previous) {
            previous->next.store(node.release(), std::memory_order_release);
        } else first_sink_.output = std::move(s);
        sinks_tail_.store(added, std::memory_order_release);
    }
    void set_level(level lv) noexcept {
        level_.store(lv, std::memory_order_relaxed);
    }
    bool should_log(level lv) const noexcept {
        if (single_threaded_) return lv >= level_.load(std::memory_order_relaxed) && lv != level::off && !shutdown_done_;
        const auto threshold = level_.load(std::memory_order_relaxed);
        return lv >= threshold && lv != level::off &&
               !(counters().entries.load(std::memory_order_relaxed) & closed_bit);
    }
    void set_pattern(std::string pat) {
        call_guard active(*this);
        if (!active) return;
        std::lock_guard<detail::compact_mutex> lk(sinks_mu_);
        const auto kind = classify_pattern(pat);
        if (kind != preset::custom) pat.shrink_to_fit();
        pattern_.swap(pat);
        preset_ = kind;
        // Enable newly required fields before publishing sink patterns.
        update_metadata();
        if (auto current = current_sinks()) {
            for (auto& s : current) s->set_pattern(pattern_for_sink());
        }
    }
    void set_flush_on(level lv) noexcept {
        flush_level_.store(lv, std::memory_order_relaxed);
    }

    template <class... Args>
    void log(level lv, detail::format_string<Args...> fmt, Args&&... args) {
        if (!should_log(lv)) return;
        submit_format(lv, std::source_location::current(), fmt, std::forward<Args>(args)...);
    }
    template <class Fmt, class... Args>
    void log(level lv, Fmt&& fmt, Args&&... args)
        requires(runtime_format<Fmt>) {
        if (!should_log(lv)) return;
        submit_runtime(lv, std::source_location::current(), std::string_view(fmt), std::forward<Args>(args)...);
    }
    template <class... Args>
    void log_at(level lv, const std::source_location& loc, detail::format_string<Args...> fmt, Args&&... args) {
        if (!should_log(lv)) return;
        submit_format(lv, loc, fmt, std::forward<Args>(args)...);
    }
    template <class Fmt, class... Args>
    void log_at(level lv, const std::source_location& loc, Fmt&& fmt, Args&&... args)
        requires(runtime_format<Fmt>) {
        if (!should_log(lv)) return;
        submit_runtime(lv, loc, std::string_view(fmt), std::forward<Args>(args)...);
    }
    template <class... Args>
    void log_at_no_loc(level lv, detail::format_string<Args...> fmt, Args&&... args) {
        log_at(lv, std::source_location{}, fmt, std::forward<Args>(args)...);
    }
    template <class Fmt, class... Args>
    void log_at_no_loc(level lv, Fmt&& fmt, Args&&... args)
        requires(runtime_format<Fmt>) {
        log_at(lv, std::source_location{}, std::forward<Fmt>(fmt), std::forward<Args>(args)...);
    }
    // Already formatted text; braces are copied literally.
    void log_raw(level lv, std::string_view message,
                 const std::source_location& loc = std::source_location::current()) {
        if (!should_log(lv)) return;
        submit_message(lv, loc, message);
    }

    template <class... Args>
    void trace(detail::format_string<Args...> f, Args&&... a) { log(level::trace, f, std::forward<Args>(a)...); }
    template <class Fmt, class... Args>
    void trace(Fmt&& f, Args&&... a)
        requires(std::is_convertible_v<Fmt, std::string_view> &&
                 !(std::is_array_v<std::remove_reference_t<Fmt>> &&
                   std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>)) {
        log(level::trace, std::forward<Fmt>(f), std::forward<Args>(a)...);
    }

    template <class... Args>
    void debug(detail::format_string<Args...> f, Args&&... a) { log(level::debug, f, std::forward<Args>(a)...); }
    template <class Fmt, class... Args>
    void debug(Fmt&& f, Args&&... a)
        requires(std::is_convertible_v<Fmt, std::string_view> &&
                 !(std::is_array_v<std::remove_reference_t<Fmt>> &&
                   std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>)) {
        log(level::debug, std::forward<Fmt>(f), std::forward<Args>(a)...);
    }

    template <class... Args>
    void info(detail::format_string<Args...> f, Args&&... a) { log(level::info, f, std::forward<Args>(a)...); }
    template <class Fmt, class... Args>
    void info(Fmt&& f, Args&&... a)
        requires(std::is_convertible_v<Fmt, std::string_view> &&
                 !(std::is_array_v<std::remove_reference_t<Fmt>> &&
                   std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>)) {
        log(level::info, std::forward<Fmt>(f), std::forward<Args>(a)...);
    }

    template <class... Args>
    void warn(detail::format_string<Args...> f, Args&&... a) { log(level::warn, f, std::forward<Args>(a)...); }
    template <class Fmt, class... Args>
    void warn(Fmt&& f, Args&&... a)
        requires(std::is_convertible_v<Fmt, std::string_view> &&
                 !(std::is_array_v<std::remove_reference_t<Fmt>> &&
                   std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>)) {
        log(level::warn, std::forward<Fmt>(f), std::forward<Args>(a)...);
    }

    template <class... Args>
    void error(detail::format_string<Args...> f, Args&&... a) { log(level::error, f, std::forward<Args>(a)...); }
    template <class Fmt, class... Args>
    void error(Fmt&& f, Args&&... a)
        requires(std::is_convertible_v<Fmt, std::string_view> &&
                 !(std::is_array_v<std::remove_reference_t<Fmt>> &&
                   std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>)) {
        log(level::error, std::forward<Fmt>(f), std::forward<Args>(a)...);
    }

    template <class... Args>
    void critical(detail::format_string<Args...> f, Args&&... a) { log(level::critical, f, std::forward<Args>(a)...); }
    template <class Fmt, class... Args>
    void critical(Fmt&& f, Args&&... a)
        requires(std::is_convertible_v<Fmt, std::string_view> &&
                 !(std::is_array_v<std::remove_reference_t<Fmt>> &&
                   std::is_same_v<std::remove_cv_t<std::remove_extent_t<std::remove_reference_t<Fmt>>>, char>)) {
        log(level::critical, std::forward<Fmt>(f), std::forward<Args>(a)...);
    }


    void flush() {
        call_guard active(*this);
        if (!active) return;
        if (async_) {
            // Per-tier publication positions include slots reserved by producers.
            // A count alone is insufficient because high-priority records can overtake lows.
            const auto target = async_->queue.tails();
            for (;;) {
                const auto epoch = async_->dequeued.load(std::memory_order_acquire);
                // Include the published count so stats() after flush also
                // observes all records covered by this barrier.
                if (reached(epoch, target.hi + target.lo) &&
                    reached(async_->completed_hi.load(std::memory_order_acquire), target.hi) &&
                    reached(async_->completed_lo.load(std::memory_order_acquire), target.lo)) break;
                async_->dequeued.wait(epoch, std::memory_order_acquire);
            }
        }
        wait_parallel_idle();
        flush_sinks();
    }
    void shutdown() {
        if (single_threaded_) {
            if (!shutdown_done_) { shutdown_done_ = true; flush_sinks(); }
            return;
        }
        std::lock_guard<detail::compact_mutex> join(shutdown_mu_);
        if (shutdown_done_) return;
        calls_.fetch_or(closed_bit, std::memory_order_acq_rel);
        const auto submitted = counters().entries.fetch_or(closed_bit, std::memory_order_seq_cst);
        // Cancel blocked queue submissions before waiting for their guards.
        if (async_) async_->queue.signal_stop();
        for (;;) {
            const auto active = calls_.load(std::memory_order_acquire);
            if (active == closed_bit) break;
            calls_.wait(active, std::memory_order_acquire);
        }
        for (;;) {
            const auto completed = counters().returns.load(std::memory_order_seq_cst);
            if (completed == submitted) break;
            counters().returns.wait(completed, std::memory_order_acquire);
        }
        if (async_) {
            async_->stop.store(true, std::memory_order_release);
            async_->queue.signal_stop();
            if (async_->worker.joinable()) async_->worker.join();
            async_->queue.release_drained_storage();
            decltype(async_->batch){}.swap(async_->batch);
        }
        if (parallel_) stop_parallel(*parallel_);
        flush_sinks();
        shutdown_done_ = true;
    }
    metrics_snapshot stats() const {
        metrics_snapshot result;
        const auto* pool = current_parallel();
        result.dropped = async_ ? async_->dropped.load(std::memory_order_relaxed) : 0;
        if (async_) {
            const auto accepted = async_->queue.tails();
            result.enqueued = accepted.hi + accepted.lo;
        } else result.enqueued = static_cast<std::size_t>(counters().entries.load(std::memory_order_acquire) & ~closed_bit);
        // Completed records: everything whose call already returned minus the
        // tasks still queued or being written. Exact once the pool has drained,
        // and derived without adding any per-record work to the logging path.
        if (async_) {
            result.dequeued = async_->dequeued.load(std::memory_order_acquire);
        } else if (pool) {
            const auto outstanding = pool->tasks->outstanding();
            const auto returned = static_cast<std::size_t>(counters().returns.load(std::memory_order_acquire));
            result.dequeued = returned > outstanding ? returned - outstanding : 0;
        } else {
            result.dequeued = static_cast<std::size_t>(counters().returns.load(std::memory_order_acquire));
        }
        result.flushed = static_cast<std::size_t>(flushed_.load(std::memory_order_relaxed));
        result.errors = static_cast<std::size_t>(errors_.load(std::memory_order_relaxed));
        if (async_) result.queue_size = async_->queue.size_relaxed();
        else if (pool) result.queue_size = pool->tasks->pending();
        return result;
    }
    std::size_t queue_capacity() const noexcept { return async_ ? async_->queue.capacity() : 0; }

private:
    struct parallel_state; // defined below with the rest of the dispatch state
    // The sink API only appends: nodes stay alive until shutdown has joined all
    // users. A captured tail bounds each traversal without refcount operations.
    struct sink_node {
        sink_node(std::shared_ptr<sink> s, std::size_t n) : output(std::move(s)), count(n) {}
        std::shared_ptr<sink> output;
        const std::size_t count;
        std::atomic<sink_node*> next{nullptr};
    };
    struct sink_snapshot {
        const sink_node* first = nullptr;
        const sink_node* last = nullptr;
        struct iterator {
            const sink_node* node;
            const sink_node* last;
            const std::shared_ptr<sink>& operator*() const noexcept { return node->output; }
            iterator& operator++() noexcept {
                node = node == last ? nullptr : node->next.load(std::memory_order_acquire);
                return *this;
            }
            bool operator!=(const iterator& other) const noexcept { return node != other.node; }
        };
        iterator begin() const noexcept { return {first, last}; }
        iterator end() const noexcept { return {nullptr, last}; }
        bool empty() const noexcept { return last == nullptr; }
        explicit operator bool() const noexcept { return !empty(); }
        std::size_t size() const noexcept { return last ? last->count : 0; }
    };
    sink_snapshot current_sinks() const noexcept {
        auto* last = sinks_tail_.load(std::memory_order_acquire);
        // The tail's release publishes head and every link through this tail.
        return last ? sink_snapshot{&first_sink_, last} : sink_snapshot{};
    }
    struct log_counters {
        std::atomic<std::uint64_t> entries{0}, returns{0};
    };
    static constexpr std::uint64_t closed_bit = std::uint64_t{1} << 63;
    class log_guard {
    public:
        explicit log_guard(logger& owner) {
            if (owner.single_threaded_) { entered_ = !owner.shutdown_done_; return; }
            counters_ = &owner.counters();
            sequence = counters_->entries.fetch_add(1, std::memory_order_acquire);
            if (sequence & closed_bit) counters_->entries.fetch_sub(1, std::memory_order_relaxed);
            else entered_ = true;
        }
        ~log_guard() {
            if (!entered_ || !counters_) return;
            // SC order prevents a missed shutdown notification: either shutdown
            // observes this return, or this return observes the closed gate.
            counters_->returns.fetch_add(1, std::memory_order_seq_cst);
            if (counters_->entries.load(std::memory_order_seq_cst) & closed_bit)
                counters_->returns.notify_all();
        }
        explicit operator bool() const noexcept { return entered_; }
        log_guard(const log_guard&) = delete;
        log_guard& operator=(const log_guard&) = delete;
        std::uint64_t sequence = 0;
    private:
        log_counters* counters_ = nullptr;
        bool entered_ = false;
    };
    class call_guard {
    public:
        explicit call_guard(logger& owner) : owner_(&owner) {
            if (owner.single_threaded_) { entered_ = !owner.shutdown_done_; return; }
            const auto value = owner.calls_.fetch_add(1, std::memory_order_acquire);
            if (value & closed_bit) {
                owner.calls_.fetch_sub(1, std::memory_order_release);
                owner.calls_.notify_all();
            } else {
                entered_ = true;
            }
        }
        ~call_guard() {
            if (entered_ && !owner_->single_threaded_) {
                const auto old = owner_->calls_.fetch_sub(1, std::memory_order_release);
                if (old & closed_bit) owner_->calls_.notify_all();
            }
        }
        explicit operator bool() const noexcept { return entered_; }
        call_guard(const call_guard&) = delete;
        call_guard& operator=(const call_guard&) = delete;
    private:
        logger* owner_;
        bool entered_ = false;
    };
    // Transfer the original built-in string to the first sink. Later
    // registrations can reconstruct it from static storage, even if the
    // first sink threw. Custom patterns always keep their owning copy.
    enum class preset : unsigned char { custom, logger, sink };
    static preset classify_pattern(const std::string& pat) noexcept {
        if (pat == detail::logger_pattern) return preset::logger;
        if (pat == detail::sink_pattern) return preset::sink;
        return preset::custom;
    }
    std::string pattern_for_sink() {
        if (preset_ == preset::custom) return pattern_;
        if (!pattern_.empty()) return std::exchange(pattern_, std::string{});
        if (preset_ == preset::logger) return detail::logger_pattern;
        return detail::sink_pattern;
    }
    unsigned configured_metadata() const noexcept {
        return allowed_metadata() & (pattern_ == "{msg}" ? static_cast<unsigned>(required_metadata_)
                                                        : static_cast<unsigned>(sink::all_metadata));
    }
    unsigned allowed_metadata() const noexcept { return allowed_metadata_; }
    void update_metadata() noexcept {
        capture_mask_.store(static_cast<unsigned char>(configured_metadata()), std::memory_order_release);
    }
    bool should_flush(level lv) const noexcept {
        const auto threshold = flush_level_.load(std::memory_order_relaxed);
        return threshold != level::off && lv >= threshold;
    }
    void error() noexcept {
        if (single_threaded_) increment_local(errors_);
        else errors_.fetch_add(1, std::memory_order_relaxed);
    }
    template <bool IdentityFormat = false>
    void submit_message(level lv, const std::source_location& loc, std::string_view message) {
        if (inline_dispatch()) { submit_view(lv, loc, message); return; }
        // On allocation failure the formatting API emits its format string.
        const auto fallback = IdentityFormat ? std::string_view("{}") : message;
        submit(lv, loc, [&](std::string& out) { out.assign(message); }, fallback);
    }
    // Keep the identity format in the caller. The same message route
    // borrows for immediate view sinks and copies for queued/owning sinks.
    template <class... Args>
    void submit_format(level lv, const std::source_location& loc, detail::format_string<Args...> fmt, Args&&... args) {
        if constexpr (detail::plain_string_argument<Args...>) {
            if (detail::format_view<Args...>(fmt) == "{}") {
                submit_message<true>(lv, loc, std::string_view(args)...);
                return;
            }
        }
        submit_format_fields(lv, loc, fmt, std::forward<Args>(args)...);
    }
    template <class... Args>
    void submit_format_fields(level lv, const std::source_location& loc, detail::format_string<Args...> fmt, Args&&... args) {
        const auto text = detail::format_view<Args...>(fmt);
        if constexpr (sizeof...(Args) == 0) {
            if (detail::has_no_braces(text)) { submit_message(lv, loc, text); return; }
        }
        if (inline_dispatch()) {
            if constexpr (detail::plain_string_argument<Args...>) {
                if (submit_string(lv, loc, text, std::string_view(args)...)) return;
            } else if constexpr (detail::bare_field_arguments<Args...>) {
                if (submit_bare(lv, loc, text, args...)) return;
            }
            if constexpr (detail::padded_layout_for<Args...> != detail::padded_layout::none) {
                if (detail::padded_candidate<Args...>(text) && submit_padded_record(lv, loc, text, args...)) return;
            }
            submit_formatted_view(lv, loc, text, [&](auto& buffer) {
#if defined(CHLOG_USE_FMT)
                fmt::format_to(std::back_inserter(buffer), fmt, std::forward<Args>(args)...);
#else
                // Let the backend own its contiguous output. Besides avoiding
                // repeated small appends, this avoids libc++ container-iterator
                // boundary failures when a field fills its 256-byte buffer.
                buffer = std::format(fmt, std::forward<Args>(args)...);
#endif
            });
            return;
        }
        submit(lv, loc, [&](std::string& out) { detail::format_payload_to(out, fmt, std::forward<Args>(args)...); },
               detail::format_view<Args...>(fmt));
    }
    template <class... Args>
    void submit_runtime(level lv, const std::source_location& loc, std::string_view fmt, Args&&... args) {
        if constexpr (detail::plain_string_argument<Args...>) {
            if (fmt == "{}") {
                submit_message<true>(lv, loc, std::string_view(args)...);
                return;
            }
        }
        submit_runtime_fields(lv, loc, fmt, std::forward<Args>(args)...);
    }
    template <class... Args>
    void submit_runtime_fields(level lv, const std::source_location& loc, std::string_view fmt, Args&&... args) {
        if constexpr (sizeof...(Args) == 0) {
            if (detail::has_no_braces(fmt)) { submit_message(lv, loc, fmt); return; }
        }
        if (inline_dispatch()) {
            if constexpr (detail::plain_string_argument<Args...>) {
                if (submit_string(lv, loc, fmt, std::string_view(args)...)) return;
            } else if constexpr (detail::bare_field_arguments<Args...>) {
                if (submit_bare(lv, loc, fmt, args...)) return;
            }
            if constexpr (detail::padded_layout_for<Args...> != detail::padded_layout::none) {
                if (detail::padded_candidate<Args...>(fmt) && submit_padded_record(lv, loc, fmt, args...)) return;
            }
            submit_formatted_view(lv, loc, fmt, [&](auto& buffer) {
#if defined(CHLOG_USE_FMT)
                fmt::vformat_to(std::back_inserter(buffer), fmt::string_view(fmt.data(), fmt.size()), fmt::make_format_args(args...));
#else
                buffer = std::vformat(fmt, std::make_format_args(args...));
#endif
            });
            return;
        }
        submit(lv, loc, [&](std::string& out) { detail::vformat_payload_to(out, fmt, std::forward<Args>(args)...); }, fmt);
    }
    // Keep only routing in the caller. In particular, declining Unicode or a
    // general format must not enter either of the 2 KiB rendering frames.
#if defined(_MSC_VER)
    __forceinline
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((always_inline))
#endif
    bool submit_string(level lv, const std::source_location& loc, std::string_view text, std::string_view value) {
        // One scan selects the ordinary string or padded-string path.
        std::size_t pos = 0;
        // A field at the start or after a one-byte prefix needs no word scan.
        while (pos < 2 && pos < text.size() && text[pos] != '{' && text[pos] != '}') ++pos;
        if (pos == 2) pos += detail::first_brace(text.substr(pos));
        if (text.size() - pos < 2 || text[pos] != '{') return false;
        detail::padded_string_plan plan;
        if (text[pos + 1] == '}') {
            if (!detail::has_no_braces(text.substr(pos + 2))) return false;
            plan.prefix = pos;
            plan.suffix = pos + 2;
            submit_planned_string<false>(lv, loc, text, value, plan);
        } else {
            if (!detail::padding_candidate(value) || !detail::plan_padded_field(text, value, pos, plan)) return false;
            submit_planned_string<true>(lv, loc, text, value, plan);
        }
        return true;
    }
    template <bool Padded>
    // Separate instantiations keep ordinary strings free of padding branches.
    // Outlining this part also keeps its buffer out of the rejection path.
#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void submit_planned_string(level lv, const std::source_location& loc, std::string_view text,
                               std::string_view value, const detail::padded_string_plan& plan) {
        log_guard active(*this);
        if (!active) return;
        detail::text_buffer buffer;
        bool rendered = false;
        try {
            if constexpr (Padded) detail::emit_padded_string(buffer, text, value, plan);
            else {
                buffer.append(text.data(), plan.prefix);
                if (!value.empty()) buffer.append(value.data(), value.size());
                buffer.append(text.data() + plan.suffix, text.size() - plan.suffix);
            }
            rendered = true;
        }
        catch (...) { error(); }
        dispatch_view(lv, loc, rendered ? buffer.view() : text, active.sequence);
    }
    // Renders the accepted subset straight into a stack buffer: no owning string
    // and no library formatting call. Returns false when the text is outside the
    // subset, having written nothing and taken no per-record bookkeeping, so the
    // caller can hand the record to the general formatter instead.
    template <class... Args>
    bool submit_bare(level lv, const std::source_location& loc, std::string_view text, const Args&... args) {
        constexpr auto max_runs = (std::min)(sizeof...(Args), detail::bare_max_fields) + 1;
        detail::bare_run runs[max_runs];
        // A terminal integer field has just one literal span. Validate it
        // before taking the log guard, including for runtime format strings.
        constexpr bool strings = sizeof...(Args) > 1 && (detail::plain_string_argument<Args> && ...);
        bool hexadecimal = false;
        if constexpr (detail::one_integer_field<Args...>) {
            if (text.size() <= 32 && (text.ends_with("{}") || text.ends_with("{:x}"))) {
                hexadecimal = text[text.size() - 2] == 'x';
                const auto prefix = text.size() - (hexadecimal ? 4 : 2);
                if (!detail::has_no_braces(text.substr(0, prefix))) return false;
                runs[0] = {0, static_cast<std::uint32_t>(prefix)};
                runs[1] = {static_cast<std::uint32_t>(text.size()), 0};
            } else if (!detail::plan_bare_arguments<1>(text, runs)) return false;
        } else if (!detail::plan_bare_arguments<sizeof...(Args), strings>(text, runs)) return false;
        if (!detail::bare_arguments_valid(args...)) return false;
        log_guard active(*this);
        if (!active) return true;
        if constexpr (detail::one_integer_field<Args...>) {
            if (text.size() <= 32) {
                char storage[96];
                const auto message = hexadecimal
                    ? detail::short_integer_message<16>(storage, text, runs, args...)
                    : detail::short_integer_message(storage, text, runs, args...);
                dispatch_view(lv, loc, message, active.sequence);
                return true;
            }
        }
        detail::text_buffer buffer;
        constexpr bool mixed = !strings && detail::measure_mixed_fields<Args...> &&
            (0 + ... + int(detail::plain_string_argument<Args>)) >= 2 &&
            ((detail::plain_string_argument<Args> || std::is_integral_v<Args>) && ...);
        if constexpr (mixed) {
            const auto bytes = []<class T>(const T& arg) -> std::size_t {
                if constexpr (detail::plain_string_argument<T>) return arg.size();
                else return 0;
            };
            // The first integer can request 64 bytes. Later fields require
            // digits10 + 2, one character or at most five bytes for a bool.
            constexpr auto capacity = detail::text_buffer::inline_capacity;
            constexpr std::size_t reserve = 64 + (0 + ... + (detail::plain_string_argument<Args> ? 0 :
                (std::max)(5, std::numeric_limits<Args>::digits10 + 2)));
            static_assert(reserve <= capacity);
            // The OR bounds each span individually before summing, so even
            // oversized views cannot wrap the sum into the inline range.
            // The format bounds all literals. At most eight fields fit the plan.
            if ((text.size() | ... | bytes(args)) < capacity &&
                (text.size() + ... + bytes(args)) <= capacity - reserve) {
                const auto field = []<class T>(const T& arg) -> decltype(auto) {
                    if constexpr (detail::plain_string_argument<T>) return std::string_view(arg);
                    else return arg;
                };
                auto* storage = buffer.reserve_tail(capacity);
                detail::bare_cursor writer{storage};
                detail::emit_bare_fields(writer, text.data(), runs, field(args)...);
                buffer.commit_tail(static_cast<std::size_t>(writer.next - storage));
                dispatch_view(lv, loc, buffer.view(), active.sequence);
                return true;
            }
        }
        bool rendered = false;
        try {
            if constexpr (mixed) {
                // The upper bound did not fit. Reserve the exact length once.
                detail::emit_string_fields(buffer, text, runs, detail::measured_field<Args>{}.get(args)...);
            } else if constexpr (strings) {
                detail::emit_string_fields(buffer, text, runs, std::string_view(args)...);
            } else detail::emit_bare_fields(buffer, text.data(), runs, args...);
            rendered = true;
        } catch (...) {
            // Same contract as a failing formatter: count the error and deliver
            // the unformatted text.
            error();
        }
        // Keep error delivery outside the handler and share the dispatch site
        // with successful buffer rendering.
        dispatch_view(lv, loc, rendered ? buffer.view() : text, active.sequence);
        return true;
    }
    // True when the record can go straight from the caller into view sinks:
    // no queue and no running sink pool. A configured-but-idle pool does not
    // block the inline path, so a single-destination logger formats directly
    // into the sink's buffer instead of materializing a payload string. The
    // decision only ever flips to false (a non-view sink appears, or the pool
    // starts), so a relaxed load keeps this branch out of the memory-ordering
    // critical path.
    bool inline_dispatch() const noexcept {
        return inline_ok_.load(std::memory_order_relaxed);
    }
    template <class... Args>
    bool submit_padded_record(level lv, const std::source_location& loc, std::string_view text, const Args&... args) {
        detail::padded_record record;
        if (!record.parse(text, args...)) return false;
        // Borrow the existing out-of-line stack buffer for medium records.
        // Small records and oversized allocations need only a short frame.
        char local[192];
        constexpr auto capacity = detail::text_buffer::inline_capacity;
        if (record.value.size() <= capacity) {
            const auto size = record.size();
            if (size > sizeof(local) && size <= capacity) {
                submit_planned_string<true>(lv, loc, record.literals(), record.value, record.plan);
                return true;
            }
        }
        log_guard active(*this);
        if (!active) return true;
        // Extra headroom could push a reusable fmt block over the limit.
#if defined(CHLOG_USE_FMT)
        fmt::basic_memory_buffer<char, 1, detail::buffer_allocator<char>> large;
#else
        std::unique_ptr<char[]> large;
#endif
        auto message = text;
        try {
            const auto size = record.size();
            char* data = local;
            if (size > sizeof(local)) {
#if defined(CHLOG_USE_FMT)
                large.resize(size);
                data = large.data();
#else
                large.reset(new char[size]);
                data = large.get();
#endif
            }
            detail::write_padded_string(data, record.literals(), record.value, record.plan);
            message = {data, size};
        } catch (...) { error(); }
        dispatch_view(lv, loc, message, active.sequence);
        return true;
    }
    template <class Format>
    void submit_formatted_view(level lv, const std::source_location& loc, std::string_view fallback, Format format) {
        log_guard active(*this);
        if (!active) return;
#if defined(CHLOG_USE_FMT)
        fmt::basic_memory_buffer<char, 250, detail::buffer_allocator<char>> buffer;
#else
        std::string buffer;
#endif
        std::string_view message = fallback;
        try { format(buffer); message = {buffer.data(), buffer.size()}; }
        catch (...) { error(); }
        dispatch_view(lv, loc, message, active.sequence);
    }
    void submit_view(level lv, const std::source_location& loc, std::string_view message) {
        log_guard active(*this);
        if (active) dispatch_view(lv, loc, message, active.sequence);
    }
    void dispatch_view(level lv, const std::source_location& loc, std::string_view message, std::uint64_t sequence) {
        log_event_view e;
        const auto capture = capture_mask_.load(std::memory_order_acquire);
        if (capture & sink::timestamp) e.ts = detail::wall_now();
        if (capture & sink::thread_id) e.tid = std::this_thread::get_id();
        if (capture & sink::logger_name) e.name = name_;
        if (capture & sink::source_location) e.loc = loc;
        e.lvl = lv;
        e.payload = message;
        e.seq = single_threaded_ ? increment_local(counters().entries) : sequence;
        if (single_threaded_) {
            write_to(current_sinks(), e);
            increment_local(counters().returns);
        } else if (auto current = current_sinks()) {
            write_to(current, e);
        }
        if (should_flush(lv)) flush_sinks();
    }
    template <class Format>
    void submit(level lv, const std::source_location& loc, Format format, std::string_view fallback) {
        log_guard active(*this);
        if (!active) return;
        const auto capture = capture_mask_.load(std::memory_order_acquire);
        if (async_) {
            // Construct the compact queue record directly. In particular, short
            // payloads need no intermediate owning event / small-string move.
            detail::queued_event queued;
            if (capture & sink::timestamp) queued.ts = detail::wall_now();
            if (capture & sink::thread_id) queued.tid = std::this_thread::get_id();
            if (capture & sink::source_location) queued.loc = loc;
            queued.capture_name = (capture & sink::logger_name) != 0;
            queued.lvl = lv;
            queued.seq = active.sequence;
            try { format(queued.payload); }
            catch (...) { error(); queued.payload = fallback; }
            const bool urgent = lv >= level::warn && lv <= level::critical;
            const int weight = urgent ? 3 : 0;
            const bool accepted = !async_->config.drop_when_full || lv >= level::warn
                ? async_->queue.push_blocking(std::move(queued), weight)
                : async_->queue.try_push(std::move(queued), weight);
            if (!accepted) async_->dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        log_event e;
        if (capture & sink::timestamp) e.ts = detail::wall_now();
        if (capture & sink::thread_id) e.tid = std::this_thread::get_id();
        if (capture & sink::logger_name) e.name = name_;
        if (capture & sink::source_location) e.loc = loc;
        e.lvl = lv;
        try { format(e.payload); }
        catch (...) { error(); e.payload = fallback; }
        if (single_threaded_) {
            e.seq = increment_local(counters().entries);
            write_to(current_sinks(), e);
            increment_local(counters().returns);
            if (should_flush(lv)) flush_sinks();
            return;
        }
        e.seq = active.sequence;
        auto current = current_sinks();
        if (auto* pool = current_parallel(); pool && current && !current.empty()) {
            // Each event owns its strings once; all per-sink tasks share it.
            submit_parallel(*pool, current, lv, std::move(e));
            return;
        }
        if (current) write_to(current, e);
        if (should_flush(lv)) flush_sinks();
    }
    // Publishes one task per sink into the bounded pool ring. The job's remaining
    // count is set before the first task becomes visible, and a task that cannot
    // be accepted (pool stopped) still consumes its reference, so the job is
    // released exactly once.
    void submit_parallel(parallel_state& pool, const sink_snapshot& current, level lv, log_event&& e) {
        auto* job = pool.jobs.acquire();
        job->event = std::move(e);
        job->flush_event = should_flush(lv);
        job->remaining.store(current.size(), std::memory_order_relaxed);
        // Deliberately uninitialized: every entry handed to push_tasks() below
        // has been written, and zero-filling 64 tasks per record is pure work.
        std::array<detail::sink_task, detail::sink_batch_max> batch;
        std::size_t n = 0;
        bool stopped = false;
        for (auto& output : current) {
            if (stopped) {
                finish_job(pool, *job);
                continue;
            }
            batch[n++] = {job, output.get()};
            if (n == batch.size()) {
                stopped = !push_tasks(pool, batch.data(), n);
                n = 0;
            }
        }
        if (n) push_tasks(pool, batch.data(), n);
    }
    // Returns false when the queue was stopping, in which case the rejected
    // tasks have already been accounted for.
    bool push_tasks(parallel_state& pool, const detail::sink_task* tasks, std::size_t count) {
        const auto pushed = pool.tasks->push_batch(tasks, count);
        for (std::size_t i = pushed; i < count; ++i) finish_job(pool, *tasks[i].job);
        return pushed == count;
    }
    void finish_job(parallel_state& pool, detail::parallel_job& job, std::size_t count = 1) noexcept {
        if (job.remaining.fetch_sub(count, std::memory_order_acq_rel) == count) {
            if (job.flush_event) flushed_.fetch_add(1, std::memory_order_relaxed);
            pool.jobs.retire(&job); // Recycle for the next record.
        }
    }
    void start_parallel(std::size_t sinks) {
        const auto threads = pool_size_ ? pool_size_ : sinks;
        auto pool = std::make_unique<parallel_state>(pool_capacity_);
        pool->workers.reserve(threads);
        try {
            for (std::size_t i = 0; i < threads; ++i)
                pool->workers.emplace_back([this, state = pool.get()] { parallel_worker(*state); });
        } catch (...) {
            // Keep the logger synchronous and allow a later registration to retry.
            stop_parallel(*pool);
            throw;
        }
        parallel_ = std::move(pool);
        inline_ok_.store(false, std::memory_order_relaxed);
        parallel_ready_.store(true, std::memory_order_release);
    }
    static void stop_parallel(parallel_state& pool) noexcept {
        pool.stop.store(true, std::memory_order_release);
        pool.tasks->stop();
        for (auto& worker : pool.workers) if (worker.joinable()) worker.join();
        decltype(pool.workers){}.swap(pool.workers);
        pool.tasks->release_drained_storage();
        pool.jobs.release_storage();
    }
    // Waits for every record accepted before the call: the queue must be empty
    // and no worker may still hold a drained batch. Producers running
    // concurrently are not blocked, so a record submitted during the barrier
    // may still be in flight; sink implementations shared with logging threads
    // must be thread-safe, which add_sink() already arranges for built-in
    // sinks.
    void wait_parallel_idle() {
        if (auto* pool = current_parallel()) pool->tasks->wait_idle();
    }
    void parallel_worker(parallel_state& pool) {
        std::array<detail::sink_task, detail::sink_batch_max> batch{};
        std::size_t completed = 0;
        for (;;) {
            const auto n = pool.tasks->pop_batch(batch.data(), batch.size(), completed);
            completed = 0;
            if (n == 0) {
                if (pool.stop.load(std::memory_order_acquire)) break;
                continue;
            }
            // Adjacent tasks share one record. Return their references in
            // one operation, even when another worker handles the other half.
            for (std::size_t i = 0; i < n;) {
                auto* job = batch[i].job;
                const auto first = i;
                do {
                    auto& output = *batch[i++].output;
                    write_one(output, job->event);
                    if (job->flush_event) flush_one(output);
                } while (i < n && batch[i].job == job);
                finish_job(pool, *job, i - first);
            }
            completed = n;
        }
    }
    template <class Event>
    void write_one(sink& output, const Event& e) noexcept {
        try {
            const auto threshold = output.level_threshold();
            if (threshold != level::off && e.lvl >= threshold) {
                if constexpr (std::is_same_v<Event, log_event_view>) output.log_view(e);
                else output.log(e);
            }
        } catch (...) { error(); }
    }
    template <class Outputs, class Event>
    void write_to(const Outputs& outputs, const Event& e) noexcept {
        for (auto& output : outputs) write_one(*output, e);
    }
    void flush_one(sink& output) noexcept {
        try { output.flush(); } catch (...) { error(); }
    }
    void flush_sinks() noexcept {
        if (single_threaded_) {
            for (auto& output : current_sinks()) flush_one(*output);
            increment_local(flushed_);
        } else {
            if (auto current = current_sinks())
                for (auto& output : current) flush_one(*output);
            flushed_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    static bool reached(std::size_t done, std::size_t target) noexcept {
        return static_cast<std::intptr_t>(done - target) >= 0;
    }
    std::chrono::steady_clock::time_point flush_deadline(std::chrono::steady_clock::time_point now) const noexcept {
        using clock_type = std::chrono::steady_clock;
        const auto maximum = (clock_type::duration::max)();
        if (async_->config.flush_every >= std::chrono::duration_cast<std::chrono::milliseconds>(maximum))
            return (clock_type::time_point::max)();
        const auto delta = std::chrono::duration_cast<clock_type::duration>(async_->config.flush_every);
        if (now.time_since_epoch() > maximum - delta) return (clock_type::time_point::max)();
        return now + delta;
    }
    void worker_loop() {
        log_event e;
        const bool periodic = async_->config.flush_every.count() > 0;
        auto next_flush = periodic ? flush_deadline(std::chrono::steady_clock::now())
                                   : std::chrono::steady_clock::time_point{};
        // After an idle wait, deliver the first record without chasing
        // a burst of arriving producers. Resume full batches immediately.
        const auto batch_max = async_->config.batch_max;
        auto limit = batch_max;
        for (;;) {
            const auto n = async_->queue.pop_batch(async_->batch, limit);
            limit = batch_max;
            if (n) {
                if (auto current = current_sinks()) {
                    if (views_only_.load(std::memory_order_acquire)) {
                        for (const auto& queued : async_->batch) {
                            const log_event_view view{queued.ts, queued.lvl, queued.tid,
                                queued.capture_name ? std::string_view(name_) : std::string_view{},
                                queued.payload, queued.seq, queued.loc};
                            write_to(current, view);
                            if (should_flush(view.lvl)) {
                                for (auto& output : current) flush_one(*output);
                                flushed_.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    } else {
                        for (auto& queued : async_->batch) {
                            e.ts = queued.ts;
                            e.tid = queued.tid;
                            e.lvl = queued.lvl;
                            e.loc = queued.loc;
                            e.seq = queued.seq;
                            e.payload = std::move(queued.payload);
                            if (queued.capture_name) {
                                if (e.name.empty()) e.name = name_;
                            } else e.name.clear();
                            write_to(current, e);
                            if (should_flush(e.lvl)) {
                                for (auto& output : current) flush_one(*output);
                                flushed_.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                async_->batch.clear(); // Release payloads before sleeping; reuse only the vector storage.
                std::string{}.swap(e.payload);
                const auto heads = async_->queue.heads();
                async_->completed_hi.store(heads.hi, std::memory_order_release);
                async_->completed_lo.store(heads.lo, std::memory_order_release);
                // Only this thread completes records. The sum advances on
                // every batch and also serves as the flush wait epoch.
                async_->dequeued.store(heads.hi + heads.lo, std::memory_order_release);
                async_->dequeued.notify_all();
            } else if (async_->stop.load(std::memory_order_acquire)) {
                // Shutdown sets this only after every in-flight producer has left.
                if (async_->queue.size_relaxed() == 0) break;
            }
            auto wait = std::chrono::milliseconds(1000);
            if (periodic) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= next_flush) {
                    flush_sinks();
                    next_flush = flush_deadline(now);
                }
                // Clamp in the native clock duration before rounding to avoid
                // overflow for saturated deadlines or very large intervals.
                if (!n) wait = (std::max)(std::chrono::milliseconds(1),
                    std::chrono::ceil<std::chrono::milliseconds>(
                        (std::min)(next_flush - now, std::chrono::steady_clock::duration(std::chrono::seconds(1)))));
            }
            if (!n) {
                async_->queue.wait_for_data(wait);
                limit = 1;
            }
        }
    }

    // Async buffers and parallel scheduling exist only in the modes using them.
    // Keep the producer tail separate from consumer writes. The batch
    // can share a 128-byte line with the FIFO head, both owned by the worker.
    struct alignas(128) async_state {
        explicit async_state(logger_config::async_cfg settings) : config(settings),
            queue(settings.queue_capacity, settings.weighted_queue) {
            config.batch_max = std::clamp<std::size_t>(config.batch_max, 1, queue.capacity());
            batch.reserve(config.batch_max);
        }
        logger_config::async_cfg config;
        dual_queue<detail::queued_event> queue;
        alignas(64) std::vector<detail::queued_event> batch;
        std::thread worker;
        std::atomic<bool> stop{false};
        std::atomic<std::size_t> completed_hi{0}, completed_lo{0}, dequeued{0};
        alignas(64) std::atomic<std::size_t> dropped{0};
        // Producer admission must not invalidate the consumer's dispatch state.
        alignas(64) log_counters counters;
    };
    struct parallel_state {
        explicit parallel_state(std::size_t pending) : tasks(std::make_unique<detail::task_queue>(pending)) {}
        // Keep the queue's synchronization state separate from the job pool.
        std::unique_ptr<detail::task_queue> tasks;
        std::vector<std::thread> workers;
        std::atomic<bool> stop{false};
        detail::job_pool jobs;
    };
    log_counters& counters() const noexcept {
        return async_ ? async_->counters : inline_counters_;
    }
    parallel_state* current_parallel() const noexcept {
        // The owner is written once and stays alive through shutdown.
        return parallel_ready_.load(std::memory_order_acquire) ? parallel_.get() : nullptr;
    }
    // Single-thread mode uses plain loads/stores, sharing storage with MT counters.
    static std::uint64_t increment_local(std::atomic<std::uint64_t>& value) noexcept {
        const auto old = value.load(std::memory_order_relaxed);
        value.store(old + 1, std::memory_order_relaxed);
        return old;
    }

    std::string name_, pattern_;
    sink_node first_sink_{nullptr, 1};
    std::atomic<sink_node*> sinks_tail_{nullptr};
    std::unique_ptr<async_state> async_;
    std::unique_ptr<parallel_state> parallel_;
    std::atomic<std::uint64_t> calls_{0};
    mutable log_counters inline_counters_;
    std::atomic<std::uint64_t> flushed_{0}, errors_{0};
    std::atomic<level> level_, flush_level_;
    std::atomic<unsigned char> capture_mask_{0};
    const unsigned char allowed_metadata_;
    unsigned char required_metadata_ = 0;
    preset preset_ = preset::custom;
    const std::size_t pool_size_; // 0 => pool size follows the sink count
    const std::size_t pool_capacity_; // 0 disables the pool
    const bool single_threaded_;
    std::atomic<bool> parallel_ready_{false};
    std::atomic<bool> views_only_{true};
    std::atomic<bool> inline_ok_{true};
    detail::compact_mutex sinks_mu_, shutdown_mu_;
    bool shutdown_done_ = false;

};

// Convenience macros for capturing source_location without changing call-sites.
#define CHLOG_TRACE(lg, ...) (lg).log_at(::chlog::level::trace, std::source_location::current(), __VA_ARGS__)
#define CHLOG_DEBUG(lg, ...) (lg).log_at(::chlog::level::debug, std::source_location::current(), __VA_ARGS__)
#define CHLOG_INFO(lg, ...)  (lg).log_at(::chlog::level::info, std::source_location::current(), __VA_ARGS__)
#define CHLOG_WARN(lg, ...)  (lg).log_at(::chlog::level::warn, std::source_location::current(), __VA_ARGS__)
#define CHLOG_ERROR(lg, ...) (lg).log_at(::chlog::level::error, std::source_location::current(), __VA_ARGS__)
#define CHLOG_CRIT(lg, ...)  (lg).log_at(::chlog::level::critical, std::source_location::current(), __VA_ARGS__)

} // namespace chlog

#if defined(_MSC_VER)
    #pragma warning(pop)
#endif
