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

// 2026-12-26T00:14:35.997323Z to nanoseconds since 1970.
inline bool parse_rfc3339(std::string_view t, std::int64_t& out) {
    if (t.size() < 20 || t[4] != '-' || t[7] != '-' || t[10] != 'T' || t[13] != ':' || t[16] != ':' ||
        t.back() != 'Z')
        return false;
    std::int64_t part[6]{};
    constexpr int at[6] = {0, 5, 8, 11, 14, 17};
    constexpr int size[6] = {4, 2, 2, 2, 2, 2};
    for (int i = 0; i < 6; ++i)
        if (t[static_cast<std::size_t>(at[i])] == '-' ||
            !parse_integer(t.substr(static_cast<std::size_t>(at[i]), static_cast<std::size_t>(size[i])), part[i]))
            return false;
    std::int64_t nanos = 0;
    if (t[19] == '.') {
        const std::string_view fraction = t.substr(20, t.size() - 21);
        if (fraction.empty() || fraction.size() > 9 || fraction[0] == '-' || !parse_integer(fraction, nanos))
            return false;
        for (std::size_t i = fraction.size(); i < 9; ++i) nanos *= 10;
    } else if (t.size() != 20) {
        return false;
    }
    const std::chrono::year_month_day day{std::chrono::year{static_cast<int>(part[0])},
                                          std::chrono::month{static_cast<unsigned>(part[1])},
                                          std::chrono::day{static_cast<unsigned>(part[2])}};
    if (!day.ok() || part[3] > 23 || part[4] > 59 || part[5] > 60) return false;
    const std::int64_t days = std::chrono::sys_days{day}.time_since_epoch().count();
    out = (((days * 24 + part[3]) * 60 + part[4]) * 60 + part[5]) * 1'000'000'000 + nanos;
    return true;
}

namespace detail {
consteval std::array<std::array<std::uint32_t, 256>, 8> crc_tables() {
    std::array<std::array<std::uint32_t, 256>, 8> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1U) ? 0xEDB88320U ^ (c >> 1) : c >> 1;
        t[0][i] = c;
    }
    for (std::size_t s = 1; s < 8; ++s)
        for (std::size_t i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 255U];
    return t;
}
inline constexpr auto crc_table = crc_tables();
}  // namespace detail

inline std::uint32_t crc32(const void* data, std::size_t size, std::uint32_t before = 0) {
    const auto* p = static_cast<const unsigned char*>(data);
    const auto& t = detail::crc_table;
    std::uint32_t c = ~before;
    for (; size >= 8; size -= 8, p += 8) {
        std::uint32_t a, b;
        std::memcpy(&a, p, 4);
        std::memcpy(&b, p + 4, 4);
        a ^= c;
        c = t[7][a & 255U] ^ t[6][(a >> 8) & 255U] ^ t[5][(a >> 16) & 255U] ^ t[4][a >> 24] ^
            t[3][b & 255U] ^ t[2][(b >> 8) & 255U] ^ t[1][(b >> 16) & 255U] ^ t[0][b >> 24];
    }
    for (; size > 0; --size, ++p) c = t[0][(c ^ *p) & 255U] ^ (c >> 8);
    return ~c;
}
inline std::uint32_t crc32(std::string_view text) { return crc32(text.data(), text.size()); }

}  // namespace feed
