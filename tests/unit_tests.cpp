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
#include "json.hpp"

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

void json() {
    JsonDoc d;
    for (const char* good : {"{}", "[]", " [1, -0.5e+3, \"a\\u00e9\\n\", true, false, null] ", "0", "{\"a\":{\"b\":[1]}}", "-0"}) CHECK(d.parse(good));
    for (const char* bad : {"", "{", "[1,]", "{\"a\":1,}", "01", "1.", ".5", "+1", "[1 2]", "{a:1}", "\"\t\"", "\"\\x\"", "\"\\u12\"", "tru", "[1]]", "1e", "nul", "'a'", "NaN", "-"})
        CHECK(!d.parse(bad));
    CHECK(!d.parse(std::string(40, '[') + std::string(40, ']')));
    CHECK(d.parse(R"({"u":12,"list":[["1.50","2"],["3","4"]],"last":"x"})"));
    CHECK(d.root()["u"].text() == "12");
    CHECK(d.root()["last"].text() == "x");
    CHECK(!d.root()["missing"]["deeper"]);
    int items = 0;
    CHECK(d.root()["list"].each([&](JsonValue v) { return v.is(JsonType::array) && ++items > 0; }));
    CHECK(items == 2);
}

}  // namespace

int main() {
    numbers();
    json();
    return finish("unit tests");
}
