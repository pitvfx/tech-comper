// The starter macros (macros/*.tcx, shipped with the app): each compiles without warnings and
// gives the right pixels in a small case; plus 1080p timings.
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/macros.h"

using Catch::Approx;
using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;
namespace fs = std::filesystem;

namespace {

const fs::path kMacros = fs::path(TC_TEST_DATA_DIR) / ".." / ".." / "macros";

std::string readMacro(const std::string& name) {
    std::ifstream f(kMacros / (name + ".tcx"));
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string problems(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d) out += std::to_string(i.line) + ":" + std::to_string(i.column) + ": " + i.message + "\n";
    return out;
}

using Px = std::array<float, 4>;

struct Rig {
    tc::graph::Graph g;
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    Box2i format{0, 0, 40, 20};

    Expression& gen(const std::string& script) {
        Expression& e = g.create<Expression>();
        e.setFormat(format);
        const auto d = e.setSource(script);
        REQUIRE(problems(d).empty());
        return e;
    }
    Expression& macro(const std::string& name) {
        Expression& e = g.create<Expression>();
        e.setFormat(format);
        const std::string src = readMacro(name);
        REQUIRE(!src.empty());
        const auto d = e.setSource(src);
        INFO(name);
        REQUIRE(problems(d).empty());
        e.setMacro(name);
        return e;
    }
    Px px(Expression& n, int x, int y, double frame = 1.0) {
        const char* ch[] = {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"};
        Px p{};
        for (int c = 0; c < 4; ++c) p[static_cast<std::size_t>(c)] = ev.sample(n, RenderContext{frame}, x, y, ch[c]);
        return p;
    }
};

void near(const Px& a, const Px& b, float tol = 1e-5f) {
    INFO("got " << a[0] << " " << a[1] << " " << a[2] << " " << a[3] << ", want " << b[0] << " " << b[1] << " " << b[2] << " " << b[3]);
    for (std::size_t c = 0; c < 4; ++c) CHECK(std::abs(a[c] - b[c]) <= tol);
}

}  // namespace

TEST_CASE("Starter macros: every one compiles without warnings and is in the bundled folder", "[macro][starter]") {
    int count = 0;
    for (const auto& entry : fs::directory_iterator(kMacros)) {
        if (entry.path().extension() != ".tcx") continue;
        ++count;
        const std::string name = entry.path().stem().string();
        INFO(name);
        CHECK(tc::scene::MacroLibrary::validName(name));
        Expression e;
        e.setFormat(Box2i{0, 0, 8, 8});
        CHECK(problems(e.setSource(readMacro(name))).empty());
    }
    CHECK(count == 23);
    // Found by the library (development builds: the source tree's folder).
    const std::string bundled = tc::scene::MacroLibrary::bundledFolder();
    REQUIRE(!bundled.empty());
    tc::scene::MacroLibrary lib({bundled});
    CHECK(lib.find("Merge"));
    CHECK(lib.find("Grade"));
}

TEST_CASE("Starter macros: Merge's operations", "[macro][starter]") {
    Rig r;
    // A: premultiplied orange at half alpha; B: blue at alpha 0.8.
    Expression& a = r.gen("out = vec4(0.4, 0.2, 0.1, 0.5);");
    Expression& b = r.gen("out = vec4(0.1, 0.3, 0.6, 0.8);");
    Expression& m = r.macro("Merge");
    m.setInput("B", &b);
    m.setInput("A", &a);
    const Px A{0.4f, 0.2f, 0.1f, 0.5f}, B{0.1f, 0.3f, 0.6f, 0.8f};
    auto op = [&](int i, auto f) {
        m.setParam("operation", {double(i)});
        Px want;
        for (std::size_t c = 0; c < 4; ++c) want[c] = f(A[c], B[c], A[3], B[3]);
        want[3] = std::clamp(want[3], 0.0f, 1.0f);  // the node's alpha clamp (on by default)
        INFO("operation " << i);
        near(r.px(m, 3, 3), want);
    };
    op(0, [](float x, float y, float ax, float) { return x + y * (1 - ax); });   // over
    op(1, [](float x, float y, float, float by) { return x * (1 - by) + y; });   // under
    op(2, [](float x, float y, float, float) { return x + y; });                 // plus
    op(3, [](float x, float y, float, float) { return x - y; });                 // minus
    op(4, [](float x, float y, float, float) { return y - x; });                 // from
    op(5, [](float x, float y, float, float) { return x * y; });                 // multiply
    op(6, [](float x, float y, float, float) { return x + y - x * y; });         // screen
    op(7, [](float x, float y, float, float) { return std::max(x, y); });        // max
    op(8, [](float x, float y, float, float) { return std::min(x, y); });        // min
    op(9, [](float x, float y, float, float) { return std::abs(x - y); });       // difference
    op(10, [](float x, float, float, float by) { return x * by; });              // in
    op(11, [](float x, float, float, float by) { return x * (1 - by); });        // out
    op(12, [](float x, float y, float ax, float by) { return x * by + y * (1 - ax); });  // atop
    op(13, [](float, float y, float ax, float) { return y * ax; });              // mask
    op(14, [](float, float y, float ax, float) { return y * (1 - ax); });        // stencil
    op(15, [](float x, float y, float, float) { return x / y; });                // divide
    op(16, [](float x, float y, float, float) { return (x + y) * 0.5f; });       // average
    op(17, [](float x, float, float, float) { return x; });                      // copy

    // Mix and a mask: halfway to B, and B where the mask is 0.
    m.setParam("operation", {0.0});
    m.setParam("amount", {0.5});
    const Px over{0.4f + 0.1f * 0.5f, 0.2f + 0.3f * 0.5f, 0.1f + 0.6f * 0.5f, 0.5f + 0.8f * 0.5f};
    Px half;
    for (std::size_t c = 0; c < 4; ++c) half[c] = B[c] + (over[c] - B[c]) * 0.5f;
    near(r.px(m, 3, 3), half);
    m.setParam("amount", {1.0});
    Expression& mask = r.gen("out = vec4(0.0, 0.0, 0.0, x < 20 ? 1.0 : 0.0);");
    m.setInput("mask", &mask);
    near(r.px(m, 5, 3), over);
    near(r.px(m, 30, 3), B);
    // Without A: B unchanged by over.
    m.setInput("mask", nullptr);
    m.setInput("A", nullptr);
    near(r.px(m, 3, 3), B);
}

TEST_CASE("Starter macros: KeyMix, Dissolve, Switch, Copy", "[macro][starter]") {
    Rig r;
    Expression& a = r.gen("out = vec4(1.0, 0.0, 0.0, 1.0);");
    Expression& b = r.gen("out = vec4(0.0, 0.0, 1.0, 0.5);");
    Expression& mask = r.gen("out = vec4(0.0, 0.0, 0.0, x < 20 ? 1.0 : 0.25);");

    Expression& k = r.macro("KeyMix");
    k.setInput("B", &b);
    k.setInput("A", &a);
    near(r.px(k, 3, 3), {1, 0, 0, 1});  // no mask: A
    k.setInput("mask", &mask);
    near(r.px(k, 3, 3), {1, 0, 0, 1});
    near(r.px(k, 30, 3), {0.25f, 0, 0.75f, 0.625f});
    k.setParam("invert", {1.0});
    near(r.px(k, 3, 3), {0, 0, 1, 0.5f});

    Expression& d = r.macro("Dissolve");
    d.setInput("B", &b);
    d.setInput("A", &a);
    d.setParam("which", {0.25});
    near(r.px(d, 3, 3), {0.25f, 0, 0.75f, 0.625f});

    Expression& s = r.macro("Switch");
    s.setInput("inputs[0]", &b);
    s.setInput("inputs[1]", &a);
    near(r.px(s, 3, 3), {0, 0, 1, 0.5f});
    s.setParam("which", {1.0});
    near(r.px(s, 3, 3), {1, 0, 0, 1});
    s.setParam("which", {7.0});  // past the last: the last
    near(r.px(s, 3, 3), {1, 0, 0, 1});

    Expression& c = r.macro("Copy");
    c.setInput("B", &b);
    c.setInput("A", &mask);
    near(r.px(c, 30, 3), {0, 0, 1, 0.25f});  // A's alpha into B's
    c.setParamText("from_channel", "rgba.alpha");
    c.setParam("to", {0.0});  // into red
    near(r.px(c, 3, 3), {1, 0, 1, 0.5f});
}

TEST_CASE("Starter macros: Transform and FrameOffset", "[macro][starter]") {
    Rig r;
    // A ramp in x and y, and the frame number in blue.
    Expression& src = r.gen("out = vec4(float(x), float(y), float(frame), 1.0);");
    Expression& t = r.macro("Transform");
    t.setInput("src", &src);
    t.setParam("filter", {0.0});  // impulse: exact pixels
    t.setParam("translate", {3.0, -2.0});
    near(r.px(t, 10, 8), {7, 10, 1, 1});
    // Bilinear, half a pixel: the average of neighbours.
    t.setParam("filter", {1.0});
    t.setParam("translate", {0.5, 0.0});
    near(r.px(t, 10, 8), {9.5f, 8, 1, 1});
    // Rotate 90 degrees about (20, 10): output (x, y) reads input centre (20 + (y - 10), 10 - (x - 20)).
    t.setParam("filter", {0.0});
    t.setParam("translate", {0.0, 0.0});
    t.setParam("center", {20.0, 10.0});
    t.setParam("rotate", {90.0});
    near(r.px(t, 22, 11), {20.0f + 1.5f - 0.5f, 10.0f - 2.5f - 0.5f, 1, 1}, 1e-3f);
    // Scale 2 about the centre: output (25, 10) reads (22.5, 10.25) -> pixel (22, 10).
    t.setParam("rotate", {0.0});
    t.setParam("scale", {2.0, 2.0});
    near(r.px(t, 25, 10), {22, 10, 1, 1});
    // Moved outside: black.
    t.setParam("scale", {1.0, 1.0});
    t.setParam("translate", {30.0, 0.0});
    near(r.px(t, 10, 8), {0, 0, 0, 0});

    Expression& f = r.macro("FrameOffset");
    f.setInput("src", &src);
    f.setParam("offset", {-3.0});
    near(r.px(f, 2, 2, 10.0), {2, 2, 7, 1});
    f.setParam("hold", {1.0});
    f.setParam("hold_frame", {42.0});
    near(r.px(f, 2, 2, 10.0), {2, 2, 42, 1});
    near(r.px(f, 2, 2, 11.0), {2, 2, 42, 1});
    // Only that frame is loaded.
    auto frames = f.getFramesNeeded(RenderContext{10.0});
    REQUIRE(frames);
    // Hold: both branches of the ?: are listed (frame + offset and the hold frame).
    CHECK(std::find((*frames)[0].begin(), (*frames)[0].end(), 42.0) != (*frames)[0].end());
    CHECK((*frames)[0].size() <= 2);
}

TEST_CASE("Starter macros: Blur, Sharpen, Glow", "[macro][starter]") {
    Rig r;
    Expression& flat = r.gen("out = vec4(0.3, 0.5, 0.7, 1.0);");
    Expression& b = r.macro("Blur");
    b.setInput("src", &flat);
    near(r.px(b, 10, 10), {0.3f, 0.5f, 0.7f, 1});  // a flat image stays flat
    Expression& edge = r.gen("out = vec4(x < 20 ? 1.0 : 0.0);");
    b.setInput("src", &edge);
    b.setParam("size", {6.0});
    const float mid = r.px(b, 20, 10)[0];
    CHECK(mid > 0.2f);
    CHECK(mid < 0.8f);
    CHECK(r.px(b, 2, 10)[0] == Approx(1.0f));
    b.setParam("size", {0.0});
    CHECK(r.px(b, 19, 10)[0] == 1.0f);

    Expression& s = r.macro("Sharpen");
    s.setInput("src", &flat);
    near(r.px(s, 10, 10), {0.3f, 0.5f, 0.7f, 1});
    s.setInput("src", &edge);
    CHECK(r.px(s, 19, 10)[0] > 1.0f);  // overshoot at the edge
    CHECK(r.px(s, 20, 10)[0] < 0.0f);

    Expression& g = r.macro("Glow");
    Expression& hot = r.gen("out = vec4(x == 20 && y == 10 ? 50.0 : 0.1, 0.1, 0.1, 1.0);");
    g.setInput("src", &hot);
    g.setParam("size", {4.0});
    CHECK(r.px(g, 22, 10)[0] > 0.1f);              // glow spreads
    CHECK(r.px(g, 22, 10)[1] == Approx(0.1f));     // below the threshold: no glow
    CHECK(r.px(g, 2, 2)[0] == Approx(0.1f));
}

TEST_CASE("Starter macros: colour", "[macro][starter]") {
    Rig r;
    Expression& src = r.gen("out = vec4(0.2, 0.4, 0.8, 0.5);");

    Expression& g = r.macro("Grade");
    g.setInput("src", &src);
    near(r.px(g, 1, 1), {0.2f, 0.4f, 0.8f, 0.5f});
    g.setParam("blackpoint", {0.1, 0.1, 0.1});
    g.setParam("whitepoint", {0.9, 0.9, 0.9});
    g.setParam("lift", {0.05, 0.05, 0.05});
    g.setParam("gain", {1.2, 1.2, 1.2});
    g.setParam("multiply", {1.1, 1.1, 1.1});
    g.setParam("offset", {0.01, 0.01, 0.01});
    g.setParam("gamma", {2.0, 2.0, 2.0});
    auto nuke = [](float v) {
        const float A = 1.1f * (1.2f - 0.05f) / (0.9f - 0.1f), B = 0.01f + 0.05f - A * 0.1f;
        const float o = A * v + B;
        return o > 0 ? std::pow(o, 0.5f) : o;
    };
    near(r.px(g, 1, 1), {nuke(0.2f), nuke(0.4f), nuke(0.8f), 0.5f}, 2e-6f);

    Expression& e = r.macro("Exposure");
    e.setInput("src", &src);
    e.setParam("stops", {1.0});
    near(r.px(e, 1, 1), {0.4f, 0.8f, 1.6f, 0.5f});

    Expression& s = r.macro("Saturation");
    s.setInput("src", &src);
    s.setParam("saturation", {0.0});
    const float l = 0.2722287f * 0.2f + 0.6740818f * 0.4f + 0.0536895f * 0.8f;
    near(r.px(s, 1, 1), {l, l, l, 0.5f});
    s.setParam("saturation", {1.0});
    s.setParam("hue_shift", {120.0});
    const Px h = r.px(s, 1, 1);
    CHECK(0.2722287f * h[0] + 0.6740818f * h[1] + 0.0536895f * h[2] == Approx(l).epsilon(1e-5));  // luminance kept
    CHECK(h[2] < 0.8f);  // the blue moved

    Expression& inv = r.macro("Invert");
    inv.setInput("src", &src);
    near(r.px(inv, 1, 1), {0.8f, 0.6f, 0.2f, 0.5f});
    inv.setParam("channels", {2.0});
    near(r.px(inv, 1, 1), {0.2f, 0.4f, 0.8f, 0.5f});

    Expression& c = r.macro("Clamp");
    c.setInput("src", &src);
    c.setParam("maximum", {0.3});
    near(r.px(c, 1, 1), {0.2f, 0.3f, 0.3f, 0.3f});

    Expression& pre = r.macro("Premult");
    pre.setInput("src", &src);
    near(r.px(pre, 1, 1), {0.1f, 0.2f, 0.4f, 0.5f});
    Expression& un = r.macro("Unpremult");
    un.setInput("src", &pre);
    near(r.px(un, 1, 1), {0.2f, 0.4f, 0.8f, 0.5f});
}

TEST_CASE("Starter macros: Shuffle and Crop", "[macro][starter]") {
    Rig r;
    Expression& src = r.gen("out = vec4(0.1, 0.2, 0.3, 0.4); out.depth.Z = 7.0;");
    Expression& s = r.macro("Shuffle");
    s.setInput("src", &src);
    near(r.px(s, 1, 1), {0.1f, 0.2f, 0.3f, 0.4f});
    s.setParamText("red_channel", "rgba.alpha");
    s.setParamText("green_channel", "depth.Z");
    s.setParam("blue_from", {2.0});   // white
    s.setParam("alpha_from", {1.0});  // black
    near(r.px(s, 1, 1), {0.4f, 7.0f, 1.0f, 0.0f});
    CHECK(r.ev.sample(s, RenderContext{1.0}, 1, 1, "depth.Z") == 7.0f);  // other layers pass

    Expression& c = r.macro("Crop");
    Expression& one = r.gen("out = vec4(1.0);");
    c.setInput("src", &one);
    c.setParam("lower_left", {10.0, 5.0});
    c.setParam("upper_right", {30.0, 15.0});
    near(r.px(c, 20, 10), {1, 1, 1, 1});
    near(r.px(c, 5, 10), {0, 0, 0, 0});
    near(r.px(c, 20, 17), {0, 0, 0, 0});
    c.setParam("softness", {4.0});
    const float v = r.px(c, 11, 10)[0];  // 1.5 px inside the edge
    CHECK(v > 0.0f);
    CHECK(v < 1.0f);
}

TEST_CASE("Starter macros: generators", "[macro][starter]") {
    Rig r;
    Expression& k = r.macro("Constant");
    k.setParam("color", {0.1, 0.2, 0.3, 0.4});
    near(r.px(k, 3, 3), {0.1f, 0.2f, 0.3f, 0.4f});

    Expression& ramp = r.macro("Ramp");
    ramp.setParam("p0", {0.0, 10.0});
    ramp.setParam("p1", {40.0, 10.0});
    near(r.px(ramp, 19, 3), {0.4875f, 0.4875f, 0.4875f, 1.0f}, 1e-5f);  // pixel centre 19.5 of 40
    const Px q = r.px(ramp, 9, 3);
    CHECK(q[0] == Approx(9.5f / 40.0f));
    ramp.setParam("type", {2.0});  // radial from (0, 10), radius 40
    CHECK(r.px(ramp, 0, 10)[0] == Approx(std::sqrt(0.5f) / 40.0f));

    Expression& n = r.macro("Noise");
    n.setParam("size", {8.0});
    const Px a = r.px(n, 3, 3, 1.0), b = r.px(n, 3, 3, 30.0), c = r.px(n, 13, 7, 1.0);
    CHECK(a[3] == 1.0f);
    CHECK(a[0] >= 0.0f);
    CHECK(a[0] <= 1.0f);
    CHECK(a[0] != b[0]);  // evolves
    CHECK(a[0] != c[0]);  // varies

    Expression& v = r.macro("Vignette");
    v.setParam("area", {20.0, 10.0, 10.0, 5.0, 0.0});
    v.setParam("softness", {0.0001});
    near(r.px(v, 20, 10), {1, 1, 1, 1});
    near(r.px(v, 0, 0), {0, 0, 0, 1});
    Expression& src = r.gen("out = vec4(0.5, 0.5, 0.5, 1.0);");
    v.setInput("src", &src);
    v.setParam("amount", {0.5});
    near(r.px(v, 20, 10), {0.5f, 0.5f, 0.5f, 1});
    near(r.px(v, 0, 0), {0.25f, 0.25f, 0.25f, 1});
}

TEST_CASE("Starter macros 1080p", "[macro][starter][!benchmark]") {
    tc::graph::Graph g;
    tc::render::TileCache cache{1ull << 30};
    tc::render::Evaluator ev{cache};
    const Box2i hd{0, 0, 1920, 1080};
    Expression& plate = g.create<Expression>();
    plate.setFormat(hd);
    REQUIRE(problems(plate.setSource("out = vec4(fract(float(x) * 0.01), fract(float(y) * 0.013), 0.4, 1.0);")).empty());
    // After a knob edit (`edit` changes one per run), the plate cached: full size and zoomed out.
    auto bench = [&](const std::string& name, auto setup, auto edit) {
        Expression& m = g.create<Expression>();
        m.setFormat(hd);
        REQUIRE(problems(m.setSource(readMacro(name))).empty());
        setup(m);
        int k = 0;
        for (int step : {1, 2, 4}) {
            BENCHMARK(name + " step " + std::to_string(step)) {
                edit(m, ++k);
                return ev.sampled(&m, RenderContext{1.0}, hd, step).bounds().width();
            };
        }
    };
    (void)ev.readRegion(&plate, RenderContext{1.0}, hd);
    auto tweak = [](const char* knob, double base) {
        return [knob, base](Expression& m, int k) { m.setParam(knob, {base + 1e-4 * (k % 100)}); };
    };
    bench("Grade", [&](Expression& m) { m.setInput("src", &plate); }, [](Expression& m, int k) { m.setParam("gain", {1.2 + 1e-4 * (k % 100), 1.1, 1.0}); });
    bench("Merge", [&](Expression& m) { m.setInput("B", &plate); m.setInput("A", &plate); }, tweak("amount", 0.9));
    bench("Transform", [&](Expression& m) { m.setInput("src", &plate); }, tweak("rotate", 10.0));
    bench("Blur", [&](Expression& m) { m.setInput("src", &plate); }, tweak("size", 8.0));
    bench("Glow", [&](Expression& m) { m.setInput("src", &plate); }, tweak("threshold", 0.5));
    bench("Noise", [](Expression&) {}, tweak("evolution", 0.02));
}
