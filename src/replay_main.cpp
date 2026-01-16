// replay <verify|stats|speed|flood|export> <recording or -> ...: works on a finished recording.
#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "builder.hpp"

using namespace feed;

namespace {

long memory_kb() {
    rusage use{};
    getrusage(RUSAGE_SELF, &use);
    return use.ru_maxrss;
}

struct Percentiles {
    std::vector<std::uint32_t> values;
    std::string text() {
        if (values.empty()) return R"({"count":0})";
        std::ranges::sort(values);
        const auto at = [this](double q) { return values[static_cast<std::size_t>(q * static_cast<double>(values.size() - 1))]; };
        char out[256];
        std::snprintf(out, sizeof out, R"({"count":%zu,"p50":%u,"p90":%u,"p99":%u,"p999":%u,"max":%u})", values.size(), at(0.5), at(0.9),
                      at(0.99), at(0.999), values.back());
        return out;
    }
};

struct Loaded {
    std::vector<char> bytes;
    struct Item {
        Header h;
        std::size_t at;
    };
    std::vector<Item> items;
    std::string_view payload(const Item& i) const { return {bytes.data() + i.at, i.h.size}; }
};

// Input for timing: a stretch of real messages held in memory so the disk is not measured.
Loaded load(const std::string& path, std::size_t limit) {
    Reader in(path);
    Loaded out;
    Header h;
    std::string_view p;
    ReadStatus s;
    while ((s = in.next(h, p)) != ReadStatus::end && s != ReadStatus::truncated) {
        if (s != ReadStatus::record || h.type == RecordType::checkpoint || h.type == RecordType::interval || h.type == RecordType::stop) continue;
        out.items.push_back({h, out.bytes.size()});
        out.bytes.insert(out.bytes.end(), p.begin(), p.end());
        if (out.items.size() == limit) break;
    }
    return out;
}

// Rebuilds every book and compares it with what was live. Prints one line of JSON.
int verify(const std::string& path, std::ofstream* quotes, std::ofstream* trades, std::ofstream* depth) {
    Reader in(path);
    Engine engine;
    Header h;
    std::string_view payload;
    std::uint64_t records = 0, checkpoints = 0, mismatches = 0, intervals = 0, interval_mismatches = 0, damaged = 0, lost = 0, last_index = 0;
    std::int64_t first_mono = 0, last_mono = 0;
    std::array<bool, venue_count> was_valid{};
    std::string expected_interval;
    ReadStatus s;
    while ((s = in.next(h, payload)) != ReadStatus::end && s != ReadStatus::truncated) {
        if (s == ReadStatus::corrupt) {
            ++damaged;
            engine.invalidate_all(Reason::damaged_file, last_mono, last_index);
            continue;
        }
        if (h.type == RecordType::checkpoint) {
            ++checkpoints;
            if (payload != engine.checkpoint()) {
                if (!mismatches++) std::fprintf(stderr, "first difference at record %llu\nlive:\n%.*s\nreplay:\n%s\n", static_cast<unsigned long long>(h.index), static_cast<int>(payload.size()), payload.data(), engine.checkpoint().c_str());
            }
            continue;
        }
        if (h.type == RecordType::interval) {
            ++intervals;
            if (payload != expected_interval) ++interval_mismatches;
            continue;
        }
        const Header before = h;
        ++records;
        last_index = h.index;
        last_mono = h.mono_ns;
        if (!first_mono) first_mono = h.mono_ns;
        if (h.type == RecordType::dropped) lost += static_cast<std::uint64_t>(h.seq_a);
        h.kind = 0;
        if (h.type == RecordType::message || h.type == RecordType::snapshot) h.venue_ns = h.seq_a = h.seq_b = 0;
        engine.process(h, payload);
        if (h.kind != before.kind || h.venue_ns != before.venue_ns || h.seq_a != before.seq_a || h.seq_b != before.seq_b)
            throw std::runtime_error("replay read a message differently from the live run");
        const auto v = static_cast<std::size_t>(h.venue);
        if (v >= venue_count) continue;
        const VenueState& state = engine.venue(static_cast<int>(v));
        if (state.valid && !was_valid[v]) expected_interval = interval_text(state.intervals.back());
        was_valid[v] = state.valid;
        const auto put = [](std::ofstream& f, std::initializer_list<std::int64_t> row) {
            for (const std::int64_t x : row) f.write(reinterpret_cast<const char*>(&x), sizeof x);
        };
        const auto venue = static_cast<std::int64_t>(v);
        if (quotes && engine.quote_changed()) {
            const Quote& q = state.quote;
            put(*quotes, {h.mono_ns, h.wall_ns, h.venue_ns, venue, q.valid, q.bid, q.bid_size, q.ask, q.ask_size});
        }
        if (trades)
            for (const Trade& t : engine.trades()) put(*trades, {h.mono_ns, h.wall_ns, t.venue_ns, venue, t.price, t.size, t.buyer_took, t.id});
        const auto kind = static_cast<MessageKind>(h.kind);
        const bool book_gone = kind != MessageKind::depth && kind != MessageKind::book_snapshot && !state.valid && kind != MessageKind::quote && kind != MessageKind::trade && kind != MessageKind::control;
        if (depth && (kind == MessageKind::depth || kind == MessageKind::book_snapshot || book_gone)) {
            // Ten best levels each side: price then size, bids first, zeros where there is no level.
            std::array<std::int64_t, 45> row{h.mono_ns, h.wall_ns, h.venue_ns, venue, state.valid};
            static std::array<std::array<std::int64_t, 45>, venue_count> last{};
            std::size_t i = 5;
            const auto add = [&row, &i](const Level& l) {
                row[i++] = l.price;
                row[i++] = l.size;
                return i % 20 != 5;
            };
            if (state.valid) {
                state.book.bids.each(add);
                i = 25;
                state.book.asks.each(add);
            }
            if (!std::equal(row.begin() + 4, row.end(), last[v].begin() + 4)) depth->write(reinterpret_cast<const char*>(row.data()), sizeof row);
            last[v] = row;
        }
    }
    std::printf(R"({"records":%llu,"seconds":%.3f,"checkpoints":%llu,"checkpoint_mismatches":%llu,"intervals":%llu,"interval_mismatches":%llu,"damaged_places":%llu,"skipped_bytes":%llu,"cut_tail":%s,"dropped":%llu,"venues":{)",
                static_cast<unsigned long long>(records), static_cast<double>(last_mono - first_mono) / 1e9,
                static_cast<unsigned long long>(checkpoints), static_cast<unsigned long long>(mismatches),
                static_cast<unsigned long long>(intervals), static_cast<unsigned long long>(interval_mismatches),
                static_cast<unsigned long long>(damaged), static_cast<unsigned long long>(in.skipped()),
                s == ReadStatus::truncated ? "true" : "false", static_cast<unsigned long long>(lost));
    for (int v = 0; v < venue_count; ++v) {
        const VenueState& state = engine.venue(v);
        const Counters& c = state.count;
        std::int64_t invalid_ns = 0;
        for (std::size_t i = 1; i < state.intervals.size(); ++i)
            invalid_ns += (state.intervals[i].end_ns ? state.intervals[i].end_ns : last_mono) - state.intervals[i].begin_ns;
        std::printf(R"(%s"%s":{"messages":%llu,"depth":%llu,"quotes":%llu,"trades":%llu,"snapshots":%llu,"snapshots_too_old":%llu,"duplicates":%llu,"ignored_while_invalid":%llu,"old_quotes":%llu,"trade_gaps":%llu,"unknown":%llu,"bad":%llu,"clock_steps_back":%llu,"invalid_periods":%zu,"invalid_seconds":%.6f,"levels":[%zu,%zu],"book":"%016llx"})",
                    v ? "," : "", venue_names[v], static_cast<unsigned long long>(c.messages), static_cast<unsigned long long>(c.depth),
                    static_cast<unsigned long long>(c.quotes), static_cast<unsigned long long>(c.trades), static_cast<unsigned long long>(c.snapshots),
                    static_cast<unsigned long long>(c.snapshots_too_old), static_cast<unsigned long long>(c.duplicates),
                    static_cast<unsigned long long>(c.ignored_while_invalid), static_cast<unsigned long long>(c.old_quotes),
                    static_cast<unsigned long long>(c.trade_gaps), static_cast<unsigned long long>(c.unknown), static_cast<unsigned long long>(c.bad),
                    static_cast<unsigned long long>(c.clock_steps_back), state.intervals.size() - 1, static_cast<double>(invalid_ns) / 1e9,
                    state.book.bids.size(), state.book.asks.size(), static_cast<unsigned long long>(state.book.hash()));
    }
    std::printf("}}\n");
    return mismatches || interval_mismatches ? 1 : 0;
}

// What the live run measured: receipt to finished book, and every period without a book.
int stats(const std::string& path) {
    Reader in(path);
    Header h;
    std::string_view payload;
    Percentiles all, by_kind[7];
    std::uint64_t per_second = 0, busiest = 0;
    std::int64_t second = 0;
    std::string gaps;
    ReadStatus s;
    while ((s = in.next(h, payload)) != ReadStatus::end && s != ReadStatus::truncated) {
        if (s != ReadStatus::record) continue;
        if (h.type == RecordType::interval) gaps += (gaps.empty() ? "" : ",") + std::string(payload);
        if (h.type != RecordType::message) continue;
        all.values.push_back(h.book_ns);
        if (h.kind < 7) by_kind[h.kind].values.push_back(h.book_ns);
        if (h.mono_ns / 1'000'000'000 != second) {
            second = h.mono_ns / 1'000'000'000;
            per_second = 0;
        }
        busiest = std::max(busiest, ++per_second);
    }
    std::printf(R"({"receipt_to_book_ns":{"all":%s,"depth":%s,"quote":%s,"trade":%s},"busiest_second":%llu,"intervals":[%s]})" "\n", all.text().c_str(),
                by_kind[1].text().c_str(), by_kind[3].text().c_str(), by_kind[4].text().c_str(), static_cast<unsigned long long>(busiest), gaps.c_str());
    return 0;
}

// Processing time of each message, already in memory, on one thread.
int speed(const std::string& path, std::size_t limit) {
    const Loaded data = load(path, limit);
    Percentiles each[venue_count], all;
    all.values.reserve(data.items.size());
    {
        Engine engine;
        for (const Loaded::Item& item : data.items) {
            Header h = item.h;
            const std::int64_t begin = mono_now();
            engine.process(h, data.payload(item));
            const auto took = static_cast<std::uint32_t>(mono_now() - begin);
            if (h.type != RecordType::message) continue;
            all.values.push_back(took);
            each[static_cast<int>(h.venue)].values.push_back(took);
        }
    }
    Engine engine;
    const std::int64_t begin = mono_now();
    for (const Loaded::Item& item : data.items) {
        Header h = item.h;
        engine.process(h, data.payload(item));
    }
    const double seconds = static_cast<double>(mono_now() - begin) / 1e9;
    std::printf(R"({"messages":%zu,"bytes":%zu,"per_second":%.0f,"ns":{"all":%s,"binance":%s,"okx":%s,"kraken":%s},"memory_kb":%ld,"final":"%016llx"})" "\n",
                data.items.size(), data.bytes.size(), static_cast<double>(data.items.size()) / seconds, all.text().c_str(), each[0].text().c_str(),
                each[1].text().c_str(), each[2].text().c_str(), memory_kb(),
                static_cast<unsigned long long>(engine.venue(0).book.hash() ^ engine.venue(1).book.hash() ^ engine.venue(2).book.hash()));
    return 0;
}

// Pushes recorded messages through the real ring to the real builder thread at a fixed rate.
// The clock for each message starts when it was due, so a late sender does not hide a queue.
int flood(const std::string& path, std::size_t limit, double rate) {
    const Loaded data = load(path, limit);
    Ring ring(std::size_t{16} << 20);
    Engine engine;
    SnapshotWish wish;
    Status status;
    Percentiles waits;
    waits.values.reserve(data.items.size());
    BuilderOptions options;
    options.after = [&waits](const Header& h) {
        if (h.type == RecordType::message) waits.values.push_back(h.book_ns);
    };
    std::uint64_t dropped = 0;
    std::int64_t begin = 0, end = 0;
    std::thread books([&] {
        build_books(ring, nullptr, engine, wish, status, options);
        end = mono_now();
    });
    begin = mono_now() + 1'000'000;
    std::uint64_t unreported = 0;
    for (std::size_t i = 0; i < data.items.size(); ++i) {
        const std::int64_t due = begin + static_cast<std::int64_t>(static_cast<double>(i) * 1e9 / rate);
        while (mono_now() < due) {}
        Header h = data.items[i].h;
        h.mono_ns = due;
        if (unreported) {
            Header lost = h;
            lost.type = RecordType::dropped;
            lost.seq_a = static_cast<std::int64_t>(unreported);
            bool told = true;
            for (int v = 0; v < venue_count && told; ++v) {
                lost.venue = static_cast<Venue>(v);
                told = ring.push(lost, {});
            }
            if (told) unreported = 0;
        }
        if (unreported || !ring.push(h, data.payload(data.items[i]))) {
            ++dropped;
            ++unreported;
        }
    }
    Header last{};
    last.type = RecordType::stop;
    last.venue = Venue::none;
    while (!ring.push(last, {})) std::this_thread::yield();
    books.join();
    std::printf(R"({"asked_per_second":%.0f,"handled_per_second":%.0f,"dropped":%llu,"ring_peak_bytes":%llu,"receipt_to_book_ns":%s})" "\n", rate,
                static_cast<double>(data.items.size() - dropped) / (static_cast<double>(end - begin) / 1e9), static_cast<unsigned long long>(dropped),
                static_cast<unsigned long long>(ring.peak()), waits.text().c_str());
    return 0;
}

// Copies the first `seconds` of a recording, for a small sample.
int cut(const std::string& from, const std::string& to, double seconds) {
    Reader in(from);
    Writer out(to, in.description());
    Header h;
    std::string_view payload;
    std::int64_t begin = 0;
    while (in.next(h, payload) == ReadStatus::record) {
        if (!begin) begin = h.mono_ns;
        if (static_cast<double>(h.mono_ns - begin) > seconds * 1e9) break;
        out.write(h, payload);
    }
    out.flush();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const std::string mode = argc > 2 ? argv[1] : "";
        const auto count = [&](int at, std::size_t standard) { return argc > at ? static_cast<std::size_t>(std::stoull(argv[at])) : standard; };
        if (mode == "verify") return verify(argv[2], nullptr, nullptr, nullptr);
        if (mode == "stats") return stats(argv[2]);
        if (mode == "speed") return speed(argv[2], count(3, 500'000));
        if (mode == "flood" && argc > 3) return flood(argv[2], count(4, 500'000), std::stod(argv[3]));
        if (mode == "cut" && argc == 5) return cut(argv[2], argv[3], std::stod(argv[4]));
        if (mode == "export" && argc == 4) {
            const std::string folder = argv[3];
            std::ofstream quotes(folder + "/quotes.bin", std::ios::binary), trades(folder + "/trades.bin", std::ios::binary),
                depth(folder + "/depth.bin", std::ios::binary);
            const int code = verify(argv[2], &quotes, &trades, &depth);
            if (!quotes.flush() || !trades.flush() || !depth.flush()) throw std::runtime_error("cannot write the export");
            return code;
        }
        std::fprintf(stderr,
                     "replay verify <recording>                    rebuild every book and compare it with the live run\n"
                     "replay stats  <recording>                    delays and gaps measured live\n"
                     "replay speed  <recording> [messages]         processing time per message\n"
                     "replay flood  <recording> <per second> [n]   push messages through the ring at a fixed rate\n"
                     "replay export <recording> <folder>           quotes, trades and depth for the research scripts\n"
                     "replay cut    <recording> <output> <seconds> copy the beginning\n");
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
