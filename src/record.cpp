#include "record.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>

namespace feed {
namespace {
constexpr std::string_view file_magic = "FEEDREC1";
[[noreturn]] void fail(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}
}  // namespace

Writer::Writer(const std::string& path, std::string_view description) : file_(std::fopen(path.c_str(), "wbx")) {
    if (!file_) fail("cannot create " + path);
    std::setvbuf(file_, nullptr, _IOFBF, 1 << 20);
    const std::uint32_t head[2] = {format_version, static_cast<std::uint32_t>(description.size())};
    const std::uint32_t crc = crc32(description);
    if (std::fwrite(file_magic.data(), 1, 8, file_) != 8 || std::fwrite(head, 1, 8, file_) != 8 ||
        std::fwrite(description.data(), 1, description.size(), file_) != description.size() ||
        std::fwrite(&crc, 1, 4, file_) != 4)
        fail("cannot write the file header");
    bytes_ = 20 + description.size();
}

Writer::~Writer() { std::fclose(file_); }

void Writer::write(Header h, std::string_view payload) {
    h.magic = record_magic;
    h.size = static_cast<std::uint32_t>(payload.size());
    h.crc = record_crc(h, payload);
    if (std::fwrite(&h, sizeof h, 1, file_) != 1 ||
        std::fwrite(payload.data(), 1, payload.size(), file_) != payload.size())
        fail("cannot write a record");
    bytes_ += sizeof h + payload.size();
}

void Writer::flush() {
    if (std::fflush(file_) != 0) fail("cannot flush the recording");
}

Reader::Reader(const std::string& path)
    : file_(path == "-" ? stdin : std::fopen(path.c_str(), "rb")), buffer_(std::size_t{1} << 20) {
    if (!file_) fail("cannot open " + path);
    try {
        if (!fill(16) || std::string_view(buffer_.data(), 8) != file_magic)
            throw std::runtime_error("not a recording: " + path);
        std::uint32_t head[2];
        std::memcpy(head, buffer_.data() + 8, 8);
        if (head[0] != format_version) throw std::runtime_error("unknown recording version");
        if (head[1] > max_payload || !fill(20 + std::size_t{head[1]}))
            throw std::runtime_error("the file header is cut short");
        description_.assign(buffer_.data() + 16, head[1]);
        std::uint32_t crc;
        std::memcpy(&crc, buffer_.data() + 16 + head[1], 4);
        if (crc != crc32(description_)) throw std::runtime_error("the file header is damaged");
        begin_ = 20 + head[1];
    } catch (...) {
        if (file_ != stdin) std::fclose(file_);
        throw;
    }
}

Reader::~Reader() {
    if (file_ != stdin) std::fclose(file_);
}

// Makes at least `need` bytes available from begin_, if the file has them.
bool Reader::fill(std::size_t need) {
    if (end_ - begin_ >= need) return true;
    std::memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
    end_ -= begin_;
    begin_ = 0;
    if (buffer_.size() < need) buffer_.resize(need + (std::size_t{1} << 20));
    while (end_ < need) {
        const std::size_t got = std::fread(buffer_.data() + end_, 1, buffer_.size() - end_, file_);
        if (got == 0) return false;
        end_ += got;
    }
    return true;
}

ReadStatus Reader::next(Header& h, std::string_view& payload) {
    std::uint64_t skipped = 0;
    bool cut = false;
    while (true) {
        if (!fill(sizeof(Header))) {
            // Bytes that never form a whole record are a cut tail, unless damage came before them.
            const bool rest = end_ != begin_;
            skipped += end_ - begin_;
            begin_ = end_;
            skipped_ += skipped;
            return rest || cut || skipped ? ReadStatus::truncated : ReadStatus::end;
        }
        std::memcpy(&h, buffer_.data() + begin_, sizeof h);
        if (h.magic == record_magic && h.size <= max_payload) {
            if (fill(sizeof h + h.size)) {
                payload = {buffer_.data() + begin_ + sizeof h, h.size};
                if (record_crc(h, payload) == h.crc) {
                    if (skipped) {
                        // Report the damage first. The good record is returned by the next call.
                        skipped_ += skipped;
                        return ReadStatus::corrupt;
                    }
                    begin_ += sizeof h + h.size;
                    return ReadStatus::record;
                }
            } else {
                cut = true;
            }
        }
        ++begin_;
        ++skipped;
    }
}

}  // namespace feed
