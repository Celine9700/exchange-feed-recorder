// Hand-worked cases for each rule, plus threads and damaged files. No network.
#include <unistd.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>

#include "builder.hpp"
#include "check.hpp"
#include "faults.hpp"
#include "websocket.hpp"

using namespace feed;
using namespace std::string_literals;

namespace {

void json() {
    JsonDoc d;
    for (const char* good : {"{}", "[]", " [1, -0.5e+3, \"a\\u00e9\\n\", true, false, null] ", "0", "{\"a\":{\"b\":[1]}}", "-0"}) CHECK(d.parse(good));
    for (const char* bad : {"", "{", "[1,]", "{\"a\":1,}", "01", "1.", ".5", "+1", "[1 2]", "{a:1}", "\"\t\"", "\"\\x\"", "\"\\u12\"", "tru", "[1]]", "1e", "nul", "'a'", "NaN", "-"})
        CHECK(!d.parse(bad));
    CHECK(!d.parse(std::string(40, '[') + std::string(40, ']')));
    CHECK(d.parse(R"({"u":12,"list":[["1.50","2"],["3","4"]],"last":"x"})"));
    CHECK(d.root()["u"].text() == "12");
    CHECK(d.root()["last"].text() == "x");
    CHECK(!d.root()["missing"]["deeper"]);
    int items = 0;
    CHECK(d.root()["list"].each([&](JsonValue v) { return v.is(JsonType::array) && ++items > 0; }));
    CHECK(items == 2);
}

void numbers() {
    Decimal d{};
    CHECK(parse_decimal("49760.98000000", d) && d.value == 4'976'098'000'000 && d.decimals == 8);
    CHECK(parse_decimal("7", d) && d.value == 7 * unit && d.decimals == 0);
    CHECK(parse_decimal("0.00000001", d) && d.value == 1);
    CHECK(parse_decimal("92233720368.54775799", d) && d.value == 9'223'372'036'854'775'799);
    for (const char* bad : {"", ".", "1.", ".1", "-1", "1e5", "1.123456789", "92233720368.54775808", "99999999999999999999", "1.2.3", " 1"}) CHECK(!parse_decimal(bad, d));
    std::int64_t t = 0;
    CHECK(parse_rfc3339("2026-12-26T00:14:35.997323Z", t) && t == 1'798'244'075'997'323'000);
    CHECK(parse_rfc3339("1970-01-01T00:00:01Z", t) && t == 1'000'000'000);
    for (const char* bad : {"2026-13-01T00:00:00Z", "2026-02-30T00:00:00Z", "2026-12-26T24:00:00Z", "2026-12-26T00:00:00", "2026-12-26 00:00:00Z", "2026-12-26T00:00:00.Z", "2026-1--26T00:00:00Z"})
        CHECK(!parse_rfc3339(bad, t));
    CHECK(crc32("123456789") == 0xCBF43926U);  // the standard check value
    CHECK(crc32("6789", 4, crc32("12345")) == 0xCBF43926U);
}

struct Run {
    Engine e;
    std::uint64_t index = 0;
    Header last{};
    void type(Venue v, RecordType t, std::string_view p = {}) {
        last = {};
        last.type = t;
        last.venue = v;
        last.index = index;
        last.mono_ns = static_cast<std::int64_t>(++index) * 1000;
        e.process(last, p);
    }
    void say(Venue v, const std::string& p) { type(v, RecordType::message, p); }
};

std::string depth(int first, int last, const std::string& bids, const std::string& asks) {
    return R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":1798244062814000,"s":"BTCUSDT","U":)" + std::to_string(first) + ",\"u\":" + std::to_string(last) +
           ",\"b\":[" + bids + "],\"a\":[" + asks + "]}}";
}
std::string rest(int id) { return "{\"lastUpdateId\":" + std::to_string(id) + R"(,"bids":[["99.00","1"],["98.00","2"]],"asks":[["101.00","3"]]})"; }

void binance_rules() {
    const Venue b = Venue::binance;
    Run r;
    const auto& s = r.e.venue(0);
    r.type(b, RecordType::connected);
    CHECK(!r.e.wants_snapshot(0));  // the first update must come before the snapshot
    r.say(b, depth(10, 12, R"(["99.50","1"])", ""));
    CHECK(r.e.wants_snapshot(0) && r.last.seq_a == 10 && r.last.seq_b == 12 && r.last.venue_ns == 1'798'244'062'814'000'000);
    r.type(b, RecordType::snapshot, rest(9));  // older than the first update seen: ask again
    CHECK(!s.valid && s.count.snapshots_too_old == 1 && r.e.wants_snapshot(0));
    r.say(b, depth(13, 15, R"(["99.00","0"])", ""));
    r.type(b, RecordType::snapshot, rest(12));  // covers the first update, joins inside the second
    CHECK(s.valid && s.sequence == 15 && s.book.bids.size() == 1 && s.book.bids.best().price == 98 * unit);
    r.say(b, depth(13, 15, R"(["97.00","9"])", ""));  // a repeat changes nothing
    CHECK(s.valid && s.book.bids.size() == 1 && s.count.duplicates == 1);
    r.say(b, depth(16, 16, R"(["100.00","1"])", R"(["101.00","5"])"));
    CHECK(s.book.bids.best().price == 100 * unit && s.book.asks.best().size == 5 * unit);
    r.say(b, depth(18, 19, "", ""));  // 17 is missing
    CHECK(!s.valid && s.intervals.back().reason == Reason::sequence_gap && r.e.wants_snapshot(0));
    CHECK(s.book.bids.empty());
    r.type(b, RecordType::snapshot, rest(18));  // the update after the gap was kept, so this joins
    CHECK(s.valid && s.sequence == 19 && s.intervals.back().end_ns > s.intervals.back().begin_ns);
    r.say(b, depth(20, 20, R"(["101.00","1"])", ""));
    CHECK(!s.valid && s.intervals.back().reason == Reason::crossed);
    r.say(b, depth(21, 21, "", ""));
    r.type(b, RecordType::snapshot, rest(50));  // ahead of every update so far
    CHECK(s.valid && s.sequence == 50);
    r.say(b, depth(22, 50, R"(["99.00","7"])", ""));
    CHECK(s.book.bids.best().size == unit);
    r.say(b, depth(49, 51, R"(["99.00","7"])", ""));  // starts inside, ends after: applies
    CHECK(s.valid && s.book.bids.best().size == 7 * unit);
    r.say(b, "{\"stream\":");
    CHECK(!s.valid && s.intervals.back().reason == Reason::bad_message);

    r.say(b, R"({"stream":"btcusdt@bookTicker","data":{"u":60,"s":"BTCUSDT","b":"99.1","B":"1","a":"99.2","A":"2"}})");
    CHECK(s.quote.valid && s.quote.ask_size == 2 * unit && r.e.quote_changed());
    r.say(b, R"({"stream":"btcusdt@bookTicker","data":{"u":59,"s":"BTCUSDT","b":"90","B":"1","a":"91","A":"2"}})");
    CHECK(s.quote.bid == 9'910'000'000 && s.count.old_quotes == 1 && !r.e.quote_changed());
    r.type(b, RecordType::dropped);
    CHECK(!s.quote.valid && r.e.quote_changed());
    const auto trade = [](int id) { return R"({"stream":"btcusdt@trade","data":{"e":"trade","E":1798244063675123,"s":"BTCUSDT","t":)" + std::to_string(id) + R"(,"p":"99","q":"0.5","T":1798244063675001,"m":true}})"; };
    r.say(b, trade(5));
    CHECK(r.e.trades().size() == 1 && !r.e.trades()[0].buyer_took && r.e.trades()[0].size == unit / 2);
    r.say(b, trade(6));
    r.say(b, trade(9));
    CHECK(s.count.trade_gaps == 1);
}

std::string okx(const char* action, int before, int id, const std::string& bids, const std::string& asks) {
    return R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":")"s + action + R"(","data":[{"asks":[)" + asks + "],\"bids\":[" + bids +
           R"(],"ts":"1597026383085","checksum":0,"prevSeqId":)" + std::to_string(before) + ",\"seqId\":" + std::to_string(id) + "}]}";
}

void okx_rules() {
    const Venue o = Venue::okx;
    Run r;
    const auto& s = r.e.venue(1);
    r.type(o, RecordType::connected);
    CHECK(r.e.wants_snapshot(1));
    r.say(o, okx("update", 5, 6, "", ""));
    CHECK(!s.valid && s.count.ignored_while_invalid == 1);
    r.say(o, okx("snapshot", -1, 10, R"(["99","1","0","1"])", R"(["101","1","0","1"])"));
    CHECK(s.valid && s.sequence == 10 && r.last.venue_ns == 1'597'026'383'085'000'000);
    // The four documented cases: normal, no change, reset to a lower number, normal again.
    r.say(o, okx("update", 10, 15, R"(["99.5","2","0","1"])", ""));
    r.say(o, okx("update", 15, 15, "", ""));
    r.say(o, okx("update", 15, 3, "", ""));
    r.say(o, okx("update", 3, 5, "", ""));
    CHECK(s.valid && s.sequence == 5 && s.book.bids.best().price == 9'950'000'000);
    r.say(o, okx("update", 3, 5, "", ""));
    CHECK(s.valid && s.count.duplicates == 1);
    r.say(o, okx("update", 7, 8, "", ""));
    CHECK(!s.valid && s.intervals.back().reason == Reason::sequence_gap);
    r.say(o, "pong");
    CHECK(s.count.bad == 0);
    r.say(o, R"({"event":"error","code":"60012","msg":"Invalid request"})");
    CHECK(!s.valid);
    r.say(o, okx("snapshot", -1, 20, R"(["99","1","0","1"])", R"(["101","1","0","1"])"));
    CHECK(s.valid);
    r.say(o, okx("update", 20, 21, R"(["-1","1","0","1"])", ""));
    CHECK(!s.valid && s.intervals.back().reason == Reason::bad_message);
}

// The worked example in Kraken's documentation.
const std::string kraken_example =
    R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USD","bids":[{"price":45283.5,"qty":0.10000000},{"price":45283.4,"qty":1.54582015},)"
    R"({"price":45282.1,"qty":0.10000000},{"price":45281.0,"qty":0.10000000},{"price":45280.3,"qty":1.54592586},{"price":45279.0,"qty":0.07990000},)"
    R"({"price":45277.6,"qty":0.03310103},{"price":45277.5,"qty":0.30000000},{"price":45277.3,"qty":1.54602737},{"price":45276.6,"qty":0.15445238}],)"
    R"("asks":[{"price":45285.2,"qty":0.00100000},{"price":45286.4,"qty":1.54571953},{"price":45286.6,"qty":1.54571109},{"price":45289.6,"qty":1.54560911},)"
    R"({"price":45290.2,"qty":0.15890660},{"price":45291.8,"qty":1.54553491},{"price":45294.7,"qty":0.04454749},{"price":45296.1,"qty":0.35380000},)"
    R"({"price":45297.5,"qty":0.09945542},{"price":45299.5,"qty":0.18772827}],"checksum":3310070434,"timestamp":"2023-10-06T17:35:55.440295Z"}]})";

void kraken_rules() {
    const Venue k = Venue::kraken;
    Run r;
    const auto& s = r.e.venue(2);
    r.type(k, RecordType::connected);
    r.say(k, kraken_example);
    CHECK(s.valid && s.quote.valid && s.quote.bid == 4'528'350'000'000 && s.quote.ask_size == 100'000);
    // Remove the best bid but keep the old checksum: the book must refuse it.
    r.say(k, R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD","bids":[{"price":45283.5,"qty":0.00000000}],"asks":[],"checksum":3310070434,"timestamp":"2023-10-06T17:35:56.440295Z"}]})");
    CHECK(!s.valid && !s.quote.valid && s.intervals.back().reason == Reason::checksum && r.e.wants_snapshot(2));
    r.say(k, kraken_example);
    CHECK(s.valid);
    // 120 worse bids arrive. Only the best hundred may stay, and the checksum covers the top ten.
    std::string more;
    for (int i = 0; i < 120; ++i) more += (i ? "," : "") + ("{\"price\":" + std::to_string(44000 - i) + ".0,\"qty\":1.00000000}");
    r.say(k, R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD","bids":[)" + more + R"(],"asks":[],"checksum":3310070434,"timestamp":"2023-10-06T17:35:57.440295Z"}]})");
    CHECK(s.valid && s.book.bids.size() == 100 && s.book.asks.size() == 10);
    // A snapshot written by the fault injector reads back as the same book.
    const std::uint64_t before = s.book.hash();
    r.say(k, snapshot_text(r.e, k, r.last.venue_ns));
    CHECK(s.valid && s.book.hash() == before);
    r.say(k, R"({"method":"subscribe","success":false,"error":"Already subscribed"})");
    CHECK(!s.valid && s.intervals.back().reason == Reason::subscribe_error);
}

// Random changes all over a book. The engine reuses its last checksum when it can, so compare it
// with one computed from scratch every time, and make sure a wrong one is still refused.
void kraken_checksum_reuse() {
    std::mt19937 random(3);
    Engine e;
    Book full;
    int reused = 0;
    std::uint32_t before = 0;
    const auto text = [](std::int64_t tenths, int size) {
        char out[80];
        std::snprintf(out, sizeof out, "{\"price\":%lld.%lld,\"qty\":0.%08d}", static_cast<long long>(tenths / 10), static_cast<long long>(tenths % 10), size);
        return std::string(out);
    };
    const auto say = [&](const char* type, const std::string& bids, const std::string& asks, std::uint32_t sum) {
        Header h{};
        h.type = RecordType::message;
        h.venue = Venue::kraken;
        e.process(h, R"({"channel":"book","type":")"s + type + R"(","data":[{"symbol":"BTC/USDT","bids":[)" + bids + "],\"asks\":[" + asks + "],\"checksum\":" + std::to_string(sum) + R"(,"timestamp":"2023-10-06T17:35:56.440295Z"}]})");
    };
    std::string bids, asks;
    for (int i = 0; i < 12; ++i) {
        full.bids.set({(5000 - i) * unit / 10, 1000, 1, 8});
        full.asks.set({(5001 + i) * unit / 10, 1000, 1, 8});
        bids += (i ? "," : "") + text(5000 - i, 1000);
        asks += (i ? "," : "") + text(5001 + i, 1000);
    }
    say("snapshot", bids, asks, full.kraken_checksum().value);
    CHECK(e.venue(2).valid);
    bool agreed = true;
    for (int i = 0; i < 20'000; ++i) {
        const bool bid = random() % 2;
        const std::int64_t price = bid ? 5000 - static_cast<int>(random() % 40) : 5001 + static_cast<int>(random() % 40);
        int size = random() % 2 ? static_cast<int>(random() % 1000 + 1) : 0;
        const Level level{price * unit / 10, size, 1, 8};
        if ((bid ? full.bids.size() : full.asks.size()) < 3) size = 5;  // sometimes fewer than ten levels, never none
        const Level kept{level.price, size, 1, 8};
        if (bid) full.bids.set(kept);
        else full.asks.set(kept);
        const std::uint32_t sum = full.kraken_checksum().value;
        reused += sum == before;
        before = sum;
        say("update", bid ? text(price, size) : "", bid ? "" : text(price, size), sum);
        agreed = agreed && e.venue(2).valid && e.venue(2).book.hash() == full.hash();
    }
    CHECK(agreed);
    CHECK(reused > 1000);
    say("update", text(4000, 1), "", before + 1);
    CHECK(!e.venue(2).valid);
}

void websocket() {
    using namespace feed::ws;
    CHECK(accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");  // from RFC 6455
    CHECK(encode(Op::text, "Hello", {0x37, 0xfa, 0x21, 0x3d}) == "\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58");
    CHECK(encode(Op::text, std::string(126, 'a'), {}).substr(1, 3) == "\xfe\x00\x7e"s);
    CHECK(encode(Op::text, std::string(65536, 'a'), {}).substr(1, 9) == "\xff\x00\x00\x00\x00\x00\x01\x00\x00"s);

    std::string why;
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    const std::string yes = "HTTP/1.1 101 Switching Protocols\r\nupgrade: WebSocket\r\nCONNECTION: upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
    CHECK(check_upgrade(yes + "extra", key, why) == static_cast<int>(yes.size()));
    CHECK(check_upgrade(yes.substr(0, 60), key, why) == 0);
    CHECK(check_upgrade(yes, "another key", why) == -1);
    CHECK(check_upgrade("HTTP/1.1 403 Forbidden\r\n\r\n", key, why) == -1);
    CHECK(check_upgrade(std::string(20000, 'x'), key, why) == -1);

    // One message in three pieces with a ping between them, fed one byte at a time.
    const std::string bytes = "\x01\x02He\x89\x01p\x00\x02ll\x80\x01o\x81\x02ok"s;
    Decoder d(100);
    std::string seen;
    for (const char c : bytes) {
        d.feed(&c, 1);
        Op op{};
        std::string_view p;
        for (Decoder::Status s; (s = d.next(op, p)) != Decoder::Status::need_more;) {
            CHECK(s != Decoder::Status::error);
            seen += (s == Decoder::Status::control ? "ping:" : "text:") + std::string(p) + ";";
        }
    }
    CHECK(seen == "ping:p;text:Hello;text:ok;");
    const auto refused = [](const std::string& b, std::uint16_t code) {
        Decoder x(100);
        x.feed(b.data(), b.size());
        Op op{};
        std::string_view p;
        Decoder::Status s;
        while ((s = x.next(op, p)) == Decoder::Status::message || s == Decoder::Status::control) {}
        return s == Decoder::Status::error && x.close_code() == code;
    };
    CHECK(refused("\x81\x81\x01\x02\x03\x04z"s, 1002));      // masked by the server
    CHECK(refused("\xC1\x01z"s, 1002));                      // reserved bit
    CHECK(refused("\x83\x01z"s, 1002));                      // unknown type
    CHECK(refused("\x09\x01z"s, 1002));                      // split ping
    CHECK(refused("\x89\x7e\x00\x7e"s, 1002));               // long ping
    CHECK(refused("\x80\x01z"s, 1002));                      // continues nothing
    CHECK(refused("\x01\x01z\x81\x01z"s, 1002));             // new message inside another
    CHECK(refused("\x81\x7e\x00\x05hello"s, 1002));          // length not in shortest form
    CHECK(refused("\x81\x7e\x00\xff"s, 1009));               // too large, refused from the header alone
    CHECK(refused("\x81\x7f\xff\xff\xff\xff\xff\xff\xff\xff"s, 1009));
    CHECK(refused("\x01\x40"s + std::string(64, 'a') + "\x80\x40"s, 1009));  // too large once joined
    CHECK(refused("\x81\x02\xc3\x28"s, 1007));               // not UTF-8
    CHECK(valid_utf8("plain ascii text, then \xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80"));
    for (const char* bad : {"\xc0\xaf", "\xed\xa0\x80", "\xf5\x80\x80\x80", "\xe2\x82", "\x80", "\xf4\x90\x80\x80", "\xe0\x80\x80"}) CHECK(!valid_utf8(bad));
}

void ring_threads() {
    // A small ring that wraps thousands of times, with sizes from nothing to half of it.
    Ring ring(8192);
    constexpr int total = 60'000;
    std::uint64_t refused = 0;
    std::thread writer([&] {
        std::mt19937 random(1);
        std::string text;
        for (int i = 0; i < total; ++i) {
            text.assign(random() % (i % 50 ? 300 : 4000), static_cast<char>('a' + i % 26));
            Header h{};
            h.index = static_cast<std::uint64_t>(i);
            while (!ring.push(h, text)) {
                ++refused;
                std::this_thread::yield();
            }
        }
    });
    bool good = true;
    for (int i = 0; i < total; ++i) {
        Header h;
        std::string_view p;
        while (!ring.front(h, p)) ring.wait(std::chrono::microseconds(1));
        good = good && h.index == static_cast<std::uint64_t>(i) && p.find_first_not_of(static_cast<char>('a' + i % 26)) == std::string_view::npos;
        ring.pop();
    }
    writer.join();
    CHECK(good);
    CHECK(refused > 0);
    CHECK(ring.used() == 0 && ring.peak() <= ring.capacity());
    CHECK(!ring.push(Header{}, std::string(9000, 'x')));
}

void file_format() {
    const auto path = (std::filesystem::temp_directory_path() / ("feed-test-" + std::to_string(::getpid()))).string();
    std::filesystem::remove(path);
    std::vector<std::size_t> ends;
    {
        Writer w(path, "{\"a\":1}");
        ends.push_back(w.bytes());
        for (int i = 0; i < 4; ++i) {
            Header h{};
            h.type = RecordType::message;
            h.index = static_cast<std::uint64_t>(i);
            w.write(h, std::string(static_cast<std::size_t>(10 * i), 'a'));
            ends.push_back(w.bytes());
        }
        w.flush();
    }
    std::ifstream f(path, std::ios::binary);
    const std::string whole((std::istreambuf_iterator<char>(f)), {});
    CHECK(whole.size() == ends.back());
    const auto read = [&](const std::string& bytes) {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
        std::string out;
        Reader r(path);
        Header h;
        std::string_view p;
        ReadStatus s;
        while ((s = r.next(h, p)) != ReadStatus::end && s != ReadStatus::truncated) out += s == ReadStatus::record ? std::to_string(h.index) : "x";
        return out + (s == ReadStatus::end ? "." : "t");
    };
    CHECK(read(whole) == "0123.");
    // Cut the file at every length: whole records survive and the rest is reported.
    for (std::size_t n = ends[0]; n < whole.size(); ++n) {
        std::size_t complete = 0;
        while (complete < 4 && ends[complete + 1] <= n) ++complete;
        const std::string want = std::string("0123").substr(0, complete) + (n == ends[complete] ? "." : "t");
        CHECK(read(whole.substr(0, n)) == want);
    }
    // Damage every byte of the second record in turn: only that record is lost, and it is noticed.
    for (std::size_t at = ends[1]; at < ends[2]; ++at) {
        std::string broken = whole;
        broken[at] = static_cast<char>(broken[at] ^ 0x41);
        const std::string got = read(broken);
        CHECK(got == "0x23.");
    }
    std::string head = whole;
    head[18] = 'X';
    bool threw = false;
    try {
        read(head);
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    std::filesystem::remove(path);
}

// Clock readings around the sleeps in the recording of 25 and 26 December 2026, in milliseconds.
void sleeping() {
    constexpr std::int64_t ms = 1'000'000;
    SleepWatch w;
    CHECK(!w.slept(1000 * ms, 500'000 * ms));
    CHECK(!w.slept(1020 * ms, 500'020 * ms));
    CHECK(w.slept(1027 * ms, 506'072 * ms));             // six seconds passed while our clock counted seven ms
    CHECK(!w.slept(1047 * ms, 506'092 * ms));            // reported once
    CHECK(w.slept(1067 * ms, 506'112 * ms + 14'265'646 * ms));
    CHECK(!w.slept(1087 * ms, 506'132 * ms + 14'265'166 * ms));  // small corrections of wall time are normal
    CHECK(w.slept(2100 * ms, 507'145 * ms + 14'265'166 * ms));   // this thread stood still for over a second
    CHECK(w.slept(2120 * ms, 0));                         // wall time set back
}

// A ring too small for the traffic: every loss must be counted, told to the builder, and turn the book off.
void overload() {
    Ring ring(4096);
    Engine engine;
    SnapshotWish wish;
    Status status;
    std::uint64_t lost = 0, told = 0;
    std::atomic<bool> held{true};
    BuilderOptions slow;
    slow.before = [&held](const Header&) {
        while (held.load()) std::this_thread::yield();
    };
    slow.after = [&told](const Header& h) {
        if (h.type == RecordType::dropped) told += static_cast<std::uint64_t>(h.seq_a);
    };
    std::thread books([&] { build_books(ring, nullptr, engine, wish, status, slow); });
    std::uint64_t waiting = 0;
    const auto put = [&](RecordType type, const std::string& text) {
        Header h{};
        h.venue = Venue::okx;
        h.mono_ns = mono_now();
        if (waiting) {
            h.type = RecordType::dropped;
            h.seq_a = static_cast<std::int64_t>(waiting);
            if (ring.push(h, {})) waiting = 0;
        }
        h.type = type;
        h.seq_a = 0;
        if (waiting || !ring.push(h, text)) {
            ++waiting;
            ++lost;
        }
    };
    put(RecordType::connected, "");
    put(RecordType::message, okx("snapshot", -1, 1, R"(["99","1","0","1"])", R"(["101","1","0","1"])"));
    for (int i = 1; i < 60; ++i) put(RecordType::message, okx("update", i, i + 1, "", ""));
    CHECK(lost > 0);
    held.store(false);
    while (ring.used()) std::this_thread::yield();
    put(RecordType::message, okx("update", 60, 61, "", ""));
    Header stop{};
    stop.type = RecordType::stop;
    stop.venue = Venue::none;
    while (!ring.push(stop, {})) std::this_thread::yield();
    books.join();
    CHECK(told == lost);
    CHECK(!engine.venue(1).valid && engine.venue(1).intervals.back().reason == Reason::ring_full);
    CHECK(wish.wanted[1].load());
}

}  // namespace

int main() {
    json();
    numbers();
    binance_rules();
    okx_rules();
    kraken_rules();
    kraken_checksum_reuse();
    websocket();
    ring_threads();
    file_format();
    sleeping();
    overload();
    return finish("unit tests");
}
