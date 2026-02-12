// Fault injection. A clean engine and a damaged one read the same recording side by side. The
// damaged one asks for snapshots as it would live and gets them built from the clean book. The
// rule under test: a book that says it is valid must equal the clean one.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "engine.hpp"

namespace feed {

// The clean book written as the venue would send it.
std::string snapshot_text(const Engine& engine, Venue venue, std::int64_t venue_ns);

}  // namespace feed
