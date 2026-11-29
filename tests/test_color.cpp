#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <functional>
#include <random>
#include <cmath>
#include <vector>

#include "tc/color/color.h"
#include "tc/render/evaluator.h"

using tc::color::Config;

TEST_CASE("Colour: the built-in sRGB config", "[color]") {
    const auto c = Config::builtinSrgb();
    CHECK(c->isBuiltin());
    CHECK(c->workingSpace() == "linear");
    CHECK(c->autoSpace(true) == "linear");
    CHECK(c->autoSpace(false) == "sRGB");
    CHECK(c->displays() == std::vector<std::string>{"sRGB"});
    CHECK(c->views("sRGB") == std::vector<std::string>{"Standard"});
    float r[2] = {0.5f, 1.0f}, g[2] = {0.0f, 0.04f}, b[2] = {0.25f, 0.8f};
    c->processor("sRGB", "linear").apply(r, g, b, 2);
    CHECK(std::fabs(r[0] - 0.2140411f) < 1e-6f);
    CHECK(r[1] == 1.0f);
    CHECK(std::fabs(g[1] - 0.04f / 12.92f) < 1e-7f);
    c->processor("linear", "sRGB").apply(r, g, b, 2);
    CHECK(std::fabs(r[0] - 0.5f) < 1e-6f);
    CHECK(c->processor("linear", "scene_linear").isNoOp());
    CHECK_THROWS(c->processor("ACEScg", "linear"));
    CHECK_FALSE(c->displayProcessor("sRGB", "Standard").isNoOp());
}

TEST_CASE("Colour: OCIO's built-in config, conversions, planar = packed, threads", "[color]") {
    if (!tc::color::kOcioAvailable) {
        SUCCEED("built without OpenColorIO");
        return;
    }
    std::string error;
    const auto c = Config::load("ocio://default", error);
    INFO(error);
    REQUIRE(c);
    CHECK_FALSE(c->isBuiltin());
    CHECK(c->workingSpace() == "ACEScg");
    CHECK(c->autoSpace(true) == "ACEScg");
    CHECK(c->autoSpace(false) == "sRGB Encoded Rec.709 (sRGB)");
    CHECK(c->hasColorSpace("ACES2065-1"));
    CHECK_FALSE(c->hasColorSpace("nope"));
    CHECK(c->isData("Raw"));
    CHECK(c->defaultDisplay() == "sRGB - Display");
    const auto views = c->views("sRGB - Display");
    CHECK(std::find(views.begin(), views.end(), "Un-tone-mapped") != views.end());
    CHECK_THROWS_WITH(c->processor("nope", "ACEScg"), "no colorspace 'nope' in the OCIO config ocio://default");
    CHECK(c->processor("ACEScg", "scene_linear").isNoOp());
    // The sRGB curve, as OCIO defines it.
    float r[1] = {0.5f}, g[1] = {0.5f}, b[1] = {0.5f};
    c->processor("sRGB Encoded Rec.709 (sRGB)", "Linear Rec.709 (sRGB)").apply(r, g, b, 1);
    CHECK(std::fabs(r[0] - 0.2140411f) < 1e-5f);
    // Planar rows equal pixel by pixel, and the same from many threads (the same row pieces).
    constexpr int n = 4096;
    std::vector<float> R(n), G(n), B(n);
    for (int i = 0; i < n; ++i) R[i] = float(i) / n * 4.0f - 0.5f, G[i] = float(i % 97) / 97.0f, B[i] = float(n - i) / n;
    const auto toDisplay = c->displayProcessor("sRGB - Display", "ACES 1.0 - SDR Video");
    CHECK_FALSE(toDisplay.isNoOp());
    std::vector<float> r1 = R, g1 = G, b1 = B;
    toDisplay.apply(r1.data(), g1.data(), b1.data(), n);
    for (int i = 0; i < n; i += 37) {
        float pr = R[i], pg = G[i], pb = B[i];
        toDisplay.apply(&pr, &pg, &pb, 1);
        // OCIO's vector and scalar code may differ in the last bits.
        REQUIRE(std::fabs(pr - r1[i]) <= 1e-6f * std::max(1.0f, std::fabs(r1[i])));
        REQUIRE(std::fabs(pg - g1[i]) <= 1e-6f * std::max(1.0f, std::fabs(g1[i])));
        REQUIRE(std::fabs(pb - b1[i]) <= 1e-6f * std::max(1.0f, std::fabs(b1[i])));
    }
    tc::render::TileCache cache(1 << 20);
    tc::render::Evaluator ev(cache);
    std::vector<float> r2 = R, g2 = G, b2 = B;
    ev.parallelFor(n / 64, [&](int k) { toDisplay.apply(r2.data() + k * 64, g2.data() + k * 64, b2.data() + k * 64, 64); });
    CHECK(r2 == r1);
    CHECK(g2 == g1);
    CHECK(b2 == b1);
    CHECK(c->id() != Config::builtinSrgb()->id());
}

TEST_CASE("Colour: a display transform baked into a 129^3 LUT, against the exact one", "[color]") {
    if (!tc::color::kOcioAvailable) {
        SUCCEED("built without OpenColorIO");
        return;
    }
    // The shaper round-trips over its range.
    for (float v : {-0.005f, 0.0f, 0.001f, 0.0078125f, 0.18f, 1.0f, 16.0f, 1000.0f, 60000.0f})
        CHECK(std::fabs(tc::color::lutShaperInverse(tc::color::lutShaper(v)) - v) <= 1e-5f * std::max(1.0f, std::fabs(v)));
    std::string error;
    const auto c = Config::load("ocio://default", error);
    REQUIRE(c);
    tc::render::TileCache cache(1 << 20);
    tc::render::Evaluator ev(cache);
    auto parallel = [&](int n, const std::function<void(int)>& body) { ev.parallelFor(n, body); };
    for (const char* view : {"ACES 1.0 - SDR Video", "Un-tone-mapped"}) {
        INFO(view);
        const auto exact = c->displayProcessor("sRGB - Display", view);
        const auto lut = exact.baked(tc::color::Processor::kLutSize, tc::color::Processor::kLutLo, tc::color::Processor::kLutHi, parallel);
        CHECK(lut.isBaked());
        // Two sets: plausible colours (each channel within 8x of the others, 2^-10 .. 2^6, plus
        // greys and a few negatives), and extreme ones (channels independent over 20 stops).
        // kind 0: like images (within 1.5 stops of each other, up to 16x mid-grey); 1: plausible;
        // 2: extreme.
        auto measure = [&](int kind, int& worst, double& offShare, double& mean, double& shown) {
            const bool extreme = kind == 2;
            std::mt19937 rng(7 + kind);
            std::uniform_real_distribution<float> stops(extreme ? -12.0f : -10.0f, extreme ? 8.0f : kind == 0 ? 4.0f : 6.0f),
                spread(kind == 0 ? -1.5f : -3.0f, kind == 0 ? 1.5f : 3.0f), s(0.0f, 1.0f);
            constexpr int n = 200000;
            std::vector<float> R(n), G(n), B(n);
            for (int i = 0; i < n; ++i) {
                if (extreme) {
                    R[i] = std::exp2(stops(rng)), G[i] = std::exp2(stops(rng)), B[i] = std::exp2(stops(rng));
                } else {
                    const float base = std::exp2(stops(rng));
                    const bool grey = s(rng) < 0.2f;
                    R[i] = base;
                    G[i] = grey ? base : base * std::exp2(spread(rng));
                    B[i] = grey ? base : base * std::exp2(spread(rng));
                    if (s(rng) < 0.01f) B[i] = -0.005f * s(rng);
                }
            }
            std::vector<float> r1 = R, g1 = G, b1 = B, r2 = R, g2 = G, b2 = B;
            exact.apply(r1.data(), g1.data(), b1.data(), n);
            lut.apply(r2.data(), g2.data(), b2.data(), n);
            // As the viewer shows them: 8 bits (gamma 1), NaN as 0.
            auto code = [](float v) { return v > 0.0f ? int(std::lround(std::min(v, 1.0f) * 255.0f)) : 0; };
            worst = 0;
            int off = 0, counted = 0;
            double sum = 0.0;
            for (int i = 0; i < n; ++i) {
                // Colours the display shows as they are (every channel of the exact result in 0..1):
                // outside, an out-of-gamut highlight clips, and the exact transform can be
                // arbitrarily steep there (no lattice follows it; the Exact toggle is for that).
                auto in01 = [](float v) { return v >= 0.0f && v <= 1.0f; };
                if (!(in01(r1[i]) && in01(g1[i]) && in01(b1[i]))) continue;
                ++counted;
                for (auto [x, y] : {std::pair{r1[i], r2[i]}, std::pair{g1[i], g2[i]}, std::pair{b1[i], b2[i]}}) {
                    const int d = std::abs(code(x) - code(y));
                    worst = std::max(worst, d);
                    off += d > 0 ? 1 : 0;
                    sum += d;
                }
            }
            offShare = off / (3.0 * counted);
            mean = sum / (3.0 * counted);
            shown = double(counted) / n;
        };
        const char* names[3] = {"image-like", "plausible", "extreme"};
        for (int kind = 0; kind < 3; ++kind) {
            int worst = 0;
            double share = 0, mean = 0, shown = 0;
            measure(kind, worst, share, mean, shown);
            INFO(view << ", " << names[kind] << " colours (" << shown * 100 << "% displayable): worst " << worst << " 8-bit steps, " << share * 100
                      << "% off, mean " << mean << " steps");
            // Measured (2026-11-26): image-like 5-7% of values off by >= 1 step, mean ~0.1 step,
            // worst 10-35 steps (desaturated colours near a clip). Bounds a little above.
            if (kind == 0) {
                CHECK(share < 0.10);
                CHECK(mean < 0.15);
                CHECK(worst <= 45);
            }
        }
    }
}

TEST_CASE("Colour: a processor's row apply gives its per-pixel bits (any row length or offset)", "[color]") {
    // The JIT converts chunks of rows at top-level colour calls while the interpreter converts
    // pixel by pixel: they must agree bit for bit. Measured 2026-11-29 (1080p, 1 thread): ACES
    // 1.0 SDR 496 ms per pixel vs 331 in rows of 256; Un-tone-mapped 70 vs 35.
    if (!tc::color::kOcioAvailable) return;
    std::string error;
    const auto c = tc::color::Config::load("ocio://default", error);
    REQUIRE(c);
    const int n = 4000;
    std::vector<float> r(n), g(n), b(n);
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> u(-0.1f, 4.0f);
    for (int i = 0; i < n; ++i) r[i] = u(rng), g[i] = u(rng), b[i] = u(rng);
    r[7] = std::nanf(""), g[8] = INFINITY, b[9] = -INFINITY, r[10] = 1e30f, g[11] = -1e-30f, b[12] = 65504.0f;
    for (const char* view : {"ACES 1.0 - SDR Video", "Un-tone-mapped"}) {
        INFO(view);
        const auto p = c->displayProcessor("sRGB - Display", view);
        for (const auto& proc : {p, c->processor("ACEScg", "sRGB Encoded Rec.709 (sRGB)")}) {
            std::vector<float> pr(r), pg(g), pb(b);
            for (int i = 0; i < n; ++i) {
                float v[3] = {pr[i], pg[i], pb[i]};
                proc.applyPixel(v);
                pr[i] = v[0], pg[i] = v[1], pb[i] = v[2];
            }
            for (int len : {1, 3, 7, 64, 100, 1000}) {
                std::vector<float> rr(r), gg(g), bb(b);
                for (int i = 0; i < n; i += len) proc.apply(&rr[i], &gg[i], &bb[i], std::size_t(std::min(len, n - i)));
                for (int i = 0; i < n; ++i)
                    if (std::memcmp(&rr[i], &pr[i], 4) || std::memcmp(&gg[i], &pg[i], 4) || std::memcmp(&bb[i], &pb[i], 4))
                        FAIL("rows of " << len << ": pixel " << i << " differs");
            }
        }
    }
}
