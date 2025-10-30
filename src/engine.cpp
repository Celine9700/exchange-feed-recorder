#include "engine.hpp"

#include <algorithm>
#include <cstdio>

namespace feed {
namespace {

bool integer(JsonValue v, std::int64_t& out) {
    return (v.is(JsonType::number) || v.is(JsonType::string)) && parse_integer(v.text(), out);
}

// OKX sends milliseconds, Binance milliseconds or microseconds. Today's times have 13 or 16 digits.
bool epoch(JsonValue v, std::int64_t& out) {
    if (!integer(v, out) || out < 1'000'000'000'000) return false;
    if (out < 100'000'000'000'000) out *= 1'000'000;
    else if (out < 100'000'000'000'000'000) out *= 1'000;
    else return false;
    return true;
}

bool decimal(JsonValue v, Decimal& out) {
    return (v.is(JsonType::number) || v.is(JsonType::string)) && parse_decimal(v.text(), out);
}

}  // namespace

const char* reason_name(Reason reason) {
    constexpr const char* names[] = {"none",        "start",     "disconnected", "sequence_gap",    "checksum",   "crossed",
                                     "bad_message", "ring_full", "damaged_file", "subscribe_error", "buffer_full"};
    return names[static_cast<std::size_t>(reason)];
}

Engine::Engine() {
    for (int v = 0; v < venue_count; ++v)
        venues_[static_cast<std::size_t>(v)].intervals.push_back({static_cast<Venue>(v), Reason::start, 0, 0, 0, 0});
    last_trade_.fill(-1);
    quote_sequence_.fill(-1);
}

void Engine::invalidate(Venue v, Reason reason, const Header& h, bool quote_too) {
    VenueState& s = at(v);
    if (quote_too || v == Venue::kraken) {
        if (s.quote.valid) quote_changed_ = true;
        s.quote.valid = false;
        quote_sequence_[static_cast<std::size_t>(v)] = -1;
    }
    if (s.valid) {
        s.valid = false;
        s.intervals.push_back({v, reason, h.mono_ns, 0, h.index, 0});
    }
    s.book.clear();
    s.sequence = -1;
    if (v == Venue::binance) pending_.clear();
    if (v == Venue::okx) okx_previous_ = -1;
}

void Engine::validate(Venue v, const Header& h) {
    VenueState& s = at(v);
    if (s.valid) return;
    s.valid = true;
    s.intervals.back().end_ns = h.mono_ns;
    s.intervals.back().end_index = h.index;
}

void Engine::invalidate_all(Reason reason, std::int64_t mono_ns, std::uint64_t index) {
    Header h{};
    h.mono_ns = mono_ns;
    h.index = index;
    quote_changed_ = false;
    trades_.clear();
    for (int v = 0; v < venue_count; ++v) invalidate(static_cast<Venue>(v), reason, h, true);
}

bool Engine::wants_snapshot(int v) const {
    const VenueState& s = venue(v);
    if (s.valid || !s.connected) return false;
    return static_cast<Venue>(v) != Venue::binance || !pending_.empty();
}

std::string Engine::checkpoint() const {
    std::string out;
    for (int v = 0; v < venue_count; ++v) {
        const VenueState& s = venue(v);
        char line[320];
        std::snprintf(line, sizeof line, "%s valid=%d seq=%lld bids=%zu asks=%zu book=%016llx quote=%d,%lld,%lld,%lld,%lld\n",
                      venue_names[v], s.valid, static_cast<long long>(s.sequence), s.book.bids.size(), s.book.asks.size(),
                      static_cast<unsigned long long>(s.book.hash()), s.quote.valid, static_cast<long long>(s.quote.bid),
                      static_cast<long long>(s.quote.bid_size), static_cast<long long>(s.quote.ask),
                      static_cast<long long>(s.quote.ask_size));
        out += line;
    }
    return out;
}

// A message that cannot be understood may have held anything, so the book cannot be trusted.
void Engine::bad(Header& h) {
    h.kind = static_cast<std::uint8_t>(MessageKind::bad);
    ++at(h.venue).count.bad;
    invalidate(h.venue, Reason::bad_message, h, true);
}

void Engine::set_quote(Venue v, const Header& h, Level bid, Level ask) {
    Quote& q = at(v).quote;
    quote_changed_ = !q.valid || q.bid != bid.price || q.bid_size != bid.size || q.ask != ask.price || q.ask_size != ask.size;
    q = {bid.price, bid.size, ask.price, ask.size, h.mono_ns, h.venue_ns, true};
}

// Shared checks once a depth message has been applied.
void Engine::after_update(Venue v, const Header& h) {
    VenueState& s = at(v);
    if (s.book.crossed()) {
        invalidate(v, Reason::crossed, h, false);
        return;
    }
    validate(v, h);
    if (v == Venue::kraken) {
        if (!s.book.bids.empty() && !s.book.asks.empty()) {
            set_quote(v, h, s.book.bids.best(), s.book.asks.best());
        } else {
            quote_changed_ = s.quote.valid;
            s.quote.valid = false;
        }
    }
}

bool Engine::levels(JsonValue array, std::vector<Level>& out, bool objects) const {
    out.clear();
    return array.is(JsonType::array) && array.each([&](JsonValue item) {
        Decimal price, size;
        if (objects) {
            if (!decimal(item["price"], price) || !decimal(item["qty"], size)) return false;
        } else {
            int field = 0;
            const bool ok = item.each([&](JsonValue x) {
                ++field;
                if (field == 1) return decimal(x, price);
                return field != 2 || decimal(x, size);
            });
            if (!ok || field < 2) return false;
        }
        if (price.value == 0) return false;
        out.push_back({price.value, size.value, price.decimals, size.decimals});
        return true;
    });
}

void Engine::process(Header& h, std::string_view payload) {
    trades_.clear();
    quote_changed_ = false;
    if (static_cast<int>(h.venue) >= venue_count) return;
    VenueState& s = at(h.venue);
    switch (h.type) {
        case RecordType::connected:
            s.connected = true;
            return;
        case RecordType::disconnected:
            invalidate(h.venue, Reason::disconnected, h, true);
            s.connected = false;
            last_trade_[static_cast<std::size_t>(h.venue)] = -1;
            return;
        case RecordType::dropped:
            invalidate(h.venue, Reason::ring_full, h, true);
            last_trade_[static_cast<std::size_t>(h.venue)] = -1;
            return;
        case RecordType::message:
        case RecordType::snapshot:
            break;
        default:
            return;
    }
    ++s.count.messages;
    // OKX answers the text "ping" with the text "pong", which is not JSON.
    if (h.venue == Venue::okx && payload == "pong") {
        h.kind = static_cast<std::uint8_t>(MessageKind::control);
        return;
    }
    if (!json_.parse(payload)) {
        bad(h);
        return;
    }
    if (h.type == RecordType::snapshot) {
        if (h.venue == Venue::binance) binance_snapshot(h);
        return;
    }
    if (h.venue == Venue::binance) binance(h);
    else if (h.venue == Venue::okx) okx(h);
    else kraken(h);
}

void Engine::binance(Header& h) {
    VenueState& s = at(Venue::binance);
    const JsonValue root = json_.root();
    const JsonValue data = root["data"];
    const std::string_view stream = root["stream"].text();
    if (stream == "btcusdt@bookTicker") {
        Decimal bid, bid_size, ask, ask_size;
        if (!integer(data["u"], h.seq_b) || !decimal(data["b"], bid) || !decimal(data["B"], bid_size) ||
            !decimal(data["a"], ask) || !decimal(data["A"], ask_size)) {
            bad(h);
            return;
        }
        h.kind = static_cast<std::uint8_t>(MessageKind::quote);
        ++s.count.quotes;
        if (h.seq_b < quote_sequence_[0]) {
            ++s.count.old_quotes;
            return;
        }
        quote_sequence_[0] = h.seq_b;
        set_quote(Venue::binance, h, {bid.value, bid_size.value, 0, 0}, {ask.value, ask_size.value, 0, 0});
    } else if (stream == "btcusdt@trade") {
        Decimal price, size;
        std::int64_t time = 0, id = 0;
        const JsonValue maker = data["m"];
        if (!epoch(data["T"], time) || !epoch(data["E"], h.venue_ns) || !integer(data["t"], id) ||
            !decimal(data["p"], price) || !decimal(data["q"], size) || !maker.is(JsonType::boolean)) {
            bad(h);
            return;
        }
        h.kind = static_cast<std::uint8_t>(MessageKind::trade);
        h.seq_a = h.seq_b = id;
        ++s.count.trades;
        if (last_trade_[0] >= 0 && id != last_trade_[0] + 1) ++s.count.trade_gaps;
        last_trade_[0] = id;
        trades_.push_back({price.value, size.value, time, id, maker.text() == "false"});
    } else if (stream == "btcusdt@depth@100ms") {
        binance_depth(h, data);
    } else {
        h.kind = static_cast<std::uint8_t>(MessageKind::control);
        ++s.count.unknown;
    }
}

void Engine::binance_depth(Header& h, JsonValue data) {
    VenueState& s = at(Venue::binance);
    if (!epoch(data["E"], h.venue_ns) || !integer(data["U"], h.seq_a) || !integer(data["u"], h.seq_b) ||
        h.seq_b < h.seq_a || !levels(data["b"], bids_, false) || !levels(data["a"], asks_, false)) {
        bad(h);
        return;
    }
    h.kind = static_cast<std::uint8_t>(MessageKind::depth);
    ++s.count.depth;
    if (h.venue_ns < depth_time_[0]) ++s.count.clock_steps_back;
    depth_time_[0] = h.venue_ns;
    if (s.valid) {
        if (h.seq_b <= s.sequence) {
            ++s.count.duplicates;
            return;
        }
        if (h.seq_a <= s.sequence + 1) {
            for (const Level& l : bids_) s.book.bids.set(l);
            for (const Level& l : asks_) s.book.asks.set(l);
            s.sequence = h.seq_b;
            after_update(Venue::binance, h);
            return;
        }
        invalidate(Venue::binance, Reason::sequence_gap, h, false);  // then keep this update for the rejoin
    }
    ++s.count.ignored_while_invalid;
    if (!pending_.empty()) {
        if (h.seq_b <= pending_.back().last) return;
        if (h.seq_a > pending_.back().last + 1 || pending_.size() == max_pending) pending_.clear();
    }
    pending_.push_back({h.seq_a, h.seq_b, h.venue_ns, bids_, asks_});
}

void Engine::binance_snapshot(Header& h) {
    VenueState& s = at(Venue::binance);
    const JsonValue root = json_.root();
    std::int64_t id = 0;
    if (!integer(root["lastUpdateId"], id) || !levels(root["bids"], bids_, false) || !levels(root["asks"], asks_, false)) {
        bad(h);
        return;
    }
    h.kind = static_cast<std::uint8_t>(MessageKind::book_snapshot);
    h.seq_b = id;
    ++s.count.snapshots;
    if (s.valid || !s.connected) return;
    if (pending_.empty() || id < pending_.front().first) {
        ++s.count.snapshots_too_old;
        return;
    }
    s.book.clear();
    for (const Level& l : bids_) s.book.bids.set(l);
    for (const Level& l : asks_) s.book.asks.set(l);
    s.sequence = id;
    for (const Pending& p : pending_) {
        if (p.last <= s.sequence) continue;
        if (p.first > s.sequence + 1) {  // cannot happen: the buffer holds no gaps
            invalidate(Venue::binance, Reason::sequence_gap, h, false);
            return;
        }
        for (const Level& l : p.bids) s.book.bids.set(l);
        for (const Level& l : p.asks) s.book.asks.set(l);
        s.sequence = p.last;
    }
    pending_.clear();
    after_update(Venue::binance, h);
}

void Engine::okx(Header& h) {
    VenueState& s = at(Venue::okx);
    const JsonValue root = json_.root();
    if (const JsonValue event = root["event"]) {
        h.kind = static_cast<std::uint8_t>(MessageKind::control);
        if (event.text() == "error") invalidate(Venue::okx, Reason::subscribe_error, h, true);
        return;
    }
    const std::string_view channel = root["arg"]["channel"].text();
    const JsonValue data = root["data"];
    if (!data.is(JsonType::array)) {
        h.kind = static_cast<std::uint8_t>(MessageKind::control);
        ++s.count.unknown;
        return;
    }
    const bool snapshot = root["action"].text() == "snapshot";
    const bool ok = data.each([&](JsonValue item) {
        if (channel == "trades") {
            Decimal price, size;
            std::int64_t id = 0;
            const std::string_view side = item["side"].text();
            if (!epoch(item["ts"], h.venue_ns) || !integer(item["tradeId"], id) || !decimal(item["px"], price) ||
                !decimal(item["sz"], size) || (side != "buy" && side != "sell"))
                return false;
            h.kind = static_cast<std::uint8_t>(MessageKind::trade);
            if (trades_.empty()) h.seq_a = id;
            h.seq_b = id;
            ++s.count.trades;
            trades_.push_back({price.value, size.value, h.venue_ns, id, side == "buy"});
            return true;
        }
        if (channel != "books" && channel != "bbo-tbt") {
            ++s.count.unknown;
            return true;
        }
        if (!epoch(item["ts"], h.venue_ns) || !integer(item["seqId"], h.seq_b) || !levels(item["bids"], bids_, false) ||
            !levels(item["asks"], asks_, false))
            return false;
        if (channel == "bbo-tbt") {
            h.kind = static_cast<std::uint8_t>(MessageKind::quote);
            ++s.count.quotes;
            // After maintenance ids can restart, so an older id counts only with an older time.
            if (h.seq_b < quote_sequence_[1] && h.venue_ns <= s.quote.venue_ns) {
                ++s.count.old_quotes;
                return true;
            }
            quote_sequence_[1] = h.seq_b;
            if (bids_.empty() || asks_.empty()) {
                quote_changed_ = s.quote.valid;
                s.quote.valid = false;
            } else {
                set_quote(Venue::okx, h, bids_[0], asks_[0]);
            }
            return true;
        }
        if (!integer(item["prevSeqId"], h.seq_a)) return false;
        h.kind = static_cast<std::uint8_t>(snapshot ? MessageKind::book_snapshot : MessageKind::depth);
        ++s.count.depth;
        if (h.venue_ns < depth_time_[1]) ++s.count.clock_steps_back;
        depth_time_[1] = h.venue_ns;
        if (snapshot) {
            ++s.count.snapshots;
            s.book.clear();
        } else if (!s.valid) {
            ++s.count.ignored_while_invalid;
            return true;
        } else if (h.seq_a != s.sequence) {
            if (h.seq_b == s.sequence && h.seq_a == okx_previous_) {
                ++s.count.duplicates;
                return true;
            }
            invalidate(Venue::okx, Reason::sequence_gap, h, false);
            return true;
        }
        for (const Level& l : bids_) s.book.bids.set(l);
        for (const Level& l : asks_) s.book.asks.set(l);
        if (h.seq_a != h.seq_b) okx_previous_ = h.seq_a;
        s.sequence = h.seq_b;
        after_update(Venue::okx, h);
        return true;
    });
    if (!ok) bad(h);
}

// Most changes are far below the top ten, where the last checksum still holds.
std::uint32_t Engine::kraken_checksum(bool snapshot) {
    bool touched = snapshot;
    for (const Level& l : bids_) touched = touched || l.price >= kraken_.tenth_bid;
    for (const Level& l : asks_) touched = touched || l.price <= kraken_.tenth_ask;
    if (touched) kraken_ = at(Venue::kraken).book.kraken_checksum();
    return kraken_.value;
}

void Engine::kraken(Header& h) {
    VenueState& s = at(Venue::kraken);
    const JsonValue root = json_.root();
    const std::string_view channel = root["channel"].text();
    const JsonValue data = root["data"];
    if (channel != "book" && channel != "trade") {
        h.kind = static_cast<std::uint8_t>(MessageKind::control);
        if (root["success"].text() == "false") invalidate(Venue::kraken, Reason::subscribe_error, h, true);
        return;
    }
    const bool snapshot = root["type"].text() == "snapshot";
    const bool ok = data.is(JsonType::array) && data.each([&](JsonValue item) {
        if (channel == "trade") {
            Decimal price, size;
            std::int64_t id = 0;
            const std::string_view side = item["side"].text();
            if (!parse_rfc3339(item["timestamp"].text(), h.venue_ns) || !integer(item["trade_id"], id) ||
                !decimal(item["price"], price) || !decimal(item["qty"], size) || (side != "buy" && side != "sell"))
                return false;
            h.kind = static_cast<std::uint8_t>(MessageKind::trade);
            if (trades_.empty()) h.seq_a = id;
            h.seq_b = id;
            ++s.count.trades;
            if (last_trade_[2] >= 0 && id != last_trade_[2] + 1) ++s.count.trade_gaps;
            last_trade_[2] = id;
            trades_.push_back({price.value, size.value, h.venue_ns, id, side == "buy"});
            return true;
        }
        if (!parse_rfc3339(item["timestamp"].text(), h.venue_ns) || !integer(item["checksum"], h.seq_b) ||
            !levels(item["bids"], bids_, true) || !levels(item["asks"], asks_, true))
            return false;
        h.kind = static_cast<std::uint8_t>(snapshot ? MessageKind::book_snapshot : MessageKind::depth);
        ++s.count.depth;
        if (h.venue_ns < depth_time_[2]) ++s.count.clock_steps_back;
        depth_time_[2] = h.venue_ns;
        if (snapshot) {
            ++s.count.snapshots;
            s.book.clear();
        } else if (!s.valid) {
            ++s.count.ignored_while_invalid;
            return true;
        }
        for (const Level& l : bids_) s.book.bids.set(l);
        for (const Level& l : asks_) s.book.asks.set(l);
        s.book.bids.truncate(kraken_depth);
        s.book.asks.truncate(kraken_depth);
        s.sequence = h.seq_b;
        if (static_cast<std::int64_t>(kraken_checksum(snapshot)) != h.seq_b) {
            invalidate(Venue::kraken, Reason::checksum, h, true);
            return true;
        }
        after_update(Venue::kraken, h);
        return true;
    });
    if (!ok) bad(h);
}

}  // namespace feed
