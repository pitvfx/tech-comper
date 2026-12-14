// The additive despill example (examples/scripts/additive_despill.tcx, the VKeyer technique):
// despill, then add the background where spill was taken out.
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

std::string addErrors(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += std::to_string(i.line) + ": " + i.message + "\n";
    return out;
}

std::string addSource() {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/additive_despill.tcx");
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Columns of 10 pixels: 0 the screen, 1 grey, 2 half screen half grey, 3 grey with spill.
const char* kPlate = R"(
vec3 s = vec3(0.022, 0.12, 0.011);
vec3 c = s;
int col = x / 10;
if (col == 1) c = vec3(0.4);
if (col == 2) c = 0.5 * s + 0.5 * vec3(0.4);
if (col == 3) c = vec3(0.4, 0.46, 0.4);
out = vec4(c, 0.75);
)";

float luma(float r, float g, float b) { return 0.2722287f * r + 0.6740818f * g + 0.0536895f * b; }

struct Despill {
    tc::graph::Graph g;
    Expression& plate = g.create<Expression>();
    Expression& bg = g.create<Expression>();
    Expression& d = g.create<Expression>();
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};

    Despill() {
        plate.setFormat(Box2i{0, 0, 40, 4});
        REQUIRE(addErrors(plate.setSource(kPlate)).empty());
        bg.setFormat(Box2i{0, 0, 40, 4});
        REQUIRE(addErrors(bg.setSource("out = vec4(0.2, 0.1, 0.05, 1.0);")).empty());
        const std::string source = addSource();
        REQUIRE(!source.empty());
        REQUIRE(addErrors(d.setSource(source)).empty());
        d.setInput("plate", &plate);
        d.setInput("background", &bg);
    }
    float at(int col, int c) {
        return ev.sample(d, RenderContext{1.0}, col * 10 + 5, 1, c == 3 ? "rgba.alpha" : c == 0 ? "rgba.red" : c == 1 ? "rgba.green" : "rgba.blue");
    }
};

}  // namespace

TEST_CASE("Additive despill: the Screen method gives the background on screen", "[despill][expr][node]") {
    Despill t;
    t.d.setParam("method", {3.0});  // Screen
    // Pure screen: despilled to 0, spill 1, so the background exactly.
    CHECK(std::abs(t.at(0, 0) - 0.2f) < 1e-6f);
    CHECK(std::abs(t.at(0, 1) - 0.1f) < 1e-6f);
    CHECK(std::abs(t.at(0, 2) - 0.05f) < 1e-6f);
    // Grey: untouched.
    CHECK(t.at(1, 0) == 0.4f);
    CHECK(t.at(1, 1) == 0.4f);
    // Half screen: the grey half plus half the background.
    CHECK(std::abs(t.at(2, 0) - (0.2f + 0.1f)) < 1e-5f);
    CHECK(std::abs(t.at(2, 1) - (0.2f + 0.05f)) < 1e-5f);
    // Alpha passes through.
    CHECK(t.at(0, 3) == 0.75f);
    // Spill output: 1 on screen, 0 on grey, 0.5 on the half.
    t.d.setParam("output", {2.0});
    CHECK(std::abs(t.at(0, 0) - 1.0f) < 1e-5f);
    CHECK(t.at(1, 0) == 0.0f);
    CHECK(std::abs(t.at(2, 0) - 0.5f) < 1e-5f);
}

TEST_CASE("Additive despill: limit methods, luminance, gain, outputs", "[despill][expr][node]") {
    Despill t;
    // Average (default): spilled grey's green limited to 0.4, a little background added.
    t.d.setParam("output", {1.0});  // Despilled
    CHECK(t.at(3, 1) == 0.4f);
    CHECK(t.at(3, 0) == 0.4f);
    t.d.setParam("output", {2.0});  // Spill: pure screen gives 1
    CHECK(std::abs(t.at(0, 0) - 1.0f) < 1e-5f);
    const float spill3 = t.at(3, 0);
    CHECK(spill3 > 0.0f);
    CHECK(spill3 < 1.0f);
    t.d.setParam("output", {3.0});  // Added: spill x background
    CHECK(std::abs(t.at(3, 0) - spill3 * 0.2f) < 1e-6f);
    CHECK(std::abs(t.at(3, 2) - spill3 * 0.05f) < 1e-6f);
    t.d.setParam("bg_as", {1.0});  // Luminance: grey
    const float lb = luma(0.2f, 0.1f, 0.05f);
    CHECK(std::abs(t.at(3, 0) - spill3 * lb) < 1e-6f);
    CHECK(std::abs(t.at(3, 2) - spill3 * lb) < 1e-6f);
    t.d.setParam("gain", {2.0});
    CHECK(std::abs(t.at(3, 0) - 2.0f * spill3 * lb) < 1e-6f);
    // Result = despilled + added.
    t.d.setParam("output", {0.0});
    CHECK(std::abs(t.at(3, 1) - (0.4f + 2.0f * spill3 * lb)) < 1e-5f);
    // Max and Min limit by the larger / smaller of the others; amount 0 changes nothing.
    t.d.setParam("output", {1.0});
    t.d.setParam("method", {2.0});
    CHECK(t.at(0, 1) == 0.011f);  // the screen's green down to its blue
    t.d.setParam("method", {1.0});
    CHECK(t.at(0, 1) == 0.022f);  // to its red
    t.d.setParam("amount", {0.0});
    CHECK(t.at(0, 1) == 0.12f);
    // No background: nothing added.
    t.d.setInput("background", nullptr);
    t.d.setParam("amount", {1.0});
    t.d.setParam("output", {0.0});
    CHECK(t.at(0, 1) == 0.022f);
}

// A knob edit over a cached 1080p plate and background (steps 1, 2, 4; all threads and one).
TEST_CASE("Additive despill 1080p after a knob edit", "[despill][!benchmark]") {
    for (const int threads : {0, 1}) {
        tc::graph::Graph g;
        auto& plate = g.create<Expression>();
        plate.setFormat(Box2i{0, 0, 1920, 1080});
        REQUIRE(addErrors(plate.setSource("float r = length(vec2(float(x) - 960.0, float(y) - 540.0));\n"
                                          "float m = clamp((400.0 - r) / 40.0, 0.0, 1.0) + 0.05 * random(x, y);\n"
                                          "out.rgb = mix(vec3(0.022, 0.12, 0.011), vec3(0.4, 0.43, 0.4), clamp(m, 0.0, 1.0));"))
                    .empty());
        auto& bg = g.create<Expression>();
        bg.setFormat(Box2i{0, 0, 1920, 1080});
        REQUIRE(addErrors(bg.setSource("out = vec4(0.2, 0.1, 0.05, 1.0);")).empty());
        auto& d = g.create<Expression>();
        REQUIRE(addErrors(d.setSource(addSource())).empty());
        d.setInput("plate", &plate);
        d.setInput("background", &bg);
        tc::render::TileCache cache{2048ull << 20};
        tc::render::EvaluatorOptions opt;
        opt.threads = threads;
        tc::render::Evaluator ev{cache, opt};
        const Box2i all{0, 0, 1920, 1080};
        for (const int step : {1, 2, 4}) {
            if (step == 1) (void)ev.readRegion(&plate, RenderContext{1.0}, all), (void)ev.readRegion(&bg, RenderContext{1.0}, all);
            else (void)ev.sampled(&plate, RenderContext{1.0}, all, step), (void)ev.sampled(&bg, RenderContext{1.0}, all, step);
            double gain = 1.0;
            BENCHMARK("additive despill, step " + std::to_string(step) + (threads == 1 ? ", 1t" : ", all threads")) {
                gain = gain == 1.0 ? 1.01 : 1.0;
                d.setParam("gain", {gain});
                return step == 1 ? ev.readRegion(&d, RenderContext{1.0}, all) : ev.sampled(&d, RenderContext{1.0}, all, step);
            };
        }
    }
}
