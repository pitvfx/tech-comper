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

TEST_CASE("Filters: windowed sincs from three sines match the direct formula", "[expr][filters]") {
    // The weights use sin(pi (n + f)) = +-sin(pi f) and the window's angle addition (2026-11-28);
    // the direct formula, sin of every tap's distance, agrees within rounding.
    using tc::expr::Filter;
    for (const Filter f : {Filter::Lanczos4, Filter::Lanczos6, Filter::Sinc4}) {
        const int r = tc::expr::filterRadius(f), taps = 2 * r;
        const double a = tc::expr::sincLobes(f);
        for (int i = 0; i <= 1000; ++i) {
            const double frac = i / 1000.0 * 0.999;
            double w[tc::expr::kMaxFilterTaps], direct[tc::expr::kMaxFilterTaps], sum = 0.0;
            float wf[tc::expr::kMaxFilterTaps];
            tc::expr::filterWeights(f, 10.5 + frac, w);
            tc::expr::filterWeights(f, float(10.5 + frac), wf);
            for (int k = 0; k < taps; ++k) {
                const double x = k < r ? (r - 1 - k) + frac : (k - r + 1) - frac;
                const double px = tc::expr::kPi * x;
                direct[k] = x == 0.0 ? 1.0 : (std::sin(px) / px) * (std::sin(px / a) / (px / a));
                sum += direct[k];
            }
            for (int k = 0; k < taps; ++k) {
                INFO(tc::expr::filterName(f) << " frac " << frac << " tap " << k);
                CHECK(std::fabs(w[k] - direct[k] / sum) < 1e-13);
                CHECK(std::fabs(double(wf[k]) - direct[k] / sum) < 2e-6);
            }
        }
    }
    // Fractions near 0 and 1: finite weights summing to 1, tending to the pixel; a position just
    // below a centre whose fraction rounds to 1 in float gives that pixel exactly.
    for (const Filter f : {Filter::Lanczos4, Filter::Lanczos6, Filter::Sinc4}) {
        const int r = tc::expr::filterRadius(f);
        for (const double tiny : {1e-300, 1e-30, 1e-12, 1e-6}) {
            double w[tc::expr::kMaxFilterTaps], sum = 0.0;
            tc::expr::filterWeights(f, 10.5 + tiny, w);
            for (int k = 0; k < 2 * r; ++k) {
                REQUIRE(std::isfinite(w[k]));
                sum += w[k];
            }
            CHECK(sum == Approx(1.0).margin(1e-12));
            CHECK(w[r - 1] == Approx(1.0).margin(1e-5));
        }
        for (const float tiny : {1e-40f, 1e-30f, 1e-12f}) {
            float w[tc::expr::kMaxFilterTaps];
            tc::expr::filterWeights(f, 10.5f + tiny, w);  // rounds to 10.5: the pixel
            CHECK(w[r - 1] == 1.0f);
            tc::expr::filterWeights(f, 0.5f + tiny, w);  // fraction tiny but not 0
            for (int k = 0; k < 2 * r; ++k) REQUIRE(std::isfinite(w[k]));
            CHECK(w[r - 1] == Approx(1.0f).margin(1e-5));
            tc::expr::filterWeights(f, std::nextafter(0.5f, 0.0f), w);  // t = -2^-25: fraction rounds to 1.0f
            for (int k = 0; k < 2 * r; ++k) CHECK(w[k] == (k == r ? 1.0f : 0.0f));
        }
    }
    CHECK(tc::expr::sincPhase(2, 1, false) == 1.0);
    CHECK(tc::expr::sincPhase(2, 1, true) == 0.0);
    CHECK(tc::expr::sincPhase(3, 3, true) == -1.0);
    CHECK(tc::expr::sincPhase(4, 0, false) == 0.0);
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
