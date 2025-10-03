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

}  // namespace feed::ws
