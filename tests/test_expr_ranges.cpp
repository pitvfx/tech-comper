// analyzeRanges: proven offset ranges of exact reads (loops over constants and knobs).
#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <vector>

#include "tc/expr/compile.h"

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
    // A loop counter's range includes its exit value (one past the last read): conservative.
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -3; i < 3; i++) a += s(x + i, y + j);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -3 && r.dxHi == 3 && r.dyLo == -4 && r.dyHi == 5));
    // Decreasing, steps of 2, written as i = i - 2.
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 6; i >= -6; i = i - 2) a += s(x - i, y);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -6 && r.dxHi == 8 && r.dyLo == 0 && r.dyHi == 0));
    // A bound on the left: 3 > i.
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; 3 > i; ++i) a += s(x + 2 * i, y);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == 0 && r.dxHi == 6));
}

TEST_CASE("Ranges: loops over knobs, built-ins, min/max/clamp, while and break", "[expr][ranges]") {
    const std::string blur = "input s;\nparam int r = 2;\nvec4 a = vec4(0.0);\n"
                             "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += s(x + i, y + j);\nout = a;";
    auto r = ranges(blur, 0, {3});
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -3 && r.dxHi == 4 && r.dyLo == -3 && r.dyHi == 4));
    r = ranges(blur, 0, {-2});  // the loop never runs: any range is fine, it must still evaluate
    CHECK(r.bounded);
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = x - 2; i <= x + 2; ++i) a += s(i, y);\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -2 && r.dxHi == 3));
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 8; ++i) a += s(x + clamp(i - 4, -2, 2), y + min(i, 1));\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == -2 && r.dxHi == 2 && r.dyLo == 0 && r.dyHi == 1));
    r = ranges("input s;\nint i = 0;\nwhile (i < 10) {\n  if (s(x + i, y).r > 0.5) break;\n  i++;\n}\nout = vec4(float(i));");
    REQUIRE(r.bounded);
    CHECK((r.dxLo == 0 && r.dxHi == 10));
    r = ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < width; i += 64) a += s(x, y + (x > 3 ? i : -i));\nout = a;");
    REQUIRE(r.bounded);
    CHECK((r.dyLo == -(639 + 64) && r.dyHi == 639 + 64));
}

TEST_CASE("Ranges: what isn't proven stays unbounded", "[expr][ranges]") {
    // Data-dependent positions.
    CHECK_FALSE(ranges("input s;\nout = s(x + int(s(x, y).r * 10.0), y);", 1).bounded);
    // The counter changes in the body as well.
    CHECK_FALSE(ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 3; ++i) { i += 1; a += s(x + i, y); }\nout = a;").bounded);
    // A loop whose test isn't on the counter.
    CHECK_FALSE(ranges("input s;\nvec4 a = vec4(0.0);\nint i = 0;\nfor (int k = 0; k < 3; ++k) { a += s(x + i, y); i++; }\nout = a;").bounded);
    // Not relative to x (an absolute column), computed frames, filtered reads.
    CHECK_FALSE(ranges("input s;\nout = s(3, y);").bounded);
    CHECK_FALSE(ranges("input s;\nout = s(x, y, int(s(x, y).r));", 1).bounded);
    CHECK_FALSE(ranges("input s;\nout = s(float(x) + 0.5, float(y) + 0.5);").bounded);
    // Counting up against a lower bound never ends: not a proven range.
    CHECK_FALSE(ranges("input s;\nvec4 a = vec4(0.0);\nfor (int i = 0; i > -3; ++i) { a += s(x + i, y); if (i > 5) break; }\nout = a;").bounded);
}

#include "tc/expr/kernel_args.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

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
                               "a += s(x + int(a.r) % 3, y);\n"                      // data-dependent: never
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
    CHECK(a.windowStride[loop] == 20 + 5);  // [-2, 3] widened (the counter's exit value included)
    CHECK(a.windowStride[single] == 25);  // shares the window of its group (same input and frame)
    CHECK(a.windowStride[data] == 0);
    CHECK(a.windowBox[4 * loop] == 248);
    CHECK(a.windowBox[4 * loop + 2] == 273);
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
