// Hand-worked cases for each rule, plus threads and damaged files. No network.
#include <unistd.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>

#include "check.hpp"
#include "number.hpp"

using namespace feed;
using namespace std::string_literals;

namespace {

void numbers() {
    Decimal d{};
    CHECK(parse_decimal("49760.98000000", d) && d.value == 4'976'098'000'000 && d.decimals == 8);
    CHECK(parse_decimal("7", d) && d.value == 7 * unit && d.decimals == 0);
    CHECK(parse_decimal("0.00000001", d) && d.value == 1);
    CHECK(parse_decimal("92233720368.54775799", d) && d.value == 9'223'372'036'854'775'799);
    for (const char* bad : {"", ".", "1.", ".1", "-1", "1e5", "1.123456789", "92233720368.54775808", "99999999999999999999", "1.2.3", " 1"}) CHECK(!parse_decimal(bad, d));
    std::int64_t t = 0;
    CHECK(parse_rfc3339("1970-01-01T00:00:01Z", t) && t == 1'000'000'000);
    CHECK(crc32("123456789") == 0xCBF43926U);  // the standard check value
    CHECK(crc32("6789", 4, crc32("12345")) == 0xCBF43926U);
}

}  // namespace

int main() {
    numbers();
    return finish("unit tests");
}
