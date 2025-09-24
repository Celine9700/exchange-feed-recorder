// A bounded queue between exactly one writing thread and one reading thread, without locks.
// All memory is allocated once. Messages run from 100 bytes to 400 kB, so each takes as many
// 64-byte slots as it needs instead of one slot sized for the largest.
#pragma once
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>

#include "record.hpp"

namespace feed {

class Ring {
public:
    explicit Ring(std::size_t capacity)
        : capacity_(capacity), data_(static_cast<char*>(::operator new(capacity, std::align_val_t{slot}))) {
        if (!std::has_single_bit(capacity) || capacity < 1024) throw std::invalid_argument("ring capacity");
        std::memset(data_.get(), 0, capacity);  // touch every page now, not while receiving
    }

    // Writer side. Returns false, and changes nothing, when there is no room.
    bool push(const Header& h, std::string_view payload) {
        const std::size_t need = round_up(sizeof(Header) + payload.size());
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::size_t at = head & (capacity_ - 1);
        const std::size_t gap = at + need > capacity_ ? capacity_ - at : 0;  // a message never wraps
        if (gap + need > capacity_) return false;
        if (head + gap + need - tail_seen_ > capacity_) {
            tail_seen_ = tail_.load(std::memory_order_acquire);
            if (head + gap + need - tail_seen_ > capacity_) return false;
        }
        if (gap) std::memcpy(data_.get() + at, &skip_mark, sizeof skip_mark);
        Header stored = h;
        stored.magic = record_magic;
        stored.size = static_cast<std::uint32_t>(payload.size());
        char* to = data_.get() + (gap ? 0 : at);
        std::memcpy(to, &stored, sizeof stored);
        if (!payload.empty()) std::memcpy(to + sizeof stored, payload.data(), payload.size());
        head_.store(head + gap + need, std::memory_order_release);
        head_.notify_one();
        const std::uint64_t used = head + gap + need - tail_.load(std::memory_order_relaxed);
        if (used > peak_.load(std::memory_order_relaxed)) peak_.store(used, std::memory_order_relaxed);
        return true;
    }

    // Reader side. The payload stays valid until pop().
    bool front(Header& h, std::string_view& payload) {
        std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_seen_) {
            head_seen_ = head_.load(std::memory_order_acquire);
            if (tail == head_seen_) return false;
        }
        std::size_t at = tail & (capacity_ - 1);
        std::uint32_t mark;
        std::memcpy(&mark, data_.get() + at, sizeof mark);
        if (mark == skip_mark) {
            tail += capacity_ - at;
            tail_.store(tail, std::memory_order_release);
            at = 0;
        }
        std::memcpy(&h, data_.get() + at, sizeof h);
        payload = {data_.get() + at + sizeof h, h.size};
        next_ = tail + round_up(sizeof h + h.size);
        return true;
    }
    void pop() { tail_.store(next_, std::memory_order_release); }

    // Looks for a message for `spin`, then sleeps until the writer adds one.
    void wait(std::chrono::nanoseconds spin) {
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const auto until = std::chrono::steady_clock::now() + spin;
        do {
            for (int i = 0; i < 64; ++i)
                if (head_.load(std::memory_order_acquire) != tail) return;
        } while (std::chrono::steady_clock::now() < until);
        head_.wait(tail, std::memory_order_acquire);
    }

    std::uint64_t used() const {
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        return head_.load(std::memory_order_acquire) - tail;
    }
    std::uint64_t peak() const { return peak_.load(std::memory_order_relaxed); }
    std::size_t capacity() const { return capacity_; }

private:
    static constexpr std::size_t slot = 64;
    static constexpr std::uint32_t skip_mark = 0xFFFFFFFFU;
    static std::size_t round_up(std::size_t n) { return (n + slot - 1) & ~(slot - 1); }
    struct Free {
        void operator()(char* p) const { ::operator delete(p, std::align_val_t{slot}); }
    };

    std::size_t capacity_;
    std::unique_ptr<char, Free> data_;
    // Each side's counters sit on their own cache lines so the threads do not slow each other down.
    alignas(64) std::atomic<std::uint64_t> head_{0};
    std::uint64_t tail_seen_ = 0;
    std::atomic<std::uint64_t> peak_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    std::uint64_t head_seen_ = 0;
    std::uint64_t next_ = 0;
};

}  // namespace feed
