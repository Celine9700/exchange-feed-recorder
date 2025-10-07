// The client half of RFC 6455 without any networking, so every rule can be tested on plain bytes.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace feed::ws {

enum class Op : std::uint8_t { continuation = 0, text = 1, binary = 2, close = 8, ping = 9, pong = 10 };

std::string base64(std::string_view bytes);
std::string accept_key(std::string_view key);  // what the server must answer to our key

// The request, and the check of the server's answer. Returns 0 while the answer is incomplete, its
// length once it is accepted, and -1 with a reason when it must be refused.
std::string upgrade_request(std::string_view host, std::string_view path, std::string_view key);
int check_upgrade(std::string_view received, std::string_view key, std::string& error);

// One whole frame. Clients must mask what they send, with a fresh unpredictable mask each time.
std::string encode(Op op, std::string_view payload, std::array<unsigned char, 4> mask);

bool valid_utf8(std::string_view text);

class Decoder {
public:
    explicit Decoder(std::size_t max_message) : max_message_(max_message) {}

    enum class Status { need_more, message, control, error };
    void feed(const char* data, std::size_t size);
    // Call until it returns need_more. The payload stays valid until the next call.
    Status next(Op& op, std::string_view& payload);
    const std::string& error() const { return error_; }
    std::uint16_t close_code() const { return close_code_; }  // the code to send back after an error

private:
    Status fail(std::uint16_t code, std::string why);
    std::size_t max_message_;
    std::string buffer_;
    std::size_t used_ = 0;
    std::string message_;        // fragments collected so far
    bool in_message_ = false;
    Op message_op_ = Op::text;
    std::string error_;
    std::uint16_t close_code_ = 0;
};

}  // namespace feed::ws
