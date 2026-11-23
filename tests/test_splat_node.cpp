#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#include "tc/graph/graph.h"
#include "tc/nodes/splat.h"
#include "tc/nodes/translate.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Splat;

namespace {

// rgba = (x + 0.5, y, frame, 1): distinct per pixel.
class RgbRamp final : public tc::graph::Node {
public:
    explicit RgbRamp(Box2i rod) : Node(0), rod_(rod) {}
    std::string_view typeName() const override { return "test.SplatRamp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                out.at(0, x, y) = float(x) + 0.5f;
                out.at(1, x, y) = float(y);
                out.at(2, x, y) = float(ctx.frame);
                out.at(3, x, y) = 1.0f;
            }
    }

private:
    Box2i rod_;
};

struct Scene {
    tc::graph::Graph g;
    RgbRamp& ramp = g.create<RgbRamp>(Box2i{-20, -10, 600, 300});  // 4 x 3 tiles, negative coordinates
    Splat& splat = g.create<Splat>(1);
    tc::render::TileCache cache{512ull << 20};
    tc::render::Evaluator ev{cache};
    const RenderContext ctx{5.0};
    Scene() { splat.setInput(0, &ramp); }
    tc::image::ImageBuffer all() { return ev.readRegion(&splat, ctx, Box2i{-20, -10, 600, 300}); }
};

}  // namespace

TEST_CASE("Splat: each pixel onto its own centre reproduces the input", "[splat][node]") {
    Scene s;
    REQUIRE(s.splat.setSource("splat(float(x) + 0.5, float(y) + 0.5, A(x, y).rgba);").empty());
    CHECK(s.splat.getChannels(s.ctx) ==
          tc::image::ChannelSet{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "splat.weight", "splat.depth"});
    const auto out = s.all();
    for (int y = -10; y < 300; ++y)
        for (int x = -20; x < 600; ++x) {
            REQUIRE(out.at(0, x, y) == float(x) + 0.5f);
            REQUIRE(out.at(1, x, y) == float(y));
            REQUIRE(out.at(2, x, y) == 5.0f);
            REQUIRE(out.at(4, x, y) == 1.0f);
        }
}

TEST_CASE("Splat: an integer forward warp equals Translate; holes have weight 0", "[splat][node]") {
    Scene s;
    auto& move = s.g.create<tc::nodes::Translate>(3, -2);
    move.setInput(0, &s.ramp);
    REQUIRE(s.splat.setSource("splat(float(x) + 3.5, float(y) - 1.5, A(x, y).rgba);").empty());
    const auto out = s.all();
    const auto ref = s.ev.readRegion(&move, s.ctx, Box2i{-20, -10, 600, 300});
    for (int y = -10; y < 298; ++y)
        for (int x = -17; x < 600; ++x)
            for (int c = 0; c < 4; ++c) REQUIRE(out.at(c, x, y) == ref.at(c, x, y));
    // Nothing lands in the three left columns or the top two rows.
    CHECK(out.at(4, -18, 100) == 0.0f);
    CHECK(out.at(0, -18, 100) == 0.0f);
    CHECK(out.at(4, 100, 299) == 0.0f);
    CHECK(out.at(4, 100, 297) == 1.0f);
}

TEST_CASE("Splat: normalised averages overlaps, additive sums them", "[splat][node]") {
    Scene s;
    // Every pixel twice onto the same centre: once with weight 1, once with weight 3 and value * 2.
    REQUIRE(s.splat.setSource("splat(float(x) + 0.5, float(y) + 0.5, A(x, y).rgba);\n"
                              "splat(float(x) + 0.5, float(y) + 0.5, A(x, y).rgba * 2.0, 3.0);")
                .empty());
    auto out = s.all();
    CHECK(out.at(0, 10, 20) == (1.0f * 10.5f + 3.0f * 21.0f) / 4.0f);
    CHECK(out.at(4, 10, 20) == 4.0f);
    const auto keyNormalized = s.ev.nodeHash(s.splat, s.ctx);
    s.splat.setMode(Splat::Mode::Additive);
    CHECK(s.ev.nodeHash(s.splat, s.ctx) != keyNormalized);
    out = s.all();
    CHECK(out.at(0, 10, 20) == 1.0f * 10.5f + 3.0f * 21.0f);
    CHECK(out.at(4, 10, 20) == 4.0f);
}

TEST_CASE("Splat: renders its whole image once; cache keys follow source and uniforms", "[splat][node][cache]") {
    Scene s;
    s.splat.declareUniform("shift", tc::expr::Type::floatType());
    REQUIRE(s.splat.setSource("splat(float(x) + 0.5 + shift, float(y) + 0.5, A(x, y).rgba);").empty());
    const std::size_t before = s.cache.size();
    CHECK(s.ev.sample(s.splat, s.ctx, 300, 100, "rgba.red") == 300.5f);
    // One request: the input's 12 tiles and all 12 of the splat's tiles are cached.
    CHECK(s.cache.size() == before + 12 + 12);
    const auto key = s.ev.nodeHash(s.splat, s.ctx);
    s.splat.setUniform("shift", {1.0});
    CHECK(s.ev.nodeHash(s.splat, s.ctx) != key);
    CHECK(s.ev.sample(s.splat, s.ctx, 301, 100, "rgba.red") == 300.5f);
    // Compile errors render black with weight 0.
    const auto& d = s.splat.setSource("return vec4(1.0);");
    REQUIRE(d.errorCount() == 1);
    CHECK(d[0].message == "a Splat kernel doesn't return a colour: write with splat(...), and use 'return;' to stop early");
    CHECK(s.ev.sample(s.splat, s.ctx, 300, 100, "splat.weight") == 0.0f);
    CHECK_THROWS_AS(s.splat.declareUniform("splat", tc::expr::Type::floatType()), std::invalid_argument);
}

TEST_CASE("Splat: depth-tested splats hide what is behind; the tolerance is a parameter", "[splat][node]") {
    Scene s;
    // Every pixel is also splatted 4 pixels to the right with a far depth: the near copy wins
    // wherever both land.
    REQUIRE(s.splat.setSource("splat(float(x) + 0.5, float(y) + 0.5, 10.0, A(x, y).rgba);\n"
                              "splat(float(x) + 4.5, float(y) + 0.5, 20.0, vec4(-1.0));")
                .empty());
    auto out = s.all();
    CHECK(out.at(0, 100, 50) == 100.5f);  // the near layer, unblended
    CHECK(out.at(4, 100, 50) == 1.0f);
    CHECK(out.at(5, 100, 50) == 10.0f);   // splat.depth
    const auto key = s.ev.nodeHash(s.splat, s.ctx);
    s.splat.setDepthTolerance(1.5);       // 20 <= 10 + 1.5 * 10: now the far layer counts too
    CHECK(s.ev.nodeHash(s.splat, s.ctx) != key);
    out = s.all();
    CHECK(out.at(4, 100, 50) == 2.0f);
    CHECK(out.at(0, 100, 50) == (100.5f - 1.0f) / 2.0f);
    CHECK_THROWS_AS(s.splat.setDepthTolerance(-0.1), std::invalid_argument);
    // Without depth-tested splats, splat.depth stays +inf.
    REQUIRE(s.splat.setSource("splat(float(x) + 0.5, float(y) + 0.5, A(x, y).rgba);").empty());
    CHECK(s.ev.sample(s.splat, s.ctx, 7, 7, "splat.depth") == std::numeric_limits<float>::infinity());
}

TEST_CASE("Splat: interpreter and JIT give the same image", "[splat][node]") {
    Scene s;
    REQUIRE(s.splat.setSource("splat(float(x) * 0.93 + 7.25, float(y) * 1.11 - 3.6, A(x, y).rgba, 0.75, parzen);\n"
                              "if (x % 3 == 0) splat(float(y), float(x) * 0.5, vec4(1.0, 0.0, 0.0, 1.0), 2.0, impulse);\n"
                              "splat(float(x) * 0.5 + 3.0, float(y) + 0.25, 50.0 + float((x + y) % 7), A(x, y).rgba);")
                .empty());
    s.splat.setBackend(tc::expr::Backend::Interpreter);
    const auto interp = s.all();
    if (!tc::expr::kJitAvailable) return;
    s.splat.setBackend(tc::expr::Backend::Jit);
    s.cache.clear();  // the backend isn't part of the key
    const auto jit = s.all();
    for (int c = 0; c < 6; ++c)
        for (int y = -10; y < 300; ++y)
            for (int x = -20; x < 600; ++x) {
                const float a = interp.at(c, x, y), b = jit.at(c, x, y);
                REQUIRE(std::memcmp(&a, &b, sizeof(float)) == 0);
            }
}
