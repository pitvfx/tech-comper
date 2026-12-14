// The diamond keyer example (examples/scripts/diamond_keyer.tcx): keys a region of colours on a
// hue / saturation wheel around a picked one, checked on a synthetic plate.
#include <catch2/catch_test_macros.hpp>
#include <catch2/benchmark/catch_benchmark.hpp>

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

std::string diamondErrors(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += std::to_string(i.line) + ": " + i.message + "\n";
    return out;
}

std::string diamondSource() {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/diamond_keyer.tcx");
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Columns of 10 pixels: 0 the screen, 1 darker, 2 brighter, 3 grey, 4 skin, 5 the screen half
// way to grey at its luma (between the diamonds), 6 a blue screen.
const char* kPlate = R"(
vec3 s = vec3(0.022, 0.12, 0.011);
float ls = 0.2722287 * s.r + 0.6740818 * s.g + 0.0536895 * s.b;
vec3 c = s;
int col = x / 10;
if (col == 1) c = s * 0.3;
if (col == 2) c = s * 3.0;
if (col == 3) c = vec3(0.4);
if (col == 4) c = vec3(0.5, 0.3, 0.2);
if (col == 5) c = 0.5 * s + 0.5 * vec3(ls);
if (col == 6) c = vec3(0.01, 0.03, 0.15);
out = vec4(c, 1.0);
)";

struct Diamond {
    tc::graph::Graph g;
    Expression& plate = g.create<Expression>();
    Expression& key = g.create<Expression>();
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};

    Diamond() {
        plate.setFormat(Box2i{0, 0, 70, 4});
        REQUIRE(diamondErrors(plate.setSource(kPlate)).empty());
        const std::string source = diamondSource();
        REQUIRE(!source.empty());
        REQUIRE(diamondErrors(key.setSource(source)).empty());
        key.setInput("plate", &plate);
    }
    float at(int col, const char* c = "rgba.alpha") { return ev.sample(key, RenderContext{1.0}, col * 10 + 5, 1, c); }
};

}  // namespace

TEST_CASE("Diamond keyer: the key from the diamonds", "[diamond][expr][node]") {
    Diamond d;
    d.key.setParam("output", {2.0});  // Matte
    CHECK(d.at(0) == 0.0f);  // the screen
    CHECK(d.at(1) == 0.0f);  // darker: the same wheel point
    CHECK(d.at(2) == 0.0f);  // brighter
    CHECK(d.at(3) == 1.0f);  // grey
    CHECK(d.at(4) == 1.0f);  // skin
    CHECK(d.at(6) == 1.0f);  // another hue
    const float between = d.at(5);
    CHECK(between > 0.05f);
    CHECK(between < 0.95f);
    // A wider inner diamond takes it in; a narrower outer one leaves it out.
    d.key.setParam("sat_inner", {0.6});
    CHECK(d.at(5) == 0.0f);
    d.key.setParam("sat_inner", {0.3});
    d.key.setParam("sat_outer", {0.4});
    CHECK(d.at(5) == 1.0f);
    d.key.setParam("sat_outer", {0.7});

    SECTION("Selection mode") {
        d.key.setParam("mode", {1.0});
        CHECK(d.at(0) == 1.0f);
        CHECK(d.at(3) == 0.0f);
        CHECK(d.at(5) == 1.0f - between);
    }
    SECTION("Limit luma") {
        d.key.setParam("limit_luma", {1.0});
        d.key.setParam("luma_low", {0.05});
        d.key.setParam("luma_high", {0.2});
        d.key.setParam("luma_soft", {0.01});
        CHECK(d.at(0) == 0.0f);  // luma ~0.087: keyed
        CHECK(d.at(1) == 1.0f);  // darker, below the range
        CHECK(d.at(2) == 1.0f);  // brighter, above it
    }
    SECTION("Garbage and core") {
        auto& one = d.g.create<Expression>();
        one.setFormat(Box2i{0, 0, 70, 4});
        REQUIRE(diamondErrors(one.setSource("out = vec4(1.0);")).empty());
        d.key.setInput("garbage", &one);
        CHECK(d.at(3) == 0.0f);
        d.key.setInput("garbage", nullptr);
        d.key.setInput("core", &one);
        CHECK(d.at(0) == 1.0f);
    }
}

TEST_CASE("Diamond keyer: outputs", "[diamond][expr][node]") {
    Diamond d;
    const float a5 = d.at(5);
    // Premultiplied (default).
    CHECK(d.at(0, "rgba.green") == 0.0f);
    CHECK(d.at(3, "rgba.red") == 0.4f);
    CHECK(d.ev.sample(d.key, RenderContext{1.0}, 55, 1, "rgba.green") ==
          d.ev.sample(d.plate, RenderContext{1.0}, 55, 1, "rgba.green") * a5);
    d.key.setParam("output", {1.0});  // Unpremultiplied
    CHECK(d.at(0, "rgba.green") == d.ev.sample(d.plate, RenderContext{1.0}, 5, 1, "rgba.green"));
    CHECK(d.at(0) == 0.0f);
    d.key.setParam("output", {3.0});  // Status
    CHECK(d.at(0, "rgba.red") == 0.0f);
    CHECK(d.at(3, "rgba.red") == 1.0f);
    CHECK(d.at(5, "rgba.red") == 0.5f);
    CHECK(d.at(0) == 1.0f);
    // Wheel: over the frame, opaque; the frame's corner is outside the wheel.
    d.key.setFormat(Box2i{0, 0, 70, 4});
    d.key.setParam("output", {4.0});
    CHECK(d.ev.sample(d.key, RenderContext{1.0}, 0, 0, "rgba.alpha") == 1.0f);
}

// A knob edit over a cached 1080p plate (steps 1, 2, 4; all threads and one).
TEST_CASE("Diamond keyer 1080p after a knob edit", "[diamond][!benchmark]") {
    for (const int threads : {0, 1}) {
        tc::graph::Graph g;
        auto& plate = g.create<Expression>();
        plate.setFormat(Box2i{0, 0, 1920, 1080});
        REQUIRE(diamondErrors(plate.setSource("float r = length(vec2(float(x) - 960.0, float(y) - 540.0));\n"
                                              "float m = clamp((400.0 - r) / 40.0, 0.0, 1.0) + 0.05 * random(x, y);\n"
                                              "out.rgb = mix(vec3(0.022, 0.12, 0.011), vec3(0.4, 0.43, 0.4), clamp(m, 0.0, 1.0));"))
                    .empty());
        auto& key = g.create<Expression>();
        REQUIRE(diamondErrors(key.setSource(diamondSource())).empty());
        key.setInput("plate", &plate);
        tc::render::TileCache cache{2048ull << 20};
        tc::render::EvaluatorOptions opt;
        opt.threads = threads;
        tc::render::Evaluator ev{cache, opt};
        const Box2i all{0, 0, 1920, 1080};
        for (const int step : {1, 2, 4}) {
            if (step == 1) (void)ev.readRegion(&plate, RenderContext{1.0}, all);
            else (void)ev.sampled(&plate, RenderContext{1.0}, all, step);
            double w = 15.0;
            BENCHMARK("diamond keyer, step " + std::to_string(step) + (threads == 1 ? ", 1t" : ", all threads")) {
                w = w == 15.0 ? 15.1 : 15.0;
                key.setParam("hue_inner", {w});
                return step == 1 ? ev.readRegion(&key, RenderContext{1.0}, all) : ev.sampled(&key, RenderContext{1.0}, all, step);
            };
        }
    }
}
