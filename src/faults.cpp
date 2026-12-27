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

std::vector<Level> first_levels(const Book& book, std::size_t depth) {
    std::vector<Level> out;
    const auto take = [&](const auto& side) {
        std::size_t left = depth;
        side.each([&](const Level& l) {
            out.push_back(l);
            return --left > 0;
        });
    };
    take(book.bids);
    take(book.asks);
    return out;
}

bool same(const std::vector<Level>& a, const std::vector<Level>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].price != b[i].price || a[i].size != b[i].size) return false;
    return true;
}

bool is_depth(const Recorded& r, Venue venue) {
    return r.h.venue == venue && r.h.type == RecordType::message && r.h.kind == static_cast<std::uint8_t>(MessageKind::depth);
}

}  // namespace

const char* fault_name(Fault f) {
    constexpr const char* names[] = {"none", "duplicate", "reorder", "drop", "delay", "corrupt", "truncate", "reconnect", "ring_loss"};
    return names[static_cast<std::size_t>(f)];
}

std::string snapshot_text(const Engine& engine, Venue venue, std::int64_t venue_ns) {
    const VenueState& s = engine.venue(static_cast<int>(venue));
    const std::string bids = side_text(s.book.bids, venue), asks = side_text(s.book.asks, venue);
    if (venue == Venue::binance) return "{\"lastUpdateId\":" + std::to_string(s.sequence) + ",\"bids\":" + bids + ",\"asks\":" + asks + "}";
    if (venue == Venue::okx)
        return R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":"snapshot","data":[{"asks":)" + asks + ",\"bids\":" + bids +
               ",\"ts\":\"" + std::to_string(venue_ns / 1'000'000) + "\",\"checksum\":0,\"seqId\":" + std::to_string(s.sequence) + ",\"prevSeqId\":-1}]}";
    const std::chrono::sys_time<std::chrono::microseconds> time{std::chrono::microseconds(venue_ns / 1000)};
    return R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USDT","bids":)" + bids + ",\"asks\":" + asks +
           ",\"checksum\":" + std::to_string(s.sequence) + ",\"timestamp\":\"" + std::format("{:%FT%T}Z", time) + "\"}]}";
}

FaultResult run_faults(const std::vector<Recorded>& records, Venue venue, Fault fault, std::uint64_t every, std::uint64_t seed,
                       std::int64_t answer_ns) {
    constexpr std::int64_t delay_ns = 500'000'000;
    const int v = static_cast<int>(venue);
    Engine clean, damaged;
    FaultResult result;
    std::mt19937_64 random(seed);
    std::deque<Recorded> late;          // held back by a delay or a reorder
    std::int64_t answer_at = 0;         // when the asked-for snapshot arrives, 0 when none is on its way
    std::uint64_t next = every / 2 + random() % every, seen = 0;

    const auto give = [&](Header h, std::string_view payload, bool fault_made) {
        if (fault_made) h.flags |= injected;
        damaged.process(h, payload);
    };
    for (const Recorded& r : records) {
        Header h = r.h;
        clean.process(h, r.payload);
        if (h.venue != venue) continue;
        while (fault == Fault::delay && !late.empty() && late.front().h.mono_ns + delay_ns <= h.mono_ns) {
            Header old = late.front().h;
            old.mono_ns = h.mono_ns;
            give(old, late.front().payload, true);
            late.pop_front();
        }
        const bool depth = is_depth(r, venue);
        const bool ready = clean.venue(v).valid && damaged.venue(v).valid;
        if (depth && ready && ++seen >= next && late.empty()) {
            next = seen + every / 2 + random() % every;
            ++result.injected;
            switch (fault) {
                case Fault::duplicate:
                    give(r.h, r.payload, false);
                    give(r.h, r.payload, true);
                    break;
                case Fault::reorder:
                case Fault::delay:
                    late.push_back(r);
                    break;
                case Fault::drop:
                    break;
                case Fault::corrupt: {
                    // Change one digit inside the prices and sizes, so the text stays valid JSON.
                    std::string text = r.payload;
                    const std::size_t from = text.find("[["), kraken = text.find("\"qty\":");
                    std::size_t at = venue == Venue::kraken ? kraken + 6 : from + 3;
                    if (at < text.size() && text[at] >= '0' && text[at] <= '9') text[at] = text[at] == '9' ? '1' : static_cast<char>(text[at] + 1);
                    give(r.h, text, true);
                    break;
                }
                case Fault::truncate:
                    give(r.h, std::string_view(r.payload).substr(0, r.payload.size() / 2), true);
                    break;
                case Fault::reconnect: {
                    Header cut = r.h;
                    cut.type = RecordType::disconnected;
                    give(cut, "injected", true);
                    cut.type = RecordType::connected;
                    give(cut, "injected", true);
                    break;
                }
                case Fault::ring_loss: {
                    Header lost = r.h;
                    lost.type = RecordType::dropped;
                    lost.seq_a = 1;
                    give(lost, {}, true);
                    break;
                }
                case Fault::none:
                    give(r.h, r.payload, false);
                    break;
            }
        } else {
            give(r.h, r.payload, false);
            if (fault == Fault::reorder && depth && !late.empty()) {
                give(late.front().h, late.front().payload, true);
                late.pop_front();
            }
        }
        // Answer a request for a snapshot the way the venue would, a while after it was asked for.
        if (damaged.wants_snapshot(v) && answer_at == 0) answer_at = h.mono_ns + answer_ns;
        if (answer_at && h.mono_ns >= answer_at && clean.venue(v).valid) {
            answer_at = 0;
            Header snapshot = h;
            snapshot.type = venue == Venue::binance ? RecordType::snapshot : RecordType::message;
            give(snapshot, snapshot_text(clean, venue, r.h.venue_ns ? r.h.venue_ns : r.h.wall_ns), true);
        }
        const VenueState &a = clean.venue(v), &b = damaged.venue(v);
        if (depth && a.valid && b.valid && a.sequence == b.sequence) {
            ++result.compared;
            if (!same(first_levels(a.book, 10), first_levels(b.book, 10))) ++result.wrong_top;
            else if (a.book.hash() != b.book.hash()) ++result.wrong_deep;
        }
    }
    const VenueState& end = damaged.venue(v);
    for (std::size_t i = 1; i < end.intervals.size(); ++i) {
        const Interval& gap = end.intervals[i];
        ++result.noticed;
        if (gap.end_ns) result.off_ns.push_back(gap.end_ns - gap.begin_ns);
    }
    return result;
}

}  // namespace feed
