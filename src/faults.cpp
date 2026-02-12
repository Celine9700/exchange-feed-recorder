#include "faults.hpp"

#include <chrono>
#include <cstdio>
#include <deque>
#include <format>
#include <random>

namespace feed {
namespace {

std::string number(std::int64_t value, int decimals) {
    std::string text = std::to_string(value / unit);
    if (decimals == 0) return text;
    char fraction[16];
    std::snprintf(fraction, sizeof fraction, "%08lld", static_cast<long long>(value % unit));
    return text + "." + std::string(fraction, static_cast<std::size_t>(decimals));
}

template <class Side> std::string side_text(const Side& side, Venue venue) {
    std::string out = "[";
    side.each([&](const Level& l) {
        if (out.size() > 1) out += ',';
        const std::string price = number(l.price, l.price_decimals), size = number(l.size, l.size_decimals);
        if (venue == Venue::kraken) out += "{\"price\":" + price + ",\"qty\":" + size + "}";
        else if (venue == Venue::okx) out += "[\"" + price + "\",\"" + size + "\",\"0\",\"1\"]";
        else out += "[\"" + price + "\",\"" + size + "\"]";
        return true;
    });
    return out + "]";
}

}  // namespace

std::string snapshot_text(const Engine& engine, Venue venue, std::int64_t venue_ns) {
    const VenueState& s = engine.venue(static_cast<int>(venue));
    const std::string bids = side_text(s.book.bids, venue), asks = side_text(s.book.asks, venue);
    if (venue == Venue::binance) return "{\"lastUpdateId\":" + std::to_string(s.sequence) + ",\"bids\":" + bids + ",\"asks\":" + asks + "}";
    if (venue == Venue::okx)
        return R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":"snapshot","data":[{"asks":)" + asks + ",\"bids\":" + bids +
               ",\"ts\":\"" + std::to_string(venue_ns / 1'000'000) + "\",\"seqId\":" + std::to_string(s.sequence) + ",\"prevSeqId\":-1}]}";
    const std::chrono::sys_time<std::chrono::microseconds> time{std::chrono::microseconds(venue_ns / 1000)};
    return R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USDT","bids":)" + bids + ",\"asks\":" + asks +
           ",\"checksum\":" + std::to_string(s.sequence) + ",\"timestamp\":\"" + std::format("{:%FT%T}Z", time) + "\"}]}";
}

}  // namespace feed
