// Fault injection. A clean engine and a damaged one read the same recording side by side. The
// damaged one asks for snapshots as it would live and gets them built from the clean book. The
// rule under test: a book that says it is valid must equal the clean one.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "engine.hpp"

namespace feed {

enum class Fault { none, duplicate, reorder, drop, delay, corrupt, truncate, reconnect, ring_loss };
const char* fault_name(Fault f);

struct Recorded {
    Header h;
    std::string payload;
};

struct FaultResult {
    std::uint64_t injected = 0;             // faults made
    std::uint64_t noticed = 0;              // times the damaged book turned itself off
    std::uint64_t wrong_top = 0;            // messages after which a "valid" book had a wrong top ten
    std::uint64_t wrong_deep = 0;           // the same for any deeper level
    std::uint64_t compared = 0;             // messages after which both books were valid at the same update
    std::vector<std::int64_t> off_ns;       // how long each of those periods lasted
};

// Damages one venue's depth messages, one every `every`, chosen by `seed`.
// A snapshot answer arrives `answer_ns` after it was asked for.
FaultResult run_faults(const std::vector<Recorded>& records, Venue venue, Fault fault, std::uint64_t every, std::uint64_t seed,
                       std::int64_t answer_ns);

// The clean book written as the venue would send it.
std::string snapshot_text(const Engine& engine, Venue venue, std::int64_t venue_ns);

}  // namespace feed
