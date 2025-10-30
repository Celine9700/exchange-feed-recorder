// Turns the venues' messages into order books. It reads no clock and starts nothing, so the same
// records in the same order always give the same books, live or in replay.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "book.hpp"
#include "json.hpp"
#include "record.hpp"

namespace feed {

enum class MessageKind : std::uint8_t { none = 0, depth = 1, book_snapshot = 2, quote = 3, trade = 4, control = 5, bad = 6 };

enum class Reason : std::uint8_t {
    none, start, disconnected, sequence_gap, checksum, crossed, bad_message, ring_full, damaged_file, subscribe_error, buffer_full
};
const char* reason_name(Reason reason);

struct Quote {
    std::int64_t bid = 0, bid_size = 0, ask = 0, ask_size = 0;
    std::int64_t mono_ns = 0;   // when this computer received it
    std::int64_t venue_ns = 0;  // the venue's time, 0 if not given
    bool valid = false;
};

struct Trade {
    std::int64_t price, size, venue_ns, id;
    bool buyer_took;            // true when the buyer crossed the spread
};

struct Interval {
    Venue venue;
    Reason reason;
    std::int64_t begin_ns, end_ns;      // local monotonic time, end 0 while still open
    std::uint64_t begin_index, end_index;
};

struct Counters {
    std::uint64_t messages = 0, depth = 0, quotes = 0, trades = 0, duplicates = 0, ignored_while_invalid = 0;
    std::uint64_t old_quotes = 0, trade_gaps = 0, unknown = 0, bad = 0, snapshots = 0, snapshots_too_old = 0;
    std::uint64_t clock_steps_back = 0;  // venue time lower than on the message before
};

struct VenueState {
    Book book;
    Quote quote;                // fastest best price: the quote channel, or the book for Kraken
    bool valid = false;
    bool connected = false;
    Counters count;
    std::vector<Interval> intervals;
    std::int64_t sequence = -1; // last applied update id
};

class Engine {
public:
    Engine();
    // Handles one record. For messages it fills in kind, venue_ns, seq_a and seq_b.
    void process(Header& h, std::string_view payload);
    // Damage in a file can hide messages of any venue.
    void invalidate_all(Reason reason, std::int64_t mono_ns, std::uint64_t index);

    const VenueState& venue(int v) const { return venues_[static_cast<std::size_t>(v)]; }
    const std::vector<Trade>& trades() const { return trades_; }        // from the last record
    bool quote_changed() const { return quote_changed_; }               // by the last record
    // True when a fresh snapshot (Binance) or a new subscription (OKX, Kraken) would help.
    bool wants_snapshot(int v) const;
    std::string checkpoint() const;

private:
    struct Pending {
        std::int64_t first, last, venue_ns;
        std::vector<Level> bids, asks;
    };
    static constexpr std::size_t max_pending = 6000;  // ten minutes of Binance updates
    static constexpr std::size_t kraken_depth = 100;

    VenueState& at(Venue v) { return venues_[static_cast<std::size_t>(v)]; }
    void invalidate(Venue v, Reason reason, const Header& h, bool quote_too);
    void validate(Venue v, const Header& h);
    void bad(Header& h);
    void set_quote(Venue v, const Header& h, Level bid, Level ask);
    void after_update(Venue v, const Header& h);

    void binance(Header& h);
    void binance_depth(Header& h, JsonValue data);
    void binance_snapshot(Header& h);
    void okx(Header& h);
    void kraken(Header& h);
    std::uint32_t kraken_checksum(bool snapshot);
    bool levels(JsonValue array, std::vector<Level>& out, bool objects) const;

    std::array<VenueState, venue_count> venues_;
    std::vector<Pending> pending_;
    std::int64_t okx_previous_ = -1;
    Checksum kraken_{};                 // of the current top ten
    std::array<std::int64_t, venue_count> quote_sequence_{};
    std::array<std::int64_t, venue_count> last_trade_{};
    std::array<std::int64_t, venue_count> depth_time_{};
    JsonDoc json_;
    std::vector<Level> bids_, asks_;
    std::vector<Trade> trades_;
    bool quote_changed_ = false;
};

}  // namespace feed
