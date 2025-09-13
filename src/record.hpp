// The recording format, version 1. All integers are little-endian.
//
// File:    "FEEDREC1", u32 version, u32 length of a JSON description, the description, its u32 CRC32.
// Record:  the 72 bytes of Header below, then `size` bytes of payload.
// The CRC32 covers the header after the crc field, then the payload.
#pragma once
#include <bit>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "number.hpp"

namespace feed {

static_assert(std::endian::native == std::endian::little, "the format is written on little-endian machines");

enum class Venue : std::uint8_t { binance = 0, okx = 1, kraken = 2, none = 255 };
inline constexpr int venue_count = 3;
inline constexpr const char* venue_names[venue_count] = {"binance", "okx", "kraken"};

enum class RecordType : std::uint8_t {
    message = 1,     // one complete WebSocket text message, exactly as received
    snapshot = 2,    // body of a REST book snapshot
    metadata = 3,    // body of a REST instrument description
    connected = 4,
    disconnected = 5,
    dropped = 6,     // the ring was full: `seq_a` messages of this venue were lost here
    checkpoint = 7,  // hash of every book after the records before it
    interval = 8,    // one finished period without a usable book
    stop = 9,
};

enum RecordFlag : std::uint8_t { injected = 1 };  // set on every fault made on purpose

struct Header {
    std::uint32_t magic;      // 0x31434552, "REC1"
    std::uint32_t crc;
    std::uint32_t size;
    RecordType type;
    Venue venue;
    std::uint8_t kind;        // MessageKind found by the book builder
    std::uint8_t flags;
    std::uint32_t connection; // counts up with every connection made
    std::uint32_t book_ns;    // receipt to finished book, 0xFFFFFFFF when longer than 4.29 s
    std::uint64_t index;
    std::int64_t mono_ns;     // CLOCK_MONOTONIC when the bytes were ready to read
    std::int64_t wall_ns;     // CLOCK_REALTIME at the same moment
    std::int64_t venue_ns;    // the venue's own event time, 0 when the message has none
    std::int64_t seq_a;       // Binance U, OKX prevSeqId, first trade id
    std::int64_t seq_b;       // Binance u, OKX seqId, last trade id, Kraken checksum
};
static_assert(sizeof(Header) == 72);
inline constexpr std::uint32_t record_magic = 0x31434552U;
inline constexpr std::uint32_t format_version = 1;
inline constexpr std::uint32_t max_payload = 8U << 20;

inline std::uint32_t record_crc(const Header& h, std::string_view payload) {
    const auto* p = reinterpret_cast<const char*>(&h);
    return crc32(payload.data(), payload.size(), crc32(p + 8, sizeof(Header) - 8));
}

class Writer {
public:
    Writer(const std::string& path, std::string_view description);
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    void write(Header h, std::string_view payload);  // fills in magic, size and crc
    void flush();
    std::uint64_t bytes() const { return bytes_; }

private:
    std::FILE* file_;
    std::uint64_t bytes_ = 0;
};

enum class ReadStatus { record, end, truncated, corrupt };

// Reads from a file or from standard input ("-"). After damage it searches for the next record
// whose checksum holds and reports how many bytes it had to skip.
class Reader {
public:
    explicit Reader(const std::string& path);
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ReadStatus next(Header& h, std::string_view& payload);
    const std::string& description() const { return description_; }
    std::uint64_t skipped() const { return skipped_; }

private:
    bool fill(std::size_t need);
    std::FILE* file_;
    std::vector<char> buffer_;
    std::size_t begin_ = 0, end_ = 0;
    std::uint64_t skipped_ = 0;
    std::string description_;
};

}  // namespace feed
