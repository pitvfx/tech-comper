// tc::core::parseDouble against std::from_chars (libstdc++ here): the same results for the forms
// the project reads. Underflow is the one difference (accepted here, out of range in from_chars).
#include <catch2/catch_test_macros.hpp>

#include <charconv>
#include <clocale>
#include <cstdlib>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>

#include "tc/core/parse_double.h"

namespace {

// Apple's libc++ has no from_chars(double) before macOS 15 (the reason parseDouble exists): nothing to compare
// against there, so the comparison runs with libstdc++ and MSVC only.
#if defined(_LIBCPP_VERSION)
void same(std::string_view) { SKIP("no std::from_chars(double) in this libc++"); }
#else
void same(std::string_view text) {
    double a = -7.0, b = -7.0;
    const char* end = text.data() + text.size();
    const auto ra = std::from_chars(text.data(), end, a);
    const auto rb = tc::core::parseDouble(text.data(), end, b);
    INFO("text: " << text);
    CHECK((ra.ec == std::errc()) == (rb.ec == std::errc()));
    CHECK(ra.ptr == rb.ptr);
    if (ra.ec == std::errc()) CHECK(a == b);
    if (rb.ec != std::errc()) CHECK(b == -7.0);  // unchanged on failure
}
#endif

}  // namespace

TEST_CASE("parseDouble reads the numbers from_chars reads, the same way", "[core][parse]") {
    for (const char* t : {"0", "1", "-1.5", "1e10", "1E+10", "1e-5", "2.5e-3", ".5", "1.", "123456789012345678",
                          "0.1", "1e308", "3.14159265358979323846", "1e1"}) {
        same(t);
    }
}

TEST_CASE("parseDouble stops where from_chars does, and refuses what it refuses", "[core][parse]") {
    for (const char* t : {"1e", "1.2.3", "1e5e5", "1x", "--1", "1-", "+1", " 1", "\t1", "", "-", "e5", "."}) same(t);
}

TEST_CASE("parseDouble: overflow is out of range and leaves the value alone", "[core][parse]") {
    double v = 42.0;
    const std::string big = "1e500";
    const auto r = tc::core::parseDouble(big.data(), big.data() + big.size(), v);
    CHECK(r.ec == std::errc::result_out_of_range);
    CHECK(v == 42.0);
}

TEST_CASE("parseDouble: underflow is accepted (a value near zero)", "[core][parse]") {
    double v = 1.0;
    const std::string tiny = "1e-400";
    const auto r = tc::core::parseDouble(tiny.data(), tiny.data() + tiny.size(), v);
    CHECK(r.ec == std::errc());
    CHECK(v == 0.0);
}

TEST_CASE("parseDouble reads '.' in a locale with a decimal comma", "[core][parse]") {
    // Qt sets the C locale from the environment: a German locale reads "0.5" as 0 with strtod.
    const std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    const char* comma = nullptr;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "de_DE"})
        if ((comma = std::setlocale(LC_NUMERIC, name))) break;
    if (!comma) {
        std::setlocale(LC_NUMERIC, saved.c_str());
        SKIP("no decimal-comma locale installed");
    }
    const std::pair<const char*, double> cases[] = {{"0.5", 0.5}, {"0.25", 0.25}, {"0.125", 0.125}, {"1.5e3", 1500.0}};
    for (const auto& [t, expected] : cases) {
        double v = 0.0;
        const std::string text = t;
        const auto r = tc::core::parseDouble(text.data(), text.data() + text.size(), v);
        INFO("text: " << t);
        CHECK(r.ec == std::errc());
        CHECK(v == expected);
    }
    std::setlocale(LC_NUMERIC, saved.c_str());
}
