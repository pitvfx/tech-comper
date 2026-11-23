#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

#include "tc/expr/filters.h"

using namespace tc::expr;
using Catch::Approx;

namespace {

const std::vector<Filter> kAll{Filter::Impulse, Filter::Bilinear, Filter::Cubic,    Filter::Keys,
                               Filter::Simon,   Filter::Rifman,   Filter::Mitchell, Filter::Parzen,
                               Filter::Notch,   Filter::Lanczos4, Filter::Lanczos6, Filter::Sinc4};

template <class T>
std::vector<T> weightsAt(Filter f, T u, std::int32_t& first) {
    std::vector<T> w(static_cast<std::size_t>(filterTaps(f)));
    first = filterWeights(f, u, w.data());
    return w;
}

}  // namespace

TEST_CASE("Filters: names and sizes", "[expr][filters]") {
    for (Filter f : kAll) {
        REQUIRE(parseFilter(filterName(f)) == f);
        CHECK(filterTaps(f) <= kMaxFilterTaps);
    }
    CHECK_FALSE(parseFilter("nope"));
    CHECK_FALSE(parseFilter(""));
    CHECK(filterTaps(Filter::Impulse) == 1);
    CHECK(filterTaps(Filter::Bilinear) == 2);
    CHECK(filterTaps(Filter::Mitchell) == 4);
    CHECK(filterTaps(Filter::Lanczos6) == 6);
    CHECK(filterTaps(Filter::Sinc4) == 8);
}

TEST_CASE("Filters: tap positions follow pixel centres at i + 0.5", "[expr][filters]") {
    std::int32_t first = 0;
    auto w = weightsAt(Filter::Bilinear, 10.5, first);  // exactly the centre of pixel 10
    CHECK(first == 10);
    CHECK(w == std::vector<double>{1.0, 0.0});
    w = weightsAt(Filter::Bilinear, 11.0, first);  // half way between pixels 10 and 11
    CHECK(first == 10);
    CHECK(w == std::vector<double>{0.5, 0.5});
    w = weightsAt(Filter::Bilinear, -3.2, first);  // negative: taps -4 (centre -3.5) and -3
    CHECK(first == -4);
    CHECK(w[0] == Approx(0.7));
    CHECK(w[1] == Approx(0.3));
    weightsAt(Filter::Mitchell, 10.75, first);
    CHECK(first == 9);  // 4 taps: 9, 10, 11, 12
    weightsAt(Filter::Sinc4, 10.75, first);
    CHECK(first == 7);  // 8 taps: 7 .. 14
    weightsAt(Filter::Impulse, 10.99, first);
    CHECK(first == 10);  // the pixel containing the point
    weightsAt(Filter::Impulse, -0.01, first);
    CHECK(first == -1);
    weightsAt(Filter::Bilinear, std::nan(""), first);
    CHECK(first == 0);  // NaN: the base tap saturates to 0, so first = 0 - r + 1 = 0
}

TEST_CASE("Filters: closed-form values", "[expr][filters]") {
    std::int32_t first = 0;
    // Catmull-Rom (keys) half way: -1/16, 9/16, 9/16, -1/16.
    auto w = weightsAt(Filter::Keys, 11.0, first);
    CHECK(w[0] == Approx(-0.0625));
    CHECK(w[1] == Approx(0.5625));
    CHECK(w[2] == Approx(0.5625));
    CHECK(w[3] == Approx(-0.0625));
    // Cubic B-spline (parzen) at a centre: 1/6, 4/6, 1/6, 0.
    w = weightsAt(Filter::Parzen, 10.5, first);
    CHECK(w[0] == Approx(1.0 / 6));
    CHECK(w[1] == Approx(4.0 / 6));
    CHECK(w[2] == Approx(1.0 / 6));
    CHECK(w[3] == Approx(0.0).margin(1e-15));
    // Mitchell at a centre: (1/18, 16/18, 1/18, 0).
    w = weightsAt(Filter::Mitchell, 10.5, first);
    CHECK(w[0] == Approx(1.0 / 18));
    CHECK(w[1] == Approx(16.0 / 18));
}

TEST_CASE("Filters: weights sum to 1; interpolating filters return the pixel at its centre", "[expr][filters]") {
    for (Filter f : kAll) {
        INFO(filterName(f));
        for (double u = -7.0; u < 7.0; u += 0.0625) {
            std::int32_t first = 0;
            const auto wd = weightsAt(f, u + 0.013, first);
            double sd = 0;
            for (double v : wd) sd += v;
            REQUIRE(sd == Approx(1.0).margin(1e-12));
            const auto wf = weightsAt(f, float(u + 0.013), first);
            float sf = 0;
            for (float v : wf) sf += v;
            REQUIRE(sf == Approx(1.0f).margin(1e-5));
        }
        const bool interpolating = f != Filter::Mitchell && f != Filter::Parzen && f != Filter::Notch;
        std::int32_t first = 0;
        const auto w = weightsAt(f, 20.5, first);
        const int r = filterRadius(f);
        const std::size_t centre = f == Filter::Impulse ? 0 : static_cast<std::size_t>(r - 1);
        CHECK(first + static_cast<std::int32_t>(centre) == 20);
        if (interpolating) {
            CHECK(w[centre] == Approx(1.0).margin(1e-12));
        } else {
            CHECK(w[centre] < 0.99);
        }
    }
}
