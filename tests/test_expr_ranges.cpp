// analyzeRanges: proven offset ranges of exact reads (loops over constants and knobs).
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/expr/kernel_args.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using namespace tc::expr;

namespace {

struct Ranges {
    bool bounded = false;
    long dxLo = 0, dxHi = 0, dyLo = 0, dyHi = 0;
    int frameOffset = 0;
};

// The ranges of sample site `site` with int uniforms (params) set to `ints` in declaration order.
Ranges ranges(const std::string& src, std::size_t site = 0, std::vector<std::int32_t> ints = {}) {
    const CompileResult r = compile(src, HostInterface{}, {.jit = false});
    INFO(formatDiagnostics(src, r.diagnostics));
    REQUIRE(r.ok());
    const ir::Function& f = r.program->function;
    REQUIRE(site < f.samples.size());
    const ir::SampleRef& s = f.samples[site];
    Ranges out;
    if (!s.bounded()) return out;
    std::vector<const void*> ptrs;
    std::vector<std::int32_t> lens;
    for (std::size_t i = 0; i < ints.size(); ++i) {
        ptrs.push_back(&ints[i]);
        lens.push_back(1);
    }
    ir::BoundContext ctx{.frame = 10, .width = 640, .height = 480, .uniforms = ptrs.data(), .uniformLength = lens.data(), .numUniforms = ptrs.size()};
    auto ev = [&](int e) {
        const auto v = ir::evaluate(s.bounds, e, ctx);
        REQUIRE(v);
        return static_cast<long>(*v);
    };
    out.bounded = true;
    out.dxLo = ev(s.dxLo);
    out.dxHi = ev(s.dxHi);
    out.dyLo = ev(s.dyLo);
    out.dyHi = ev(s.dyHi);
    out.frameOffset = s.frameOffset;
    return out;
}

}  // namespace

TEST_CASE("Ranges: constant offsets and loops over constants", "[expr][ranges]") {
    auto r = ranges("input s;\nout = s(x + 1, y - 2);");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == 1 && r.dxHi == 1 && r.dyLo == -2 && r.dyHi == -2));
    r = ranges("input s;\nout = s(x, y, frame - 3);");
    REQUIRE(r.bounded);
    CHECK(r.frameOffset == -3);
    // Inside a loop's body the counter passed the test: exactly the values read.
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -3; i < 3; i++) a += s(x + i, y + j);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -3 && r.dxHi == 2 && r.dyLo == -4 && r.dyHi == 4));
    // After the loop it includes the exit value (one past the last read).
    r = ranges("input s;\nint i = 0;\nfor (i = -3; i < 3; i++) {}\nout = s(x + i, y);");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -3 && r.dxHi == 3));
    // Decreasing, steps of 2, written as i = i - 2.
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 6; i >= -6; i = i - 2) a += s(x - i, y);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -6 && r.dxHi == 6 && r.dyLo == 0 && r.dyHi == 0));
    // A bound on the left: 3 > i.
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; 3 > i; ++i) a += s(x + 2 * i, y);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == 0 && r.dxHi == 4));
}

TEST_CASE("Ranges: loops over knobs, built-ins, min/max/clamp, while and break", "[expr][ranges]") {
    const std::string blur = "input s;\nparam int r = 2;\nvec4 a = vec4(0.0);\n"
                             "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j);\nout = a;";
    auto r = ranges(blur, 0, {3});
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -3 && r.dxHi == 3 && r.dyLo == -3 && r.dyHi == 3));
    r = ranges(blur, 0, {-2});  // the loop never runs: any range is fine, it must still evaluate
    CHECK(r.bounded);
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = x - 2; i <= x + 2; ++i) a += s(i, y);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -2 && r.dxHi == 2));
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 8; ++i) a += s(x + clamp(i - 4, -2, 2), y + min(i, 1));\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -2 && r.dxHi == 2 && r.dyLo == 0 && r.dyHi == 1));
    r = ranges("input s;\nint i = 0;\nwhile (i < 10) {\n  if (s(x + i, y).r > 0.5) break;\n  i++;\n}\nout = vec4(float(i));");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == 0 && r.dxHi == 9));
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < width; i += 64) a += s(x, y + (x > 3 ? i : -i));\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dyLo == -639 && r.dyHi == 639));
}

TEST_CASE("Ranges: what isn't proven stays unbounded", "[expr][ranges]") {
    // Data-dependent positions.
    CHECK_FALSE(ranges("input s;\nout = s(x + int(s(x, y).r * 10.0), y);", 1).bounded);
    // A loop whose test isn't on the counter.
    CHECK_FALSE(ranges("input s;\nvec4 a = vec4(0.0);\nint i = 0;\nfor (int k = 0; k < 3; ++k) { a += s(x + i, y); i++; }\nout = a;").bounded);
    // Not relative to x (an absolute column), computed frames, filtered reads.
    CHECK_FALSE(ranges("input s;\nout = s(3, y);").bounded);
    CHECK_FALSE(ranges("input s;\nout = s(x, y, int(s(x, y).r));", 1).bounded);
    CHECK_FALSE(ranges("input s;\nout = s(float(x) * 0.5, float(y) + 0.5);").bounded);
    // Counting up against a lower bound never ends: not a proven range.
    CHECK_FALSE(ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i > -3; ++i) { a += s(x + i, y); if (i > 5) break; }\nout = a;").bounded);
}

TEST_CASE("Ranges: filtered reads at x + real offsets (constants, real knobs), widened by the filter", "[expr][ranges]") {
    // p in [x + 0, x + 1]: bilinear taps floor(p - 0.5) .. + 1, so [-1, 1]; one more pixel each side.
    auto r = ranges("input s;\nout = s(float(x) + 0.5, float(y) + 0.5);");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -2 && r.dxHi == 2 && r.dyLo == -2 && r.dyHi == 2));
    // Impulse: floor(p), plus a pixel.
    r = ranges("input s;\nout = s(float(x) + 0.25, float(y - 3) + 0.5, impulse);");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -1 && r.dxHi == 2 && r.dyLo == -4 && r.dyHi == -1));
    // lanczos6 (radius 3), double positions, a loop counter converted.
    r = ranges("input s;\ndvec4 a = dvec4(0.0);\nfor (int i = -2; i <= 2; ++i) a += s(double(x + i) + 0.5d, double(y) + 0.5d, lanczos6);\nout = vec4(a);");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -2 - 4 && r.dxHi == 3 + 3 && r.dyLo == -4 && r.dyHi == 4));
    // Computed positions (scaled, data-dependent) stay unproven.
    CHECK_FALSE(ranges("input s;\nout = s(float(x) * 1.01, float(y));").bounded);
    CHECK_FALSE(ranges("input s;\nout = s(float(x) + s(x, y).r, float(y));", 1).bounded);
}

TEST_CASE("Filtered reads with proven footprints: windows, ROIs and bits as the reference", "[expr][ranges]") {
    // A plate across tile seams with negative coordinates; translates by a float knob with every
    // kind of filter, float and double positions, a missing channel and a NaN or huge knob.
    constexpr tc::core::Box2i box{-20, -10, 300, 270};
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(box);
    plate.setClampAlpha(false);
    REQUIRE(plate.setSource("out = vec4(float(x % 13) / 13.0, float(y % 7) / 7.0, sin(float(x * y) * 0.01), fract(float(x + 2 * y) / 37.0));").empty());
    for (const char* filter : {"impulse", "bilinear", "cubic", "mitchell", "lanczos6"})
        for (const bool dbl : {false, true}) {
            CAPTURE(filter, dbl);
            auto& e = g.create<tc::nodes::Expression>();
            const std::string conv = dbl ? "double" : "float";
            const std::string pos = dbl ? "dvec2" : "vec2";
            const std::string src = "input s;\nparam " + pos + " pos = " + pos + "(2.3, -1.6);\n" +
                                    "out = vec4(s(" + conv + "(x) + 0.5 - pos.x, " + conv + "(y) + 0.5 + pos.y, " + filter + "));\n" +
                                    "out.depth.Z = float(s(" + conv + "(x) - pos.y, " + conv + "(y) + pos.x, " + filter + ").depth.Z);";
            REQUIRE(e.setSource(src).empty());
            REQUIRE(g.connect(e, 0, &plate));
            for (const auto& s : e.program()->function.samples) CHECK(s.bounded());
            // The ROI follows the knob: a neighbourhood, not the whole input.
            const tc::core::Box2i roi = e.getRegionsOfInterest({1.0}, tc::core::Box2i{0, 0, 64, 64})[0];
            CHECK(roi.x1 >= -8);
            CHECK(roi.x2 <= 72);
            CHECK(roi.y1 >= -8);
            CHECK(roi.y2 <= 72);
            for (const std::vector<double> knob : {std::vector<double>{2.3, -1.6}, {-17.75, 40.5}, {std::nan(""), 1.0}, {1e9, 0.0}}) {
                e.setParam("pos", knob);
                std::vector<tc::image::ImageBuffer> results;
                for (const Backend b : kJitAvailable ? std::vector<Backend>{Backend::Interpreter, Backend::Jit} : std::vector<Backend>{Backend::Interpreter}) {
                    e.setBackend(b);
                    tc::render::TileCache cache(256ull << 20);
                    tc::render::Evaluator ev(cache);
                    results.push_back(ev.readRegion(&e, {1.0}, box));
                }
                const auto& a = results.front();
                const auto& c = results.back();
                for (int ch = 0; ch < int(a.channelCount()); ++ch)
                    for (int y = box.y1; y < box.y2; ++y)
                        for (int x = box.x1; x < box.x2; ++x)
                            if (const float u = a.at(ch, x, y), w = c.at(ch, x, y); std::memcmp(&u, &w, sizeof(float)) != 0)
                                FAIL(filter << (dbl ? " double" : " float") << " knob " << knob[0] << ": differs at " << x << "," << y
                                            << " channel " << ch << ": " << u << " vs " << w);
            }
        }
}

namespace {

// Every site's ranges (sites aren't numbered in source order).
std::vector<Ranges> allRanges(const std::string& src, std::vector<std::int32_t> ints = {}) {
    const CompileResult r = compile(src, HostInterface{}, {.jit = false});
    INFO(formatDiagnostics(src, r.diagnostics));
    REQUIRE(r.ok());
    std::vector<Ranges> out;
    for (std::size_t k = 0; k < r.program->function.samples.size(); ++k) out.push_back(ranges(src, k, ints));
    return out;
}
bool has(const std::vector<Ranges>& rs, long dxLo, long dxHi, long dyLo, long dyHi) {
    return std::any_of(rs.begin(), rs.end(), [&](const Ranges& r) {
        return r.bounded && r.dxLo == dxLo && r.dxHi == dxHi && r.dyLo == dyLo && r.dyHi == dyHi;
    });
}

}  // namespace

TEST_CASE("Ranges: min, max and clamp bound values the analysis can't follow (variable radii)", "[expr][ranges]") {
    // A radius from the image, capped: the loops read within [-cap, cap].
    const std::string capped = "input s;\nint r = min(int(s(x, y).a * 8.0), 5);\nvec4 a = vec4(0.0);\n"
                               "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j);\nout = a;";
    auto rs = allRanges(capped);
    CHECK(has(rs, 0, 0, 0, 0));    // the radius read
    CHECK(has(rs, -5, 5, -5, 5));  // the blur
    // clamp with a knob, and an asymmetric loop.
    rs = allRanges("input s;\nparam int maxr = 3;\nint r = clamp(int(s(x, y).g), 0, maxr);\nvec4 a = vec4(0.0);\n"
                   "for (int i = 0; i <= r; ++i) a += s(x - i, y + 2 * i);\nout = a;",
                   {7});
    CHECK(has(rs, -7, 0, 0, 14));
    // max gives only a lower bound: a read above it isn't proven.
    rs = allRanges("input s;\nint r = max(int(s(x, y).g), 2);\nvec4 a = vec4(0.0);\nfor (int i = 0; i < r; ++i) a += s(x + i, y);\nout = a;");
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 1);
    // Uncapped: nothing to prove.
    rs = allRanges("input s;\nint r = int(s(x, y).a * 8.0);\nvec4 a = vec4(0.0);\nfor (int i = -r; i <= r; ++i) a += s(x + i, y);\nout = a;");
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 1);
    // After a loop that may not run, the counter is its start: unbounded here.
    rs = allRanges("input s;\nint r = int(s(x, y).a * 8.0);\nint j = 0;\nfor (j = r; j <= 3; j++) {}\nout = s(x + j, y);");
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 1);
}

TEST_CASE("Ranges: through / and % by constants (a loop over k reading k % n, k / n)", "[expr][ranges]") {
    auto rs = allRanges("input s;\nvec4 a = vec4(0.0);\nfor (int k = 0; k < 25; ++k) a += s(x + k % 5 - 2, y + k / 5 - 2);\nout = a;");
    CHECK(has(rs, -2, 2, -2, 2));
    // Negative values: % keeps the sign of the value, at most |n| - 1; / truncates; negative divisors.
    rs = allRanges("input s;\nvec4 a = vec4(0.0);\nfor (int k = -12; k <= 12; ++k) a += s(x + k % 5, y + k / -4);\nout = a;");
    CHECK(has(rs, -4, 4, -3, 3));
    rs = allRanges("input s;\nvec4 a = vec4(0.0);\nfor (int k = 3; k <= 7; ++k) a += s(x + k % 10, y + k / 2);\nout = a;");
    CHECK(has(rs, 0, 7, 1, 3));  // k % 10 is k here, but the analysis only keeps the sign
    // A knob divided; mod() floored ([0, n - 1] for n > 0, [n + 1, 0] below); by 0 gives 0.
    rs = allRanges("input s;\nparam int r = 6;\nvec4 a = vec4(0.0);\nfor (int i = -r; i <= r; ++i) a += s(x + i / 2, y + mod(i, -3));\nout = a;",
                   {9});
    CHECK(has(rs, -4, 4, -2, 0));
    rs = allRanges("input s;\nint d = int(s(x, y).r * 100.0);\nout = s(x + d % 3, y + mod(d, 4) + d / 0);");
    CHECK(has(rs, -2, 2, 0, 3));
    // Data-dependent values divided stay unbounded; x itself can't be divided.
    rs = allRanges("input s;\nint d = int(s(x, y).r * 100.0);\nout = s(x + d / 3, y);");
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 1);
    rs = allRanges("input s;\nout = s(x / 2, y);");
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 0);
}

TEST_CASE("Ranges: loop counters changed in the body (steps through adds and joins)", "[expr][ranges]") {
    // `i += 2` on some iterations before ++i: steps of 1 or 3, the counter in [0, 8] in the body.
    auto rs = allRanges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 9; ++i) {\n  a += s(x + i, y);\n  if (s(x, y).r > 0.5) i += 2;\n  a += s(x, y + i);\n}\nout = a;");
    CHECK(has(rs, 0, 8, 0, 0));
    CHECK(has(rs, 0, 0, 0, 10));  // after the += 2: up to 8 + 2
    // A while loop stepping by 2 or 4 down from 10 to above -3; the exit value bounds reads after it.
    rs = allRanges("input s;\nvec4 a = vec4(0.0);\nint j = 10;\nwhile (j > -3) {\n  a += s(x, y + j);\n  j -= s(x, y).g > 0.5 ? 2 : 4;\n}\nout = a + s(x + j, y);");
    CHECK(has(rs, 0, 0, -2, 10));
    CHECK(has(rs, -6, 10, 0, 0));  // after the loop: [-2 - 4, 10]
    // Rendered (in Debug the interpreter checks every windowed read lies in its window) on both
    // backends, the same bits.
    {
        constexpr tc::core::Box2i box{-20, -10, 300, 270};
        tc::graph::Graph g;
        auto& plate = g.create<tc::nodes::Expression>();
        plate.setFormat(box);
        REQUIRE(plate.setSource("out = vec4(fract(float(x * 7 + y) / 13.0), fract(float(x + 3 * y) / 11.0), 0.5, 1.0);").empty());
        for (const char* src : {"input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 9; ++i) {\n  a += s(x + i, y);\n  if (s(x, y).r > 0.5) i += 2;\n  a += s(x, y + i);\n}\nout = a;",
                                "input s;\nvec4 a = vec4(0.0);\nint j = 10;\nwhile (j > -3) {\n  a += s(x, y + j);\n  j -= s(x, y).g > 0.5 ? 2 : 4;\n}\nout = a + s(x + j, y);"}) {
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource(src).empty());
            REQUIRE(g.connect(e, 0, &plate));
            std::vector<tc::image::ImageBuffer> out;
            for (const Backend b : kJitAvailable ? std::vector<Backend>{Backend::Interpreter, Backend::Jit} : std::vector<Backend>{Backend::Interpreter}) {
                e.setBackend(b);
                tc::render::TileCache cache(256ull << 20);
                tc::render::Evaluator ev(cache);
                out.push_back(ev.readRegion(&e, {1.0}, box));
            }
            for (std::size_t k = 1; k < out.size(); ++k)
                for (int ch = 0; ch < 4; ++ch)
                    for (int y = box.y1; y < box.y2; ++y)
                        for (int x = box.x1; x < box.x2; ++x)
                            if (const float u = out[0].at(ch, x, y), w = out[k].at(ch, x, y); std::memcmp(&u, &w, sizeof(float)) != 0)
                                FAIL("JIT differs at " << x << "," << y);
        }
    }
    // The counter changed on every iteration (steps of 2): i in [0, 2] at the test, i + 1 read.
    const Ranges every = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 3; ++i) { i += 1; a += s(x + i, y); }\nout = a;");
    CHECK(every.bounded);
    CHECK(every.dxLo == 1);
    CHECK(every.dxHi == 3);
    // Steps of both signs (or 0) aren't a counter: unbounded.
    rs = allRanges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 9; ++i) {\n  if (s(x, y).r > 0.5) i -= 1;\n  a += s(x + i, y);\n}\nout = a;");
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 1);  // only s(x, y)
}

TEST_CASE("Filtered reads at NaN or infinite positions read NaN with every filter, proven or not", "[expr][ranges]") {
    // clamp() passes NaN (GLSL order), so a proven read can still see one; it must not read a
    // pixel at its view's edge (which follows the tile's ROI).
    constexpr tc::core::Box2i box{-20, -10, 300, 270};
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(box);
    REQUIRE(plate.setSource("out = vec4(fract(float(x * 7 + y) / 13.0), 0.25, 0.5, 1.0);").empty());
    const std::string bad = "float n = (x + y) % 5 == 0 ? sqrt(-1.0) : (x + y) % 5 == 1 ? 1.0 / 0.0 : 0.25;\n";
    for (const char* filter : {"impulse", "bilinear", "cubic", "lanczos4"}) {
        INFO(filter);
        auto& proven = g.create<tc::nodes::Expression>();
        REQUIRE(proven.setSource("input s;\n" + bad + "out = s(float(x) + 0.5 + clamp(n, -1.0, 1.0), float(y) + 0.5, " + filter + ");").empty());
        REQUIRE(g.connect(proven, 0, &plate));
        REQUIRE(proven.program()->function.samples.back().bounded());
        auto& unproven = g.create<tc::nodes::Expression>();
        REQUIRE(unproven.setSource("input s;\n" + bad + "out = s(float(x) + 0.5 + n, float(y) + 0.5, " + filter + ");").empty());
        REQUIRE(g.connect(unproven, 0, &plate));
        for (const Backend b : kJitAvailable ? std::vector<Backend>{Backend::Interpreter, Backend::Jit} : std::vector<Backend>{Backend::Interpreter}) {
            proven.setBackend(b);
            unproven.setBackend(b);
            tc::render::TileCache cache(256ull << 20);
            tc::render::Evaluator ev(cache);
            const auto a = ev.readRegion(&proven, {1.0}, box), c = ev.readRegion(&unproven, {1.0}, box);
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x) {
                    const int k = (x + y) % 5;  // truncated, as the DSL's %
                    const float u = a.at(0, x, y), w = c.at(0, x, y);
                    // clamp() passes NaN only (an infinite n clamps to 1: a finite position).
                    if (k == 0 && !(u != u)) FAIL("proven read at NaN isn't NaN at " << x << "," << y << ": " << u);
                    if ((k == 0 || k == 1) && !(w != w)) FAIL("unproven read at a non-finite position isn't NaN at " << x << "," << y << ": " << w);
                    if (k != 0 && k != 1 && std::memcmp(&u, &w, sizeof u) != 0) FAIL("differs at " << x << "," << y);
                }
        }
    }
}

TEST_CASE("Ranges: a declared read radius bounds any position", "[expr][ranges]") {
    // Data-dependent exact reads: [-4, 4] on x; y stays exact.
    auto rs = allRanges("input s max 4;\nout = s(x + int(s(x, y).r * 100.0), y);");
    CHECK(has(rs, 0, 0, 0, 0));
    CHECK(has(rs, -4, 4, 0, 0));
    // Tighter proofs keep theirs; an int param as the radius (with its value), and its negative is 0.
    rs = allRanges("param int r = 3;\ninput s max r;\nout = s(x + 1, y + int(s(x, y).g * 1e6));", {5});
    CHECK(has(rs, 1, 1, -5, 5));
    rs = allRanges("param int r = 3;\ninput s max r;\nout = s(x + 1, y + int(s(x, y).g * 1e6));", {-7});
    CHECK(has(rs, 0, 0, 0, 0));  // both the inner read and x + 1 clamped to x
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 2);
    // Filtered: the position within r of the pixel's centre, [x - r, x + r + 1] as integers, widened
    // by the filter (bilinear: 2 below, 1 above).
    rs = allRanges("input s max 4;\nvec2 mv = s(x, y).rg * 50.0;\nout = s(float(x) + 0.5 + mv.x, float(y) + 0.5 + mv.y);");
    CHECK(has(rs, -4 - 2, 5 + 1, -4 - 2, 5 + 1));
    // Optional inputs, arrays (every element), `in`, other inputs unaffected.
    rs = allRanges("input a;\noptional input b max 2;\nint d = int(in.r * 9.0);\nout = a(x + d, y) + b(x + d, y - d);");
    CHECK(has(rs, -2, 2, -2, 2));
    CHECK(std::count_if(rs.begin(), rs.end(), [](const Ranges& r) { return r.bounded; }) == 2);  // in, and b
}

TEST_CASE("Read radius: messages", "[expr][ranges]") {
    auto first = [](const std::string& src) {
        const CompileResult r = compile(src, HostInterface{}, {.jit = false});
        return r.diagnostics.empty() ? std::string() : r.diagnostics[0].message;
    };
    CHECK(first("input s max;\nout = s(x, y);").find("a read radius is a whole number of pixels or an int param") != std::string::npos);
    CHECK(first("input s max 100000;\nout = s(x, y);").find("0 to 65536") != std::string::npos);
    CHECK(first("param float r = 2.0;\ninput s max r;\nout = s(x, y);").find("'r' is not an int param") != std::string::npos);
    CHECK(first("param int radius = 2;\ninput s max radiu;\nout = s(x, y);").find("did you mean 'radius'") != std::string::npos);
    CHECK(first("input s max 2, t max 3;\nout = s(x, y) + t(x, y);").empty());
    CHECK(first("input p[] max 2;\nout = vec4(0.0);").empty());
    // Frame radii.
    CHECK(first("input s frames;\nout = s(x, y);").find("a frame radius is a whole number of frames or an int param") != std::string::npos);
    CHECK(first("input s frames 300;\nout = s(x, y);").find("a frame radius is 0 to 256 frames") != std::string::npos);
    CHECK(first("param float r = 2.0;\ninput s frames r;\nout = s(x, y);").find("'r' is not an int param") != std::string::npos);
    CHECK(first("input s max 2 frames 3, t frames 1 max 4;\nout = s(x, y) + t(x, y);").empty());
    CHECK(first("param int r = 1;\ninput s frames r;\nout = s(x, y, frame + 1);").empty());
}

#include "tc/expr/kernel_args.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

TEST_CASE("Frame radius: frames clamped to frame +- r, loaded without a frame window, the same pixels as the clamp by hand", "[expr][ranges]") {
    constexpr tc::core::Box2i box{-20, -10, 300, 140};
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(box);
    REQUIRE(plate.setSource("out = vec4(float(frame) * 0.01 + fract(float(x * 7 + y) / 13.0), float(frame), 0.5, 1.0);").empty());
    auto make = [&](const std::string& src) {
        auto& e = g.create<tc::nodes::Expression>();
        REQUIRE_FALSE(e.setSource(src).hasErrors());  // the hand clamp warns until its window is set
        REQUIRE(g.connect(e, 0, &plate));
        return &e;
    };
    const tc::graph::RenderContext ctx{10.0};
    auto frames = [&](tc::nodes::Expression* e) {
        const auto f = e->getFramesNeeded(ctx);
        REQUIRE(f);
        return std::vector<double>((*f)[0].begin(), (*f)[0].end());
    };
    // Computed frames: frame +- 2 loaded, no warning.
    const std::string d = "int d = int(s(x, y).r * 40.0) % 9 - 4;\n";
    auto* radius = make("input s frames 2;\n" + d + "out = s(x, y, frame + d);");
    CHECK(frames(radius) == std::vector<double>{8, 9, 10, 11, 12});
    CHECK(radius->diagnostics().empty());
    // Exact frames stay exact (one frame), clamped to the radius.
    CHECK(frames(make("input s frames 2;\nout = s(x, y, frame - 1);")) == std::vector<double>{9});
    CHECK(frames(make("input s frames 2;\nout = s(x, y, frame + 5);")) == std::vector<double>{12});
    // A knob: its value at the frame (clamped to 0..256).
    auto* knob = make("param int r = 1;\ninput s frames r;\n" + d + "out = s(x, y, frame + d);");
    CHECK(frames(knob) == std::vector<double>{9, 10, 11});
    knob->setParam("r", {3.0});
    CHECK(frames(knob) == std::vector<double>{7, 8, 9, 10, 11, 12, 13});
    knob->setParam("r", {-4.0});
    CHECK(frames(knob) == std::vector<double>{10});
    knob->setParam("r", {2.0});
    // The same pixels as the clamp written by hand with a frame window, on both backends.
    auto* byHand = make("input s;\n" + d + "out = s(x, y, clamp(frame + d, frame - 2, frame + 2));");
    byHand->setFrameWindow(-2, 2);
    for (const Backend b : kJitAvailable ? std::vector<Backend>{Backend::Interpreter, Backend::Jit} : std::vector<Backend>{Backend::Interpreter}) {
        for (auto* e : {radius, knob, byHand}) e->setBackend(b);
        tc::render::TileCache cache(512ull << 20);
        tc::render::Evaluator ev(cache);
        const auto want = ev.readRegion(byHand, ctx, box);
        for (auto* e : {radius, knob}) {
            const auto got = ev.readRegion(e, ctx, box);
            for (int ch = 0; ch < 2; ++ch)
                for (int y = box.y1; y < box.y2; ++y)
                    for (int x = box.x1; x < box.x2; ++x)
                        if (const float u = got.at(ch, x, y), w = want.at(ch, x, y); std::memcmp(&u, &w, sizeof u) != 0)
                            FAIL("differs at " << x << "," << y << ": " << u << " vs " << w);
        }
    }
}

TEST_CASE("Kernel calls build windows for bounded neighbourhood reads only", "[expr][ranges]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 300, 200});
    REQUIRE(src.setSource("out = vec4(float(x), float(y), 0.0, 1.0);").empty());
    const std::string script = "input s;\nvec4 a = vec4(0.0);\n"
                               "for (int i = -2; i <= 2; ++i) a += s(x + i, y);\n"  // windowed
                               "a += s(x, y);\n"                                     // one pixel, in the same group
                               "a += s(x + int(a.r), y);\n"                          // data-dependent: never
                               "out = a;";
    const CompileResult r = compile(script, HostInterface{}, {.jit = false});
    REQUIRE(r.ok());
    const std::vector<tc::image::TileView> views{ev.view(&src, {1.0}, src.format())};
    const std::vector<int> frames{1};
    const InputFrames in{views, frames};
    ExecContext ctx;
    ctx.frame = 1;
    ctx.inputs = std::span<const InputFrames>(&in, 1);
    tc::image::ImageBuffer out(tc::core::Box2i{250, 10, 270, 26}, tc::image::rgbaChannels());
    const KernelCall call(r.program->interp.samples, r.program->interp.uniforms, ctx, out.bounds(), r.program->function.outputs, &out);
    const KernelArgs& a = call.args();
    // Sites aren't numbered in source order: find them by what was proven.
    const auto& samples = r.program->function.samples;
    REQUIRE(samples.size() == 3);
    int loop = -1, single = -1, data = -1;
    for (int k = 0; k < 3; ++k) {
        if (!samples[std::size_t(k)].bounded()) data = k;
        else if (samples[std::size_t(k)].bounds.size() > 4) loop = k;  // more than four constants
        else single = k;
    }
    REQUIRE((loop >= 0 && single >= 0 && data >= 0));
    CHECK(a.windowStride[loop] == 20 + 4);  // [-2, 2] widened
    CHECK(a.windowStride[single] == 24);  // shares the window of its group (same input and frame)
    CHECK(a.windowStride[data] == 0);
    CHECK(a.windowBox[4 * loop] == 248);
    CHECK(a.windowBox[4 * loop + 2] == 272);
    auto at = [&](int x, int y) {
        return *reinterpret_cast<const float*>(a.windowPlanes[4 * loop] + 4 * (std::intptr_t(y) * a.windowStride[loop] + x));
    };
    CHECK(at(255, 12) == 255.0f);
    CHECK(at(256, 12) == 256.0f);  // across the tile seam

    // Only one-pixel reads (in a group of their own): no window.
    const CompileResult one = compile("input s;\nout = s(x, y) + s(x, y, frame - 1);", HostInterface{}, {.jit = false});
    REQUIRE(one.ok());
    const KernelCall call1(one.program->interp.samples, one.program->interp.uniforms, ctx, out.bounds(), one.program->function.outputs, &out);
    for (std::size_t k = 0; k < one.program->function.samples.size(); ++k) CHECK(call1.args().windowStride[k] == 0);
}

TEST_CASE("Variable-radius blur: the proven (windowed) path gives the same bits as the unproven one", "[expr][ranges]") {
    // Capped at 6 with alpha * 6 < 6: the same radii either way; only the proof differs.
    constexpr tc::core::Box2i box{-20, -10, 300, 270};  // across tile seams
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(box);
    plate.setClampAlpha(false);
    REQUIRE(plate.setSource("out = vec4(float(x % 13) / 13.0, float(y % 7) / 7.0, 0.5, fract(float(x + 2 * y) / 37.0));").empty());
    auto blur = [&](const char* radius) {
        auto& e = g.create<tc::nodes::Expression>();
        const std::string src = std::string("input s;\nint r = ") + radius + ";\nvec3 a = vec3(0.0);\n"
                                "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j).rgb;\n"
                                "out.rgb = a / float((2 * r + 1) * (2 * r + 1));";
        REQUIRE(e.setSource(src).empty());
        REQUIRE(g.connect(e, 0, &plate));
        return &e;
    };
    tc::nodes::Expression* capped = blur("min(int(s(x, y).a * 6.0), 6)");
    tc::nodes::Expression* uncapped = blur("int(s(x, y).a * 6.0)");
    REQUIRE(capped->program()->function.samples.size() == 2);
    CHECK(std::any_of(capped->program()->function.samples.begin(), capped->program()->function.samples.end(),
                      [](const ir::SampleRef& r) { return r.bounded() && r.bounds.size() > 2; }));
    // The capped script requests a neighbourhood, not the whole input.
    CHECK(capped->getRegionsOfInterest({1.0}, tc::core::Box2i{0, 0, 64, 64})[0] == (tc::core::Box2i{-6, -6, 70, 70}));
    for (const Backend b : kJitAvailable ? std::vector<Backend>{Backend::Interpreter, Backend::Jit} : std::vector<Backend>{Backend::Interpreter}) {
        capped->setBackend(b);
        uncapped->setBackend(b);
        tc::render::TileCache cache(256ull << 20);
        tc::render::Evaluator ev(cache);
        const auto a = ev.readRegion(capped, {1.0}, box), c = ev.readRegion(uncapped, {1.0}, box);
        for (int ch = 0; ch < 3; ++ch)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x)
                    if (const float u = a.at(ch, x, y), w = c.at(ch, x, y); std::memcmp(&u, &w, sizeof(float)) != 0)
                        FAIL("differs at " << x << "," << y << " channel " << ch << ": " << u << " vs " << w);
    }
}

TEST_CASE("Read radius: the same bits as the clamp written by hand (unproven), NaN and huge positions too", "[expr][ranges]") {
    constexpr tc::core::Box2i box{-20, -10, 300, 270};  // across tile seams
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(box);
    REQUIRE(plate.setSource("float v = fract(float(x * 7 + y * 13) / 29.0) * 2.0 - 1.0;\n"
                            "if ((x + y) % 23 == 0) v = sqrt(-1.0);\n"
                            "if ((x * y) % 31 == 5) v = 1e30;\n"
                            "out = vec4(v, fract(float(x) / 9.0), float(y) * 0.01, 1.0);").empty());
    auto& radius = g.create<tc::nodes::Expression>();
    REQUIRE(radius.setSource("param int r = 3;\ninput s max r;\nfloat v = s(x, y).r;\nint d = int(v * 10.0);\n"
                             "out = s(x + d, y - d) * 0.5 + s(float(x) + 0.5 + v * 6.0, float(y) + 0.5 - v * 5.0, cubic);").empty());
    auto& hand = g.create<tc::nodes::Expression>();
    REQUIRE(hand.setSource("param int r = 3;\ninput s;\nfloat v = s(x, y).r;\nint d = int(v * 10.0);\n"
                           "int px = x + d;\nint py = y - d;\n"
                           "px = x - r < px ? px : x - r; px = x + r < px ? x + r : px;\n"
                           "py = y - r < py ? py : y - r; py = y + r < py ? y + r : py;\n"
                           "float cx = float(x) + 0.5;\nfloat cy = float(y) + 0.5;\n"
                           "float qx = cx + v * 6.0;\nfloat qy = cy - v * 5.0;\n"
                           "qx = cx - float(r) < qx ? qx : cx - float(r); qx = cx + float(r) < qx ? cx + float(r) : qx;\n"
                           "qy = cy - float(r) < qy ? qy : cy - float(r); qy = cy + float(r) < qy ? cy + float(r) : qy;\n"
                           "out = s(px, py) * 0.5 + s(qx, qy, cubic);").empty());
    REQUIRE(g.connect(radius, 0, &plate));
    REQUIRE(g.connect(hand, 0, &plate));
    // Exact reads [-3, 3]; cubic at [x - 3, x + 4] widened by 3 below and 2 above: [-6, 6].
    CHECK(radius.getRegionsOfInterest({1.0}, tc::core::Box2i{0, 0, 64, 64})[0] == (tc::core::Box2i{-6, -6, 70, 70}));
    CHECK(hand.getRegionsOfInterest({1.0}, tc::core::Box2i{0, 0, 64, 64})[0] == box);
    for (const int r : {3, 0, 11}) {
        radius.setParam("r", {double(r)});
        hand.setParam("r", {double(r)});
        for (const Backend b : kJitAvailable ? std::vector<Backend>{Backend::Interpreter, Backend::Jit} : std::vector<Backend>{Backend::Interpreter}) {
            radius.setBackend(b);
            hand.setBackend(b);
            tc::render::TileCache cache(256ull << 20);
            tc::render::Evaluator ev(cache);
            const auto a = ev.readRegion(&radius, {1.0}, box), c = ev.readRegion(&hand, {1.0}, box);
            for (int ch = 0; ch < 4; ++ch)
                for (int y = box.y1; y < box.y2; ++y)
                    for (int x = box.x1; x < box.x2; ++x)
                        if (const float u = a.at(ch, x, y), w = c.at(ch, x, y); std::memcmp(&u, &w, sizeof(float)) != 0)
                            FAIL("r " << r << ": differs at " << x << "," << y << " channel " << ch << ": " << u << " vs " << w);
        }
    }
}

#include <catch2/benchmark/catch_benchmark.hpp>

#include <cstdio>

#if defined(TC_HAS_JIT)
#include "tc/expr/jit.h"
#endif

#include "fixtures/constant.h"

TEST_CASE("Variable-radius blur 1080p: a radius from the image, capped with min", "[!benchmark][expr][ranges]") {
    // A plate whose alpha holds the radius (0..8 across x), and three blurs over it:
    // capped: r = min(int(alpha * 8), maxr) with maxr = 8 (never reached: the same pixels as
    // uncapped), reads proven within [-maxr, maxr]; uncapped: r = int(alpha * 8), unproven (the
    // whole input, the slow path); fixed: a constant radius 4 (proven, for scale).
    constexpr tc::core::Box2i hd{0, 0, 1920, 1080};
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(hd);
    plate.setClampAlpha(false);
    REQUIRE(plate.setSource("out = vec4(float(x % 97) / 97.0, float(y % 89) / 89.0, 0.5, fract(float(x) / 640.0));").empty());
    const char* blurs[][2] = {
        {"capped", "input s;\nparam int maxr = 8;\nparam float k = 1.0;\nint r = min(int(s(x, y).a * 8.0), maxr);\n"
                                          "vec3 a = vec3(0.0);\nfor (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j).rgb;\n"
                                          "out.rgb = a / float((2 * r + 1) * (2 * r + 1)) * k;"},
        {"uncapped", "input s;\nparam float k = 1.0;\nint r = int(s(x, y).a * 8.0);\n"
                                 "vec3 a = vec3(0.0);\nfor (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j).rgb;\n"
                                 "out.rgb = a / float((2 * r + 1) * (2 * r + 1)) * k;"},
        {"fixed r4", "input s;\nparam float k = 1.0;\nint r = 4;\n"
                           "vec3 a = vec3(0.0);\nfor (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j).rgb;\n"
                           "out.rgb = a / float((2 * r + 1) * (2 * r + 1)) * k;"},
    };
    for (int threads : {1, 0}) {
        tc::render::TileCache cache(2ull << 30);
        tc::render::Evaluator ev(cache, {threads});
        (void)ev.readRegion(&plate, tc::graph::RenderContext{1.0}, hd);  // the plate cached
        double v = 1.0;
        for (const auto& [name, src] : blurs) {
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource(src).empty());
            REQUIRE(g.connect(e, 0, &plate));
            BENCHMARK(std::string(threads == 1 ? "1 thread " : "all threads ") + name) {
                e.setParam("k", {v += 1e-6});
                return ev.readRegion(&e, tc::graph::RenderContext{1.0}, hd).at(0, 10, 10);
            };
        }
    }
}

TEST_CASE("Filtered reads 1080p: translate and a filtered blur, 1 and 12 threads", "[!benchmark][expr][ranges]") {
    tc::graph::Graph g;
    const tc::core::Box2i full{0, 0, 1920, 1080};
    auto& plate = g.create<tc::fixtures::Constant>(full, std::array{0.5f, 0.25f, 0.125f, 1.0f});
    struct Case {
        const char* name;
        std::string src;
    };
    const std::vector<Case> cases{
        {"translate bilinear", "input A;\nparam vec2 pos = vec2(2.3, -1.6);\nparam int gen;\nout = A(float(x) + 0.5 - pos.x, float(y) + 0.5 - pos.y);"},
        {"translate cubic", "input A;\nparam vec2 pos = vec2(2.3, -1.6);\nparam int gen;\nout = A(float(x) + 0.5 - pos.x, float(y) + 0.5 - pos.y, cubic);"},
        {"translate lanczos4", "input A;\nparam vec2 pos = vec2(2.3, -1.6);\nparam int gen;\nout = A(float(x) + 0.5 - pos.x, float(y) + 0.5 - pos.y, lanczos4);"},
        {"translate lanczos6", "input A;\nparam vec2 pos = vec2(2.3, -1.6);\nparam int gen;\nout = A(float(x) + 0.5 - pos.x, float(y) + 0.5 - pos.y, lanczos6);"},
        // A warp: the fraction changes at every pixel.
        {"warp cubic", "input A;\nparam int gen;\nout = A(float(x) * 0.93 + 7.5, float(y) * 1.07 - 3.25, cubic);"},
        {"warp lanczos4", "input A;\nparam int gen;\nout = A(float(x) * 0.93 + 7.5, float(y) * 1.07 - 3.25, lanczos4);"},
        {"warp sinc4", "input A;\nparam int gen;\nout = A(float(x) * 0.93 + 7.5, float(y) * 1.07 - 3.25, sinc4);"},
        // A local warp (at most 3 pixels, a new fraction at every pixel), unproven and with a
        // declared radius (windows: no tile seams, no row tables).
        {"wobble lanczos4", "input A;\nparam int gen;\nout = A(float(x) + 0.5 + fract(float(x) * 0.37) * 3.0, float(y) + 0.5 + fract(float(y) * 0.29) * 3.0, lanczos4);"},
        {"wobble lanczos4, max 4", "input A max 4;\nparam int gen;\nout = A(float(x) + 0.5 + fract(float(x) * 0.37) * 3.0, float(y) + 0.5 + fract(float(y) * 0.29) * 3.0, lanczos4);"},
        {"wobble sinc4", "input A;\nparam int gen;\nout = A(float(x) + 0.5 + fract(float(x) * 0.37) * 3.0, float(y) + 0.5 + fract(float(y) * 0.29) * 3.0, sinc4);"},
        {"wobble sinc4, max 4", "input A max 4;\nparam int gen;\nout = A(float(x) + 0.5 + fract(float(x) * 0.37) * 3.0, float(y) + 0.5 + fract(float(y) * 0.29) * 3.0, sinc4);"},
        {"wobble cubic", "input A;\nparam int gen;\nout = A(float(x) + 0.5 + fract(float(x) * 0.37) * 3.0, float(y) + 0.5 + fract(float(y) * 0.29) * 3.0, cubic);"},
        {"blur 5x5 bilinear taps", "input A;\nparam int gen;\nvec4 a = vec4(0.0);\n"
                                   "for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) a += A(float(x + i) + 0.75, float(y + j) + 0.25);\n"
                                   "out = a / 25.0;"},
    };
    for (const int threads : {1, 12}) {
        tc::render::TileCache cache(4ull << 30);
        tc::render::Evaluator ev(cache, tc::render::EvaluatorOptions{threads});
        (void)ev.readRegion(&plate, {1.0}, full);
        int gen = 0;
        for (const Case& c : cases) {
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource(c.src).empty());
            REQUIRE(g.connect(e, 0, &plate));
            BENCHMARK(std::string(c.name) + ", " + std::to_string(threads) + "t") {
                e.setParam("gen", {double(++gen)});
                return ev.readRegion(&e, {1.0}, full).byteSize();
            };
            // Zoomed out (the viewer fitted): sampled renders.
            if (std::string(c.name).rfind("translate", 0) == 0 || std::string(c.name).rfind("blur", 0) == 0)
                for (const int step : {2, 4})
                    BENCHMARK(std::string(c.name) + ", step " + std::to_string(step) + ", " + std::to_string(threads) + "t") {
                        e.setParam("gen", {double(++gen)});
                        return ev.sampled(&e, {1.0}, full, step).byteSize();
                    };
        }
    }
#if defined(TC_HAS_JIT)
    // JIT compile time per apply (a comment makes each a new kernel).
    for (const Case& c : cases) {
        double best = 1e9;
        for (int k = 0; k < 3; ++k) {
            const CompileResult r = compile(c.src + "\n// " + std::to_string(k) + c.name, HostInterface{});
            REQUIRE(r.ok());
            if (r.program->jit) best = std::min(best, r.program->jit->compileMs);
        }
        std::printf("compile %-28s %6.1f ms\n", c.name, best);
    }
#endif
}

TEST_CASE("Read radius 1080p: warps by motion vectors, with and without a declared radius", "[!benchmark][expr][ranges]") {
    tc::graph::Graph g;
    const tc::core::Box2i full{0, 0, 1920, 1080};
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(full);
    REQUIRE(plate.setSource("param int gen;\nout = vec4(fract(float(x) * 0.01), fract(float(y) * 0.013), 0.5, 1.0);\n"
                            "out.motion.u = noise(vec2(float(x), float(y)) * 0.01) * 12.0;\n"
                            "out.motion.v = noise(vec2(float(x), float(y)) * 0.01, 7) * 12.0;").empty());
    struct Case {
        const char* name;
        std::string src;
    };
    const std::string mv = "param int gen;\nfloat u = A(x, y).motion.u;\nfloat v = A(x, y).motion.v;\n";
    const std::vector<Case> cases{
        {"warp bilinear", "input A;\n" + mv + "out = A(float(x) + 0.5 + u, float(y) + 0.5 + v);"},
        {"warp bilinear, max 16", "input A max 16;\n" + mv + "out = A(float(x) + 0.5 + u, float(y) + 0.5 + v);"},
        {"warp cubic", "input A;\n" + mv + "out = A(float(x) + 0.5 + u, float(y) + 0.5 + v, cubic);"},
        {"warp cubic, max 16", "input A max 16;\n" + mv + "out = A(float(x) + 0.5 + u, float(y) + 0.5 + v, cubic);"},
        {"pick exact", "input A;\n" + mv + "out = A(x + int(u), y + int(v));"},
        {"pick exact, max 16", "input A max 16;\n" + mv + "out = A(x + int(u), y + int(v));"},
    };
    for (const int threads : {1, 12}) {
        tc::render::TileCache cache(4ull << 30);
        tc::render::Evaluator ev(cache, tc::render::EvaluatorOptions{threads});
        int gen = 0;
        for (const Case& c : cases) {
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource(c.src).empty());
            REQUIRE(g.connect(e, 0, &plate));
            (void)ev.readRegion(&plate, {1.0}, full);
            BENCHMARK(std::string(c.name) + ", full frame, " + std::to_string(threads) + "t") {
                e.setParam("gen", {double(++gen)});
                return ev.readRegion(&e, {1.0}, full).byteSize();
            };
            // The plate edited, a 512 x 512 region asked for: without a radius the whole plate renders.
            BENCHMARK(std::string(c.name) + ", plate edited, 512x512, " + std::to_string(threads) + "t") {
                plate.setParam("gen", {double(++gen)});
                return ev.readRegion(&e, {1.0}, tc::core::Box2i{700, 300, 1212, 812}).byteSize();
            };
        }
    }
}

#if defined(TC_HAS_JIT) && !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>

// A filtered read whose footprint leaves the view at its last tile column (the clamped path)
// must not read the row table entry after the last one: a table that ends a page faulted when
// the next page wasn't mapped (the particles example crashed ~1 run in 4).
TEST_CASE("JIT filtered reads at the view's last tile column stay inside the row table", "[expr][jit]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 32, 32});
    REQUIRE(src.setSource("out = vec4(float(x), float(y), 1.0, 1.0);").empty());
    // The position depends on the image, so the site gets no window: reads go through the view.
    const std::string script = "input s;\nout = s(float(x) + 0.75 + in.a - 1.0, float(y) + 0.75);";
    const CompileResult r = compile(script, HostInterface{}, {});
    REQUIRE(r.ok());
    REQUIRE(r.program->jit);
    const std::vector<tc::image::TileView> views{ev.view(&src, {1.0}, src.format())};
    const std::vector<int> frames{1};
    const InputFrames in{views, frames};
    ExecContext ctx;
    ctx.frame = 1;
    ctx.width = ctx.height = 32;
    ctx.inputs = std::span<const InputFrames>(&in, 1);
    tc::image::ImageBuffer out(tc::core::Box2i{31, 31, 32, 32}, tc::image::rgbaChannels());
    const KernelCall call(r.program->interp.samples, r.program->interp.uniforms, ctx, out.bounds(), r.program->function.outputs, &out);
    KernelArgs a = call.args();

    // Each row table copied so that it ends exactly where an unreadable page starts.
    const auto& samples = r.program->interp.samples;
    const tc::image::TileView::Desc d = views[0].desc();
    const std::size_t entries = std::size_t(d.bounds.height()) * std::size_t(d.tilesX);
    const std::size_t page = std::size_t(sysconf(_SC_PAGESIZE));
    const std::size_t bytes = (entries * sizeof(std::uintptr_t) + page - 1) / page * page;
    std::size_t tableCount = 0;
    for (std::size_t s = 0; s < samples.size(); ++s)
        tableCount = std::max(tableCount, std::size_t(a.channelBase[s]) + samples[s].channels.size());
    std::vector<const std::uintptr_t*> tables(a.rowTables, a.rowTables + tableCount);
    std::vector<void*> maps;
    for (const std::uintptr_t*& t : tables) {
        if (!t) continue;
        void* m = mmap(nullptr, bytes + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        REQUIRE(m != MAP_FAILED);
        REQUIRE(mprotect(static_cast<char*>(m) + bytes, page, PROT_NONE) == 0);
        auto* copy = reinterpret_cast<std::uintptr_t*>(static_cast<char*>(m) + bytes) - entries;
        std::memcpy(copy, t, entries * sizeof(std::uintptr_t));
        t = copy;
        maps.push_back(m);
    }
    REQUIRE(!maps.empty());
    a.rowTables = tables.data();
    r.program->jit->fn(&a);
    for (void* m : maps) munmap(m, bytes + page);

    // Bilinear at (31.75, 31.75) clamps to the last pixel: (31, 31).
    CHECK(out.at(0, 31, 31) == 31.0f);
    CHECK(out.at(1, 31, 31) == 31.0f);
}
#endif
