// Strict JSON reader. It checks the whole text against RFC 8259 and keeps every number as text,
// because prices must never pass through a floating-point value.
#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

namespace feed {

enum class JsonType : std::uint8_t { object, array, string, number, boolean, null };

struct JsonNode {
    JsonType type;
    bool escaped;           // a string holding a backslash, left undecoded
    std::uint32_t begin;    // text position (strings without their quotes)
    std::uint32_t length;
    std::uint32_t next;     // index of the node after this value
};

class JsonDoc;

class JsonValue {
public:
    JsonValue() = default;
    JsonValue(const JsonDoc* doc, std::uint32_t at) : doc_(doc), at_(at) {}
    explicit operator bool() const { return doc_ != nullptr; }
    bool is(JsonType type) const;
    std::string_view text() const;             // number, string or literal text
    JsonValue operator[](std::string_view key) const;
    template <class F> bool each(F&& f) const; // array items, stops when f returns false

private:
    const JsonDoc* doc_ = nullptr;
    std::uint32_t at_ = 0;
};

class JsonDoc {
public:
    // The text must outlive the document. Returns false for anything that is not one valid value.
    bool parse(std::string_view text);
    JsonValue root() const { return {this, 0}; }

private:
    friend class JsonValue;
    static constexpr int max_depth = 32;
    bool value(int depth);
    bool string_body();
    bool number();
    void space();
    std::uint32_t add(JsonType type, std::size_t begin);

    std::string_view text_;
    std::size_t at_ = 0;
    std::vector<JsonNode> nodes_;
};

inline bool JsonValue::is(JsonType type) const { return doc_ && doc_->nodes_[at_].type == type; }

inline std::string_view JsonValue::text() const {
    if (!doc_) return {};
    const JsonNode& n = doc_->nodes_[at_];
    return doc_->text_.substr(n.begin, n.length);
}

inline JsonValue JsonValue::operator[](std::string_view key) const {
    if (!is(JsonType::object)) return {};
    const std::uint32_t end = doc_->nodes_[at_].next;
    for (std::uint32_t i = at_ + 1; i < end; i = doc_->nodes_[i + 1].next) {
        const JsonNode& n = doc_->nodes_[i];
        if (!n.escaped && doc_->text_.substr(n.begin, n.length) == key) return {doc_, i + 1};
    }
    return {};
}

template <class F> bool JsonValue::each(F&& f) const {
    if (!is(JsonType::array)) return false;
    const std::uint32_t end = doc_->nodes_[at_].next;
    for (std::uint32_t i = at_ + 1; i < end; i = doc_->nodes_[i].next)
        if (!f(JsonValue{doc_, i})) return false;
    return true;
}

}  // namespace feed
