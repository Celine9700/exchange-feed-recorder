// The book-building thread: takes records from the network's ring, updates the books, and hands
// every record on to the disk thread together with checkpoints and finished gaps.
#pragma once
#include <atomic>
#include <chrono>
#include <functional>

#include "engine.hpp"
#include "network.hpp"
#include "ring.hpp"

namespace feed {

inline constexpr std::uint64_t checkpoint_every = 10'000;  // records

// Numbers the status line reads while the builder works. Prices are only for display.
struct Status {
    std::atomic<std::uint64_t> messages[venue_count]{};
    std::atomic<bool> valid[venue_count]{};
    std::atomic<std::int64_t> bid[venue_count]{}, ask[venue_count]{};
    std::atomic<std::uint64_t> gaps[venue_count]{};
    std::atomic<std::uint32_t> last_book_ns{0};
};

std::string interval_text(const Interval& i);

struct BuilderOptions {
    std::chrono::nanoseconds spin{20'000};
    std::function<void(const Header&)> after;   // called after each message, for measuring
    std::function<void(const Header&)> before;  // called before each message, to slow the builder in tests
};

// Runs until it meets the stop record, which it passes on. `out` may be null.
void build_books(Ring& in, Ring* out, Engine& engine, SnapshotWish& wish, Status& status, const BuilderOptions& options);

}  // namespace feed
