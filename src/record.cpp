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

}  // namespace feed
