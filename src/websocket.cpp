#include "websocket.hpp"

#include <openssl/evp.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace feed::ws {
namespace {
bool same_word(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}
constexpr std::size_t max_headers = 16384;
}  // namespace

std::string base64(std::string_view bytes) {
    std::string out(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                  reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(n));
    return out;
}

std::string accept_key(std::string_view key) {
    const std::string text = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest);
    return base64({reinterpret_cast<const char*>(digest), sizeof digest});
}

std::string upgrade_request(std::string_view host, std::string_view path, std::string_view key) {
    std::string r = "GET ";
    r.append(path).append(" HTTP/1.1\r\nHost: ").append(host);
    r += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nUser-Agent: feed-recorder/1.0\r\n";
    r.append("Sec-WebSocket-Key: ").append(key).append("\r\n\r\n");
    return r;
}

int check_upgrade(std::string_view received, std::string_view key, std::string& error) {
    const std::size_t end = received.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        if (received.size() <= max_headers) return 0;
        error = "the answer has no end";
        return -1;
    }
    std::string_view head = received.substr(0, end);
    const std::size_t line = head.find("\r\n");
    const std::string_view status = head.substr(0, line);
    if (!status.starts_with("HTTP/1.1 101")) {
        error = "refused: " + std::string(status.substr(0, 80));
        return -1;
    }
    bool upgrade = false, connection = false, accepted = false;
    head = line == std::string_view::npos ? std::string_view{} : head.substr(line + 2);
    while (!head.empty()) {
        const std::size_t stop = head.find("\r\n");
        const std::string_view field = head.substr(0, stop);
        head = stop == std::string_view::npos ? std::string_view{} : head.substr(stop + 2);
        const std::size_t colon = field.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view name = field.substr(0, colon), value = trim(field.substr(colon + 1));
        if (same_word(name, "upgrade")) upgrade = same_word(value, "websocket");
        if (same_word(name, "connection")) connection = same_word(value, "upgrade");
        if (same_word(name, "sec-websocket-accept")) accepted = value == accept_key(key);
        if (same_word(name, "sec-websocket-extensions")) {
            error = "the server chose an extension that was not offered";
            return -1;
        }
    }
    if (!upgrade || !connection || !accepted) {
        error = "the upgrade answer does not match the request";
        return -1;
    }
    return static_cast<int>(end + 4);
}

std::string encode(Op op, std::string_view payload, std::array<unsigned char, 4> mask) {
    std::string out;
    out += static_cast<char>(0x80U | static_cast<unsigned>(op));
    const std::size_t n = payload.size();
    if (n < 126) {
        out += static_cast<char>(0x80U | n);
    } else {
        const int bytes = n < 65536 ? 2 : 8;
        out += static_cast<char>(0x80U | (bytes == 2 ? 126U : 127U));
        for (int i = bytes - 1; i >= 0; --i) out += static_cast<char>((n >> (8 * i)) & 0xFFU);
    }
    for (const unsigned char m : mask) out += static_cast<char>(m);
    for (std::size_t i = 0; i < n; ++i) out += static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % 4]);
    return out;
}

bool valid_utf8(std::string_view text) {
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    const unsigned char* const end = p + text.size();
    while (p < end) {
        if (end - p >= 8) {
            std::uint64_t word;
            std::memcpy(&word, p, 8);
            if ((word & 0x8080808080808080ULL) == 0) {
                p += 8;
                continue;
            }
        }
        const unsigned c = *p++;
        if (c < 0x80) continue;
        const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
        if (c < 0xC2 || c > 0xF4 || end - p < more) return false;
        unsigned code = c & (0x3FU >> more);
        for (int i = 0; i < more; ++i, ++p) {
            if ((*p & 0xC0U) != 0x80U) return false;
            code = (code << 6) | (*p & 0x3FU);
        }
        if ((more == 2 && (code < 0x800 || (code >= 0xD800 && code < 0xE000))) ||
            (more == 3 && (code < 0x10000 || code > 0x10FFFF)))
            return false;
    }
    return true;
}

void Decoder::feed(const char* data, std::size_t size) {
    if (used_ == buffer_.size()) {
        buffer_.clear();
        used_ = 0;
    } else if (used_ > 65536) {
        buffer_.erase(0, used_);
        used_ = 0;
    }
    buffer_.append(data, size);
}

Decoder::Status Decoder::fail(std::uint16_t code, std::string why) {
    close_code_ = code;
    error_ = std::move(why);
    return Status::error;
}

Decoder::Status Decoder::next(Op& op, std::string_view& payload) {
    while (true) {
        if (close_code_) return Status::error;
        const auto* p = reinterpret_cast<const unsigned char*>(buffer_.data()) + used_;
        const std::size_t have = buffer_.size() - used_;
        if (have < 2) return Status::need_more;
        const bool fin = p[0] & 0x80U;
        const auto code = static_cast<std::uint8_t>(p[0] & 0x0FU);
        if (p[0] & 0x70U) return fail(1002, "a reserved bit is set");
        if (code > 10 || (code > 2 && code < 8)) return fail(1002, "unknown frame type");
        if (p[1] & 0x80U) return fail(1002, "the server masked a frame");
        std::uint64_t size = p[1] & 0x7FU;
        std::size_t head = 2;
        if (size >= 126) {
            const std::size_t extra = size == 126 ? 2 : 8;
            if (have < 2 + extra) return Status::need_more;
            size = 0;
            for (std::size_t i = 0; i < extra; ++i) size = (size << 8) | p[2 + i];
            head += extra;
            if (size < (extra == 2 ? 126U : 65536U)) return fail(1002, "a length is not in its shortest form");
        }
        const bool control = code >= 8;
        if (control && (!fin || size > 125)) return fail(1002, "a control frame is split or too long");
        // Refuse a large frame from its header, before storing any of it.
        if (size > max_message_ || (!control && message_.size() + size > max_message_)) return fail(1009, "message too large");
        if (have < head + size) return Status::need_more;
        const std::string_view body(buffer_.data() + used_ + head, static_cast<std::size_t>(size));
        used_ += head + static_cast<std::size_t>(size);
        op = static_cast<Op>(code);
        if (control) {
            payload = body;
            return Status::control;
        }
        if ((op == Op::continuation) != in_message_) return fail(1002, "a fragment is out of place");
        if (op != Op::continuation) {
            message_op_ = op;
            if (fin) {
                payload = body;
                if (op == Op::text && !valid_utf8(body)) return fail(1007, "text is not UTF-8");
                return Status::message;
            }
            message_.assign(body);
            in_message_ = true;
            continue;
        }
        message_.append(body);
        if (!fin) continue;
        in_message_ = false;
        op = message_op_;
        // Move the finished message aside so the next one starts from an empty size.
        buffer_.replace(0, used_, message_);
        used_ = message_.size();
        message_.clear();
        payload = std::string_view(buffer_.data(), used_);
        if (op == Op::text && !valid_utf8(payload)) return fail(1007, "text is not UTF-8");
        return Status::message;
    }
}

}  // namespace feed::ws
