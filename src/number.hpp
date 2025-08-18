// Exact decimals, times and the CRC32 that both the file format and Kraken use.
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>

namespace feed {

inline constexpr std::int64_t unit = 100'000'000;  // prices and sizes count units of 1e-8

struct Decimal {
    std::int64_t value;      // in units of 1e-8
    std::uint8_t decimals;   // digits written after the point, needed for Kraken's checksum
};

// Plain non-negative decimal text with at most eight decimals. No signs, exponents or rounding.
inline bool parse_decimal(std::string_view text, Decimal& out) {
    std::int64_t value = 0;
    int decimals = -1;
    if (text.empty() || text.front() == '.' || text.back() == '.') return false;
    for (const char c : text) {
        if (c == '.') {
            if (decimals >= 0) return false;
            decimals = 0;
            continue;
        }
        if (c < '0' || c > '9') return false;
        if (decimals >= 0 && ++decimals > 8) return false;
        if (value > (std::numeric_limits<std::int64_t>::max() - 9) / 10) return false;
        value = value * 10 + (c - '0');
    }
    if (decimals < 0) decimals = 0;
    for (int i = decimals; i < 8; ++i) {
        if (value > std::numeric_limits<std::int64_t>::max() / 10) return false;
        value *= 10;
    }
    out = {value, static_cast<std::uint8_t>(decimals)};
    return true;
}

inline bool parse_integer(std::string_view text, std::int64_t& out) {
    const bool negative = !text.empty() && text.front() == '-';
    if (negative) text.remove_prefix(1);
    if (text.empty() || text.size() > 19) return false;
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return false;
    out = negative ? -static_cast<std::int64_t>(value) : static_cast<std::int64_t>(value);
    return true;
}

}  // namespace feed
