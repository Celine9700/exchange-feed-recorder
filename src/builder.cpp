#include "builder.hpp"

#include <array>
#include <cstdio>
#include <limits>
#include <thread>

namespace feed {

std::string interval_text(const Interval& i) {
    char text[256];
    std::snprintf(text, sizeof text, R"({"venue":"%s","reason":"%s","begin_ns":%lld,"end_ns":%lld,"begin_index":%llu,"end_index":%llu})",
                  venue_names[static_cast<int>(i.venue)], reason_name(i.reason), static_cast<long long>(i.begin_ns),
                  static_cast<long long>(i.end_ns), static_cast<unsigned long long>(i.begin_index),
                  static_cast<unsigned long long>(i.end_index));
    return text;
}

void build_books(Ring& in, Ring* out, Engine& engine, SnapshotWish& wish, Status& status, const BuilderOptions& options) {
    std::uint64_t index = 0;
    std::array<bool, venue_count> was_valid{};
    // If the disk falls behind, wait. The network's ring then fills and counts what is lost, so
    // there is one place where messages can be dropped and it is always recorded.
    const auto pass_on = [out](const Header& h, std::string_view payload) {
        while (out && !out->push(h, payload)) std::this_thread::sleep_for(std::chrono::microseconds(200));
    };
    while (true) {
        Header h;
        std::string_view payload;
        while (!in.front(h, payload)) in.wait(options.spin);
        if (options.before) options.before(h);
        h.index = index++;
        engine.process(h, payload);
        const std::int64_t took = mono_now() - h.mono_ns;
        h.book_ns = took < 0 ? 0U
                    : took > std::numeric_limits<std::uint32_t>::max()
                        ? std::numeric_limits<std::uint32_t>::max()
                        : static_cast<std::uint32_t>(took);
        if (options.after) options.after(h);
        pass_on(h, payload);
        in.pop();

        if (h.type == RecordType::stop) return;
        const auto v = static_cast<std::size_t>(h.venue);
        if (v < venue_count) {
            const VenueState& s = engine.venue(static_cast<int>(v));
            wish.wanted[v].store(engine.wants_snapshot(static_cast<int>(v)), std::memory_order_release);
            status.messages[v].store(s.count.messages, std::memory_order_relaxed);
            status.valid[v].store(s.valid, std::memory_order_relaxed);
            status.bid[v].store(s.quote.bid, std::memory_order_relaxed);
            status.ask[v].store(s.quote.ask, std::memory_order_relaxed);
            status.gaps[v].store(s.intervals.size() - 1, std::memory_order_relaxed);
            status.last_book_ns.store(h.book_ns, std::memory_order_relaxed);
            if (s.valid && !was_valid[v]) {
                Header note{};
                note.type = RecordType::interval;
                note.venue = h.venue;
                note.index = h.index;
                note.mono_ns = h.mono_ns;
                note.wall_ns = h.wall_ns;
                pass_on(note, interval_text(s.intervals.back()));
            }
            was_valid[v] = s.valid;
        }
        if (index % checkpoint_every == 0) {
            Header note{};
            note.type = RecordType::checkpoint;
            note.venue = Venue::none;
            note.index = h.index;
            note.mono_ns = h.mono_ns;
            note.wall_ns = h.wall_ns;
            pass_on(note, engine.checkpoint());
        }
    }
}

}  // namespace feed
