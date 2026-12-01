#pragma once
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace me {
// Query input is untrusted text, including partially typed numbers. Parse it
// without exceptions, locale-dependent conversion, or out-of-range casts.
inline std::optional<uint64_t> queryUnsigned(std::string_view text) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

inline std::optional<uint64_t> querySize(std::string_view text) {
    size_t end = 0;
    bool dot = false, digit = false;
    long double value = 0, fraction = 0.1L;
    while (end < text.size()) {
        const char ch = text[end];
        if (ch == '.' && !dot) { dot = true; ++end; continue; }
        if (ch < '0' || ch > '9') break;
        digit = true;
        if (dot) { value += (ch - '0') * fraction; fraction /= 10; }
        else value = value * 10 + (ch - '0');
        ++end;
    }
    if (!digit) return std::nullopt;
    auto unit = text.substr(end);
    uint64_t multiplier = 1;
    if (!unit.empty()) {
        const char first = unit.front() >= 'A' && unit.front() <= 'Z' ? unit.front() + ('a' - 'A') : unit.front();
        if (unit.size() > 2 || (unit.size() == 2 && unit[1] != 'b' && unit[1] != 'B')) return std::nullopt;
        switch (first) {
            case 'b': if (unit.size() != 1) return std::nullopt; break;
            case 'k': multiplier = 1ULL << 10; break;
            case 'm': multiplier = 1ULL << 20; break;
            case 'g': multiplier = 1ULL << 30; break;
            case 't': multiplier = 1ULL << 40; break;
            default: return std::nullopt;
        }
    }
    // Keep integer input exact even where long double has only 53 bits.
    if (!dot) {
        auto integer = queryUnsigned(text.substr(0, end));
        if (!integer || *integer > std::numeric_limits<uint64_t>::max() / multiplier) return std::nullopt;
        return *integer * multiplier;
    }
    value *= multiplier;
    if (!std::isfinite(value) || value < 0 || value >= std::ldexp(1.0L, 64)) return std::nullopt;
    return static_cast<uint64_t>(value);
}
} // namespace me
