// The edge blur example (examples/scripts/edge_blur.tcx): blurs a matte only along its edges.
#include <catch2/catch_test_macros.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>

#include <cmath>
#include <fstream>
#include <iterator>
#include <string>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

std::string blurErrors(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += std::to_string(i.line) + ": " + i.message + "\n";
    return out;
}

std::string blurSource() {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/edge_blur.tcx");
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// A hard premultiplied matte: solid orange left of x = 50, empty right of it.
const char* kMatte = "if (x < 50) out = vec4(0.8, 0.2, 0.1, 1.0); else out = vec4(0.0);";

struct EdgeBlur {
    tc::graph::Graph g;
    Expression& plate = g.create<Expression>();
    Expression& blur = g.create<Expression>();
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};

    EdgeBlur() {
        plate.setFormat(Box2i{0, 0, 100, 20});
        REQUIRE(blurErrors(plate.setSource(kMatte)).empty());
        const std::string source = blurSource();
        REQUIRE(!source.empty());
        REQUIRE(blurErrors(blur.setSource(source)).empty());
        blur.setInput("src", &plate);
    }
    float at(int x, const char* channel) { return ev.sample(blur, RenderContext{1.0}, x, 10, channel); }
};

}  // namespace

TEST_CASE("Edge blur: only the edge is softened", "[edgeblur][expr][node]") {
    EdgeBlur e;
    // Far from the edge: exactly the input.
    CHECK(e.at(5, "rgba.alpha") == 1.0f);
    CHECK(e.at(5, "rgba.red") == 0.8f);
    CHECK(e.at(40, "rgba.alpha") == 1.0f);  // 9.5 px from the edge, beyond Edge width 4 + bilinear
    CHECK(e.at(60, "rgba.alpha") == 0.0f);
    CHECK(e.at(95, "rgba.red") == 0.0f);
    // At the edge: softened both ways.
    const float in = e.at(49, "rgba.alpha"), outside = e.at(50, "rgba.alpha");
    CHECK(in < 1.0f);
    CHECK(in > 0.5f);
    CHECK(outside > 0.0f);
    CHECK(outside < 0.5f);
    CHECK(e.at(48, "rgba.alpha") > in);
    // RGBA (default): colour follows alpha, so it stays premultiplied.
    CHECK(std::abs(e.at(50, "rgba.red") - 0.8f * outside) < 1e-5f);

    SECTION("Alpha only leaves the colour alone") {
        e.blur.setParam("channels", {0.0});
        CHECK(e.at(50, "rgba.red") == 0.0f);
        CHECK(e.at(49, "rgba.red") == 0.8f);
        CHECK(e.at(50, "rgba.alpha") == outside);
    }
    SECTION("Size 0 or Edge mult 0 change nothing") {
        e.blur.setParam("size", {0.0});
        CHECK(e.at(49, "rgba.alpha") == 1.0f);
        CHECK(e.at(50, "rgba.alpha") == 0.0f);
        e.blur.setParam("size", {4.0});
        e.blur.setParam("edge_mult", {0.0});
        CHECK(e.at(49, "rgba.alpha") == 1.0f);
    }
    SECTION("A wider Edge width reaches further") {
        CHECK(e.at(43, "rgba.alpha") == 1.0f);
        e.blur.setParam("edge_width", {12.0});
        e.blur.setParam("size", {12.0});
        CHECK(e.at(43, "rgba.alpha") < 1.0f);
        CHECK(e.at(30, "rgba.alpha") == 1.0f);
    }
    SECTION("Edge mask output") {
        e.blur.setParam("output", {1.0});
        CHECK(e.at(5, "rgba.red") == 0.0f);
        CHECK(e.at(95, "rgba.red") == 0.0f);
        CHECK(e.at(49, "rgba.red") == 1.0f);
        CHECK(e.at(5, "rgba.alpha") == 1.0f);
    }
}

TEST_CASE("Edge blur: an Edge mask input gives the matte whose edges are blurred", "[edgeblur][expr][node][channelparam]") {
    EdgeBlur e;
    // After a merge: the image is opaque everywhere (orange left of x = 50, blue right of it);
    // the edge is in the mask's matte.m only (the keyer's alpha, say).
    REQUIRE(blurErrors(e.plate.setSource("out = x < 50 ? vec4(0.8, 0.2, 0.1, 1.0) : vec4(0.1, 0.2, 0.9, 1.0);")).empty());
    CHECK(e.at(49, "rgba.red") == 0.8f);  // no alpha edge: nothing blurred
    auto& mask = e.g.create<Expression>();
    mask.setFormat(Box2i{0, 0, 100, 20});
    REQUIRE(blurErrors(mask.setSource("out = vec4(0.0); out.matte.m = x < 50 ? 1.0 : 0.0;")).empty());
    e.blur.setInput("edge_mask", &mask);
    // Mask channel's default, rgba.alpha: 0 everywhere, no edge.
    CHECK(e.at(49, "rgba.red") == 0.8f);
    e.blur.setParamText("mask_channel", "matte.m");
    // At the mask's edge the colours mix; inside and outside they don't.
    CHECK(e.at(49, "rgba.red") < 0.8f);
    CHECK(e.at(49, "rgba.red") > 0.45f);
    CHECK(e.at(50, "rgba.red") > 0.1f);
    CHECK(e.at(5, "rgba.red") == 0.8f);
    CHECK(e.at(30, "rgba.red") == 0.8f);  // inside the solid matte: untouched
    CHECK(e.at(95, "rgba.red") == 0.1f);
    CHECK(e.at(49, "rgba.alpha") == 1.0f);
    e.blur.setParam("output", {1.0});
    CHECK(e.at(49, "rgba.red") == 1.0f);
    CHECK(e.at(30, "rgba.red") == 0.0f);
}

// A knob edit over a cached 1080p matte with a curved edge (steps 1, 2 and 4; all threads and one).
TEST_CASE("Edge blur 1080p after a knob edit", "[edgeblur][!benchmark]") {
    for (const int threads : {0, 1}) {
        tc::graph::Graph g;
        auto& plate = g.create<Expression>();
        plate.setFormat(Box2i{0, 0, 1920, 1080});
        REQUIRE(blurErrors(plate.setSource("float r = length(vec2(float(x) - 960.0, float(y) - 540.0));\n"
                                           "float a = r < 400.0 + 30.0 * sin(float(y) * 0.05) ? 1.0 : 0.0;\n"
                                           "out = vec4(0.8 * a, 0.5 * a, 0.3 * a, a);"))
                    .empty());
        auto& blur = g.create<Expression>();
        REQUIRE(blurErrors(blur.setSource(blurSource())).empty());
        blur.setInput("src", &plate);
        tc::render::TileCache cache{2048ull << 20};
        tc::render::EvaluatorOptions opt;
        opt.threads = threads;
        tc::render::Evaluator ev{cache, opt};
        const Box2i all{0, 0, 1920, 1080};
        for (const double size : {4.0, 16.0}) {
            blur.setParam("size", {size});
            blur.setParam("edge_width", {size});
            for (const int step : {1, 2, 4}) {
                if (step == 1) (void)ev.readRegion(&plate, RenderContext{1.0}, all);
                else (void)ev.sampled(&plate, RenderContext{1.0}, all, step);
                double mult = 2.0;
                BENCHMARK("edge blur size " + std::to_string(int(size)) + ", step " + std::to_string(step) +
                          (threads == 1 ? ", 1t" : ", all threads")) {
                    mult = mult == 2.0 ? 2.01 : 2.0;
                    blur.setParam("edge_mult", {mult});
                    return step == 1 ? ev.readRegion(&blur, RenderContext{1.0}, all) : ev.sampled(&blur, RenderContext{1.0}, all, step);
                };
            }
        }
    }
}

