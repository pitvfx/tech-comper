// The keyer example (examples/scripts/keyer.tcx): a Keylight-style colour-difference key with
// despill options, checked on a synthetic plate.
#include <catch2/catch_test_macros.hpp>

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

std::string keyerErrors(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += std::to_string(i.line) + ": " + i.message + "\n";
    return out;
}

std::string keyerSource() {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/keyer.tcx");
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Columns of 10 pixels, in ACEScg-like values:
//   0 screen, 1 grey, 2 grey with spill, 3 screen with negative red (outside the gamut),
//   4 half screen half grey (a 50% edge), 5 blue screen.
const char* kPlate = R"(
vec3 c = vec3(0.022, 0.12, 0.011);
int col = x / 10;
if (col == 1) c = vec3(0.4);
if (col == 2) c = vec3(0.4, 0.43, 0.4);
if (col == 3) c = vec3(-0.03, 0.12, 0.002);
if (col == 4) c = 0.5 * vec3(0.022, 0.12, 0.011) + 0.5 * vec3(0.4);
if (col == 5) c = vec3(0.01, 0.03, 0.15);
out.rgb = c;
)";

float luma(float r, float g, float b) { return 0.2722287f * r + 0.6740818f * g + 0.0536895f * b; }

struct Keyer {
    tc::graph::Graph g;
    Expression& plate = g.create<Expression>();
    Expression& bg = g.create<Expression>();
    Expression& key = g.create<Expression>();
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};

    Keyer() {
        plate.setFormat(Box2i{0, 0, 60, 4});
        REQUIRE(keyerErrors(plate.setSource(kPlate)).empty());
        bg.setFormat(Box2i{0, 0, 60, 4});
        REQUIRE(keyerErrors(bg.setSource("out = vec4(0.2, 0.1, 0.05, 1.0);")).empty());
        const std::string source = keyerSource();
        REQUIRE(!source.empty());
        REQUIRE(keyerErrors(key.setSource(source)).empty());
        key.setInput("plate", &plate);
        key.setParam("screen", {0.022, 0.12, 0.011});
    }
    // Channel c (0-3) of column col.
    float at(int col, int c) { return ev.sample(key, RenderContext{1.0}, col * 10 + 5, 1, c == 3 ? "rgba.alpha" : c == 0 ? "rgba.red" : c == 1 ? "rgba.green" : "rgba.blue"); }
};

}  // namespace

TEST_CASE("Keyer: the matte from the colour difference", "[keyer][expr][node]") {
    Keyer k;
    k.key.setParam("output", {3.0});  // Matte
    CHECK(k.at(0, 3) == 0.0f);         // the screen
    CHECK(k.at(1, 3) == 1.0f);         // grey
    CHECK(k.at(3, 3) == 0.0f);         // the screen with negative red: not clamped first
    CHECK(std::abs(k.at(4, 3) - 0.5f) < 1e-4f);  // the 50% edge
    CHECK(k.at(0, 0) == 0.0f);         // Matte shows the matte in rgb too
    CHECK(std::abs(k.at(2, 3) - 0.71f) < 0.01f);  // spill reads as partly see-through...
    k.key.setParam("clip_white", {0.7});
    CHECK(k.at(2, 3) == 1.0f);         // ...until clip white
    k.key.setParam("clip_white", {1.0});
    k.key.setParam("gain", {0.5});
    CHECK(std::abs(k.at(0, 3) - 0.5f) < 1e-4f);  // gain scales the screen's strength

    // A blue screen colour keys on blue.
    k.key.setParam("gain", {1.0});
    k.key.setParam("screen", {0.01, 0.03, 0.15});
    CHECK(k.at(5, 3) == 0.0f);
    CHECK(k.at(1, 3) == 1.0f);
    // A grey screen colour has no screen channel: everything stays finite and opaque.
    k.key.setParam("screen", {0.3, 0.3, 0.3});
    for (int col = 0; col < 6; ++col) CHECK(k.at(col, 3) == 1.0f);

    // Garbage and core mattes.
    k.key.setParam("screen", {0.022, 0.12, 0.011});
    Expression& garbage = k.g.create<Expression>();
    garbage.setFormat(Box2i{0, 0, 60, 4});
    REQUIRE(keyerErrors(garbage.setSource("out = vec4(x / 10 == 1 ? 1.0 : 0.0);")).empty());
    Expression& core = k.g.create<Expression>();
    core.setFormat(Box2i{0, 0, 60, 4});
    REQUIRE(keyerErrors(core.setSource("out = vec4(x / 10 == 0 ? 1.0 : 0.0);")).empty());
    k.key.setInput("garbage", &garbage);
    k.key.setInput("core", &core);
    CHECK(k.at(1, 3) == 0.0f);  // garbage removes the grey
    CHECK(k.at(0, 3) == 1.0f);  // core keeps the screen
}

TEST_CASE("Keyer: despill methods and spill replacement", "[keyer][expr][node]") {
    Keyer k;
    k.key.setParam("clip_white", {0.7});  // the spilled grey is opaque
    k.key.setParam("output", {2.0});      // Unpremultiplied
    k.key.setParam("replace", {0.0});     // None
    // Every method brings the spilled grey's green down to (about) its red and blue.
    for (const double method : {2.0, 3.0, 4.0}) {  // Average, Max, Min
        k.key.setParam("despill", {method});
        CHECK(std::abs(k.at(2, 1) - 0.4f) < 1e-5f);
        CHECK(std::abs(k.at(2, 0) - 0.4f) < 1e-5f);
        CHECK(std::abs(k.at(1, 1) - 0.4f) < 1e-5f);  // grey without spill is untouched
    }
    k.key.setParam("despill", {1.0});  // Screen: removes screen colour in proportion to the screen in it
    CHECK(k.at(2, 1) < 0.43f - 0.02f);
    CHECK(std::abs(k.at(1, 1) - 0.4f) < 1e-5f);
    // The 50% edge: the screen taken out leaves the grey (unpremultiplied).
    k.key.setParam("clip_white", {1.0});
    CHECK(std::abs(k.at(4, 0) - 0.4f) < 1e-4f);
    CHECK(std::abs(k.at(4, 1) - 0.4f) < 1e-4f);
    k.key.setParam("despill", {0.0});  // None: the plate as it is
    CHECK(std::abs(k.at(2, 1) - 0.43f) < 1e-5f);

    // Grey keeps the spilled grey's luminance; Colour and Background tint what was removed.
    k.key.setParam("clip_white", {0.7});
    k.key.setParam("despill", {2.0});
    k.key.setParam("replace", {1.0});
    CHECK(std::abs(luma(k.at(2, 0), k.at(2, 1), k.at(2, 2)) - luma(0.4f, 0.43f, 0.4f)) < 1e-5f);
    CHECK(std::abs(k.at(2, 0) - k.at(2, 2)) < 1e-6f);  // grey added: red and blue rise together
    k.key.setParam("replace", {3.0});  // Colour
    k.key.setParam("replace_colour", {1.0, 0.0, 0.0});
    CHECK(k.at(2, 0) > 0.4f + 1e-3f);
    CHECK(std::abs(k.at(2, 2) - 0.4f) < 1e-5f);
    k.key.setParam("replace", {2.0});  // Background without one: grey
    CHECK(std::abs(k.at(2, 0) - k.at(2, 2)) < 1e-6f);
    k.key.setInput("background", &k.bg);
    CHECK(k.at(2, 0) > k.at(2, 2) + 1e-3f);  // the background is warm
    CHECK(std::abs(luma(k.at(2, 0), k.at(2, 1), k.at(2, 2)) - luma(0.4f, 0.43f, 0.4f)) < 1e-5f);

    // Amount 0 leaves the plate.
    k.key.setParam("amount", {0.0});
    CHECK(std::abs(k.at(2, 1) - 0.43f) < 1e-5f);
}

TEST_CASE("Keyer: outputs", "[keyer][expr][node]") {
    Keyer k;
    k.key.setInput("background", &k.bg);
    k.key.setParam("despill", {2.0});
    k.key.setParam("replace", {0.0});
    float un[4], pre[4], comp[4];
    for (int c = 0; c < 4; ++c) {
        k.key.setParam("output", {2.0});
        un[c] = k.at(4, c);
        k.key.setParam("output", {1.0});
        pre[c] = k.at(4, c);
        k.key.setParam("output", {0.0});
        comp[c] = k.at(4, c);
    }
    const float bg[4] = {0.2f, 0.1f, 0.05f, 1.0f};
    for (int c = 0; c < 3; ++c) {
        CHECK(std::abs(pre[c] - un[c] * un[3]) < 1e-6f);
        CHECK(std::abs(comp[c] - (pre[c] + bg[c] * (1.0f - pre[3]))) < 1e-6f);
    }
    CHECK(comp[3] == 1.0f);
    // Screen despill: the result is premultiplied, and unpremultiplied divides by the matte.
    k.key.setParam("despill", {1.0});
    k.key.setParam("output", {1.0});
    const float p = k.at(4, 1), a = k.at(4, 3);
    k.key.setParam("output", {2.0});
    CHECK(std::abs(k.at(4, 1) * a - p) < 1e-6f);
    k.key.setParam("output", {1.0});
    CHECK(k.at(0, 0) == 0.0f);  // the screen premultiplied is black
    // A screen brighter (or out of gamut) than the picked colour leaves nothing behind either:
    // the residue of subtracting the picked colour tinted the whole background.
    for (int c = 0; c < 3; ++c) CHECK(k.at(3, c) == 0.0f);
    k.key.setParam("clip_black", {0.2});
    k.key.setParam("clip_white", {0.8});
    for (int c = 0; c < 3; ++c) CHECK(k.at(3, c) == 0.0f);
    // With clips, premultiplied is still unpremultiplied times the matte.
    k.key.setParam("output", {2.0});
    const float u = k.at(4, 1), am = k.at(4, 3);
    k.key.setParam("output", {1.0});
    CHECK(std::abs(k.at(4, 1) - u * am) < 1e-6f);
    k.key.setParam("clip_black", {0.0});
    k.key.setParam("clip_white", {1.0});

    // Status: 0 black, 1 white, between grey; alpha 1.
    k.key.setParam("output", {4.0});
    CHECK(k.at(0, 0) == 0.0f);
    CHECK(k.at(1, 0) == 1.0f);
    CHECK(k.at(4, 0) == 0.5f);
    CHECK(k.at(4, 3) == 1.0f);
}

#include <catch2/benchmark/catch_benchmark.hpp>

// A knob edit on the keyer over a cached 1080p plate: the render a viewer waits for (steps 1, 2
// and 4: 1:1 and zoomed out), on all threads and on one.
TEST_CASE("Keyer 1080p after a knob edit", "[keyer][!benchmark]") {
    for (const int threads : {0, 1}) {
        tc::graph::Graph g;
        auto& plate = g.create<Expression>();
        plate.setFormat(Box2i{0, 0, 1920, 1080});
        // A green screen with a grey disc and noise, so the key, despill and edges all vary.
        REQUIRE(keyerErrors(plate.setSource("float r = length(vec2(float(x) - 960.0, float(y) - 540.0));\n"
                                            "float m = clamp((400.0 - r) / 40.0, 0.0, 1.0) + 0.05 * random(x, y);\n"
                                            "out.rgb = mix(vec3(0.022, 0.12, 0.011), vec3(0.4, 0.43, 0.4), clamp(m, 0.0, 1.0));"))
                    .empty());
        auto& bg = g.create<Expression>();
        bg.setFormat(Box2i{0, 0, 1920, 1080});
        REQUIRE(keyerErrors(bg.setSource("out = vec4(0.2, 0.1, 0.05, 1.0);")).empty());
        auto& key = g.create<Expression>();
        REQUIRE(keyerErrors(key.setSource(keyerSource())).empty());
        key.setInput("plate", &plate);
        key.setInput("background", &bg);
        key.setParam("screen", {0.022, 0.12, 0.011});
        tc::render::TileCache cache{2048ull << 20};
        tc::render::EvaluatorOptions opt;
        opt.threads = threads;
        tc::render::Evaluator ev{cache, opt};
        const Box2i all{0, 0, 1920, 1080};
        for (const int step : {1, 2, 4}) {
            // The plate and background cached (sampled too), as in the viewer.
            if (step == 1) (void)ev.readRegion(&plate, RenderContext{1.0}, all);
            else (void)ev.sampled(&plate, RenderContext{1.0}, all, step);
            (void)ev.readRegion(&bg, RenderContext{1.0}, all);
            double gain = 1.0;
            BENCHMARK("keyer, step " + std::to_string(step) + (threads == 1 ? ", 1t" : ", all threads")) {
                gain = gain == 1.0 ? 1.01 : 1.0;
                key.setParam("gain", {gain});
                return step == 1 ? ev.readRegion(&key, RenderContext{1.0}, all) : ev.sampled(&key, RenderContext{1.0}, all, step);
            };
        }
    }
}
