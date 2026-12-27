// The receiving side: one thread, nonblocking sockets and epoll, TLS with certificate and host
// name checks, one WebSocket per venue. It only ever reads public market data. The only things it
// sends are subscriptions, pings, pongs, closes and GET requests for public pages.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ring.hpp"

namespace feed {

struct FeedConfig {
    Venue venue = Venue::none;
    std::string host, port, path;
    std::string subscribe;                    // sent once connected, may be empty
    std::string resubscribe[2];               // leave and join the book channel again, when it needs a new snapshot
    std::string snapshot_host, snapshot_path; // REST book snapshot, only for Binance
    std::string metadata_host, metadata_path; // public description of the instrument
    std::string idle_ping;                    // text to send when quiet. Empty means a WebSocket ping
};

std::int64_t mono_now();
std::int64_t wall_now();

// Notices that the computer slept or this thread stood still. The monotonic clock stops during
// sleep, so timers based on it see nothing, but wall time jumps ahead of it. CLOCK_BOOTTIME should
// show a sleep too, but inside WSL it stops as well.
class SleepWatch {
public:
    static constexpr std::int64_t limit = 1'000'000'000;
    // Call often. True when more than a second passed unseen since the call before.
    bool slept(std::int64_t mono, std::int64_t wall) {
        const bool first = mono_ == 0;
        const std::int64_t moved = (wall - mono) - (wall_ - mono_), waited = mono - mono_;
        mono_ = mono;
        wall_ = wall;
        return !first && (moved > limit || moved < -limit || waited > limit);
    }

private:
    std::int64_t mono_ = 0, wall_ = 0;
};

struct NetworkConfig {
    std::vector<FeedConfig> feeds;
    std::string ca_file;                      // empty means the system's trusted certificates
    // Every venue normally sends something at least once a second. After three silent seconds the
    // connection counts as dead, because a book that is no longer updated must not stay valid.
    std::int64_t idle_ping_ns = 1'500'000'000;
    std::int64_t idle_close_ns = 3'000'000'000;
    std::int64_t first_backoff_ns = 500'000'000;
    std::int64_t max_backoff_ns = 30'000'000'000;
    std::function<std::int64_t()> wall_clock = wall_now;  // tests replace it to imitate a sleep
    std::int64_t cut_every_ns = 0;            // fault injection: cut one connection this often
};

struct NetworkCounters {
    std::atomic<std::uint64_t> received{0}, bytes{0}, dropped{0}, connects{0}, disconnects{0}, snapshots_requested{0};
};

struct SnapshotWish {
    std::atomic<bool> wanted[venue_count]{};  // set by the book builder
};

std::vector<FeedConfig> public_feeds();

class Network {
public:
    Network(NetworkConfig config, Ring& ring, const SnapshotWish& wish);
    ~Network();
    // Runs until stop turns true, then closes every connection and puts a stop record in the ring.
    void run(const std::atomic<bool>& stop);
    const NetworkCounters& counters() const { return counters_; }

private:
    struct Impl;
    NetworkCounters counters_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace feed
