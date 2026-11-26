#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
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
