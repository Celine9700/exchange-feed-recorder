// One venue's displayed orders, summed by price.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "number.hpp"

namespace feed {

struct Level {
    std::int64_t price;
    std::int64_t size;
    std::uint8_t price_decimals;
    std::uint8_t size_decimals;
};

template <class Order> class MapSide {
public:
    void set(const Level& level) {
        if (level.size == 0) levels_.erase(level.price);
        else levels_[level.price] = level;
    }
    void truncate(std::size_t depth) {
        while (levels_.size() > depth) levels_.erase(std::prev(levels_.end()));
    }
    void clear() { levels_.clear(); }
    bool empty() const { return levels_.empty(); }
    std::size_t size() const { return levels_.size(); }
    const Level& best() const { return levels_.begin()->second; }
    // Best price first. Stops when f returns false.
    template <class F> void each(F&& f) const {
        for (const auto& [price, level] : levels_)
            if (!f(level)) return;
    }

private:
    std::map<std::int64_t, Level, Order> levels_;
};

class Book {
public:
    using Bids = MapSide<std::greater<>>;
    using Asks = MapSide<std::less<>>;
    Bids bids;
    Asks asks;

    void clear() {
        bids.clear();
        asks.clear();
    }
    bool crossed() const { return !bids.empty() && !asks.empty() && bids.best().price >= asks.best().price; }

    // Covers every price and size on both sides, best first.
    std::uint64_t hash() const {
        std::uint64_t h = 0x9E3779B97F4A7C15ULL;
        const auto mix = [&h](std::uint64_t x) {
            h = (h ^ x) * 0xFF51AFD7ED558CCDULL;
            h ^= h >> 32;
        };
        const auto add = [&mix](const Level& l) {
            mix(static_cast<std::uint64_t>(l.price));
            mix(static_cast<std::uint64_t>(l.size));
            return true;
        };
        bids.each(add);
        mix(0xB1D5A5C5ULL);
        asks.each(add);
        return h;
    }

    // Kraken's checksum: the ten best asks, then the ten best bids, each number written as the
    // venue wrote it, without its point and without leading zeros.
    std::uint32_t kraken_checksum() const {
        char text[20 * 40];
        std::size_t used = 0;
        const auto digits = [&](std::int64_t value, int decimals) {
            for (int i = decimals; i < 8; ++i) value /= 10;
            char reversed[20];
            int n = 0;
            for (; value > 0; value /= 10) reversed[n++] = static_cast<char>('0' + value % 10);
            while (n > 0) text[used++] = reversed[--n];
        };
        int left = 0;
        const auto add = [&](const Level& l) {
            digits(l.price, l.price_decimals);
            digits(l.size, l.size_decimals);
            return --left > 0;
        };
        left = 10;
        asks.each(add);
        left = 10;
        bids.each(add);
        return crc32(text, used);
    }
};

}  // namespace feed
