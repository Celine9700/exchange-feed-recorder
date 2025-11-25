// record <output> [options]: records three public bitcoin feeds. It has no way to place an order.
#include <sys/resource.h>

#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <string>
#include <thread>

#include "builder.hpp"

namespace {
std::atomic<bool> stop_requested{false};
void on_signal(int) { stop_requested.store(true, std::memory_order_relaxed); }

struct Options {
    std::string output;
    std::int64_t seconds = 0, status_seconds = 10, cut_every = 0, spin_us = 20;
    std::int64_t max_megabytes = 4500, ring_megabytes = 16;
};

bool read_options(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        std::int64_t* number = a == "--seconds"     ? &o.seconds
                               : a == "--status"    ? &o.status_seconds
                               : a == "--cut-every" ? &o.cut_every
                               : a == "--spin-us"   ? &o.spin_us
                               : a == "--max-mb"    ? &o.max_megabytes
                               : a == "--ring-mb"   ? &o.ring_megabytes
                                                    : nullptr;
        if (number) {
            if (++i == argc) return false;
            const char* end = argv[i] + std::strlen(argv[i]);
            if (std::from_chars(argv[i], end, *number).ptr != end || *number < 0) return false;
        } else if (o.output.empty() && !a.starts_with("--")) {
            o.output = a;
        } else {
            return false;
        }
    }
    return !o.output.empty() && o.status_seconds > 0;
}
}  // namespace

int main(int argc, char** argv) {
    using namespace feed;
    Options o;
    if (!read_options(argc, argv, o)) {
        std::fprintf(stderr,
                     "record <output> [--seconds n] [--status seconds] [--spin-us n] [--max-mb n] [--ring-mb n]\n"
                     "                [--cut-every seconds]   cut a connection on purpose this often\n");
        return 2;
    }
    try {
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);
        std::signal(SIGPIPE, SIG_IGN);

        NetworkConfig config;
        config.feeds = public_feeds();
        config.cut_every_ns = o.cut_every * 1'000'000'000;
        std::string description = R"({"program":"exchange-feed-recorder","format":1,"start_mono_ns":)" + std::to_string(mono_now()) +
                                  R"(,"start_wall_ns":)" + std::to_string(wall_now()) + R"(,"cut_every_s":)" + std::to_string(o.cut_every) +
                                  R"(,"checkpoint_every":)" + std::to_string(checkpoint_every) + R"(,"feeds":[)";
        for (const FeedConfig& f : config.feeds)
            description += std::string(f.venue == Venue::binance ? "" : ",") + R"({"venue":")" + venue_names[static_cast<int>(f.venue)] +
                           R"(","url":"wss://)" + f.host + ":" + f.port + f.path + R"(","instrument":")" +
                           (f.venue == Venue::binance ? "BTCUSDT" : f.venue == Venue::okx ? "BTC-USDT" : "BTC/USDT") + R"("})";
        description += "]}";

        Writer writer(o.output, description);
        Ring from_network(static_cast<std::size_t>(o.ring_megabytes) << 20), to_disk(std::size_t{32} << 20);
        SnapshotWish wish;
        Status status;
        Engine engine;
        Network network(config, from_network, wish);
        BuilderOptions builder;
        builder.spin = std::chrono::microseconds(o.spin_us);
        std::atomic<std::uint64_t> written{0};
        std::atomic<bool> disk_done{false};
        std::exception_ptr failure;  // read only after the thread that sets it has finished

        std::thread disk([&] {
            Header h;
            std::string_view payload;
            std::int64_t flushed = mono_now();
            bool broken = false;
            while (true) {
                while (!to_disk.front(h, payload)) to_disk.wait(std::chrono::nanoseconds(0));
                const bool last = h.type == RecordType::stop;
                if (!broken) {
                    try {
                        writer.write(h, payload);
                        if (last || h.mono_ns - flushed > 1'000'000'000) {
                            writer.flush();
                            flushed = h.mono_ns;
                        }
                    } catch (...) {
                        failure = std::current_exception();
                        broken = true;  // keep emptying the ring so the other threads can finish
                        stop_requested.store(true);
                    }
                }
                to_disk.pop();
                written.store(writer.bytes(), std::memory_order_relaxed);
                if (last) break;
            }
            disk_done.store(true);
        });
        std::thread books([&] { build_books(from_network, &to_disk, engine, wish, status, builder); });
        std::thread net([&] { network.run(stop_requested); });

        const std::int64_t begin = mono_now();
        std::int64_t next = begin + o.status_seconds * 1'000'000'000;
        while (!disk_done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const std::int64_t t = mono_now();
            if (o.seconds && t - begin > o.seconds * 1'000'000'000) stop_requested.store(true);
            if (written.load(std::memory_order_relaxed) > static_cast<std::uint64_t>(o.max_megabytes) << 20) stop_requested.store(true);
            if (t < next) continue;
            next += o.status_seconds * 1'000'000'000;
            std::string line = std::to_string((t - begin) / 1'000'000'000) + " s";
            for (int v = 0; v < venue_count; ++v) {
                char text[160];
                std::snprintf(text, sizeof text, " | %s %s %llu msgs %.2f/%.2f gaps %llu", venue_names[v],
                              status.valid[v].load(std::memory_order_relaxed) ? "ok" : "NO BOOK",
                              static_cast<unsigned long long>(status.messages[v].load(std::memory_order_relaxed)),
                              static_cast<double>(status.bid[v].load(std::memory_order_relaxed)) / 1e8,
                              static_cast<double>(status.ask[v].load(std::memory_order_relaxed)) / 1e8,
                              static_cast<unsigned long long>(status.gaps[v].load(std::memory_order_relaxed)));
                line += text;
            }
            rusage use{};
            getrusage(RUSAGE_SELF, &use);
            std::printf("%s | dropped %llu | ring peak %llu kB | last %.1f us | %llu MB | memory %ld MB\n", line.c_str(),
                        static_cast<unsigned long long>(network.counters().dropped.load()),
                        static_cast<unsigned long long>(from_network.peak() / 1024),
                        status.last_book_ns.load(std::memory_order_relaxed) / 1e3,
                        static_cast<unsigned long long>(written.load() >> 20), use.ru_maxrss / 1024);
            std::fflush(stdout);
        }
        net.join();
        books.join();
        disk.join();
        if (failure) std::rethrow_exception(failure);
        std::printf("finished: %llu bytes, %llu dropped, %llu connections\n", static_cast<unsigned long long>(writer.bytes()),
                    static_cast<unsigned long long>(network.counters().dropped.load()),
                    static_cast<unsigned long long>(network.counters().connects.load()));
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
