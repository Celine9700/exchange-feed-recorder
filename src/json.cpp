#include "json.hpp"

#include <limits>

namespace feed {
namespace {
bool digit(char c) { return c >= '0' && c <= '9'; }
bool hex(char c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
}  // namespace

bool JsonDoc::parse(std::string_view text) {
    nodes_.clear();
    text_ = text;
    at_ = 0;
    if (text.size() >= std::numeric_limits<std::uint32_t>::max()) return false;
    space();
    if (!value(0)) return false;
    space();
    return at_ == text_.size();
}

void JsonDoc::space() {
    while (at_ < text_.size()) {
        const char c = text_[at_];
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t') return;
        ++at_;
    }
}

std::uint32_t JsonDoc::add(JsonType type, std::size_t begin) {
    const auto index = static_cast<std::uint32_t>(nodes_.size());
    nodes_.push_back({type, false, static_cast<std::uint32_t>(begin), 0, index + 1});
    return index;
}

bool JsonDoc::string_body() {
    const std::uint32_t node = add(JsonType::string, at_);
    while (at_ < text_.size()) {
        const char c = text_[at_];
        if (c == '"') {
            nodes_[node].length = static_cast<std::uint32_t>(at_ - nodes_[node].begin);
            ++at_;
            return true;
        }
        if (static_cast<unsigned char>(c) < 0x20) return false;
        if (c == '\\') {
            nodes_[node].escaped = true;
            if (++at_ == text_.size()) return false;
            if (text_[at_] == 'u') {
                if (text_.size() - at_ < 5) return false;
                for (int i = 1; i <= 4; ++i)
                    if (!hex(text_[at_ + static_cast<std::size_t>(i)])) return false;
                at_ += 4;
            } else if (std::string_view("\"\\/bfnrt").find(text_[at_]) == std::string_view::npos) {
                return false;
            }
        }
        ++at_;
    }
    return false;
}

bool JsonDoc::number() {
    const std::uint32_t node = add(JsonType::number, at_);
    const auto digits = [this] {
        const std::size_t start = at_;
        while (at_ < text_.size() && digit(text_[at_])) ++at_;
        return at_ - start;
    };
    if (text_[at_] == '-') ++at_;
    if (at_ < text_.size() && text_[at_] == '0') ++at_;
    else if (digits() == 0) return false;
    if (at_ < text_.size() && text_[at_] == '.') {
        ++at_;
        if (digits() == 0) return false;
    }
    if (at_ < text_.size() && (text_[at_] == 'e' || text_[at_] == 'E')) {
        ++at_;
        if (at_ < text_.size() && (text_[at_] == '+' || text_[at_] == '-')) ++at_;
        if (digits() == 0) return false;
    }
    nodes_[node].length = static_cast<std::uint32_t>(at_ - nodes_[node].begin);
    return true;
}

bool JsonDoc::value(int depth) {
    if (depth > max_depth || at_ >= text_.size()) return false;
    const char c = text_[at_];
    if (c == '"') {
        ++at_;
        return string_body();
    }
    if (c == '-' || digit(c)) return number();
    if (c == '{' || c == '[') {
        const bool object = c == '{';
        const char close = object ? '}' : ']';
        const std::uint32_t node = add(object ? JsonType::object : JsonType::array, at_);
        ++at_;
        space();
        if (at_ < text_.size() && text_[at_] == close) {
            ++at_;
        } else {
            while (true) {
                space();
                if (object) {
                    if (at_ >= text_.size() || text_[at_] != '"') return false;
                    ++at_;
                    if (!string_body()) return false;
                    space();
                    if (at_ >= text_.size() || text_[at_] != ':') return false;
                    ++at_;
                    space();
                }
                if (!value(depth + 1)) return false;
                space();
                if (at_ >= text_.size()) return false;
                const char after = text_[at_++];
                if (after == close) break;
                if (after != ',') return false;
            }
        }
        nodes_[node].length = static_cast<std::uint32_t>(at_ - nodes_[node].begin);
        nodes_[node].next = static_cast<std::uint32_t>(nodes_.size());
        return true;
    }
    for (const std::string_view word : {"true", "false", "null"}) {
        if (text_.substr(at_, word.size()) != word) continue;
        const std::uint32_t node = add(word == "null" ? JsonType::null : JsonType::boolean, at_);
        nodes_[node].length = static_cast<std::uint32_t>(word.size());
        at_ += word.size();
        return true;
    }
    return false;
}

}  // namespace feed
