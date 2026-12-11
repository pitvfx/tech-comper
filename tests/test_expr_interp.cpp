#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/render/evaluator.h"

using namespace tc::expr;
using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

// r = x + 0.25, g = y, b = frame, a = 0.5, depth.Z = 100 + x.
class Ramp final : public tc::graph::Node {
public:
    explicit Ramp(Box2i rod) : Node(0), rod_(rod) {}
    std::string_view typeName() const override { return "test.Ramp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override {
        return {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"};
    }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                out.at(0, x, y) = float(x) + 0.25f;
                out.at(1, x, y) = float(y);
                out.at(2, x, y) = float(ctx.frame);
                out.at(3, x, y) = 0.5f;
                out.at(4, x, y) = 100.0f + float(x);
            }
    }

private:
    Box2i rod_;
};

struct Fixture {
    tc::graph::Graph g;
    Ramp& ramp = g.create<Ramp>(Box2i{0, 0, 300, 200});
    tc::render::TileCache cache{256ull << 20};
    tc::render::Evaluator ev{cache};

    // Compile `src` (must succeed) and run it over `box` at `frame`, with input A = the ramp at
    // the given frames.
    tc::image::ImageBuffer run(const std::string& src, Box2i box, int frame = 10, std::vector<int> frames = {10},
                               HostInterface host = {.inputs = {"A"}, .uniforms = {}}, const UniformValues& uniforms = {}) {
        const CompileResult r = compile(src, host);
        INFO(formatDiagnostics(src, r.diagnostics));
        REQUIRE(r.ok());
        std::vector<tc::image::TileView> views;
        for (int f : frames) views.push_back(ev.view(&ramp, RenderContext{double(f)}, ramp.getRegionOfDefinition({})));
        const InputFrames in{views, frames};
        ExecContext ctx;
        ctx.frame = frame;
        ctx.width = 300;
        ctx.height = 200;
        ctx.inputs = std::span<const InputFrames>(&in, 1);
        ctx.uniforms = &uniforms;
        tc::image::ImageBuffer out(box, tc::image::rgbaChannels());
        execute(*r.program, ctx, box, out, Backend::Interpreter);
        if (kJitAvailable) {
            // Every test here also checks the JIT: same pixels, bit for bit (NaN and inf included).
            REQUIRE(r.program->jit);
            tc::image::ImageBuffer jit(box, tc::image::rgbaChannels());
            execute(*r.program, ctx, box, jit, Backend::Jit);
            for (int c = 0; c < 4; ++c)
                for (int y = box.y1; y < box.y2; ++y)
                    for (int x = box.x1; x < box.x2; ++x) {
                        const float i = out.at(c, x, y), j = jit.at(c, x, y);
                        INFO("channel " << c << " at " << x << "," << y << ": interpreter " << i << ", JIT " << j);
                        REQUIRE(std::memcmp(&i, &j, sizeof(float)) == 0);
                    }
        }
        return out;
    }

    // Run a splat kernel over `source` (input A = the ramp at frame 10), accumulating over `target`.
    // Runs the interpreter and, if built in, the JIT, and requires identical accumulators. Returns
    // the 5 planes (r, g, b, a, weight), row-major over `target`.
    // Planes: r, g, b, a, weight, zNear (the last is +inf unless the kernel splats with depth).
    std::vector<std::vector<double>> splat(const std::string& src, Box2i source, Box2i target,
                                           HostInterface host = {.inputs = {"A"}, .uniforms = {}}, const UniformValues& uniforms = {}, double tolerance = 0.01) {
        host.kind = KernelKind::Splat;
        const CompileResult r = compile(src, host);
        INFO(formatDiagnostics(src, r.diagnostics));
        REQUIRE(r.ok());
        const std::vector<int> frames{10};
        std::vector<tc::image::TileView> views{ev.view(&ramp, RenderContext{10.0}, ramp.getRegionOfDefinition({}))};
        const InputFrames in{views, frames};
        ExecContext ctx;
        ctx.frame = 10;
        ctx.width = 300;
        ctx.height = 200;
        ctx.inputs = std::span<const InputFrames>(&in, 1);
        ctx.uniforms = &uniforms;
        // Returned: rgba (in that order), the weight, zNear, then the kernel's other out channels in
        // Function::outputs order.
        const std::vector<std::string>& outputs = r.program->function.outputs;
        std::vector<std::size_t> order;
        for (const char* ch : {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"})
            order.push_back(static_cast<std::size_t>(std::find(outputs.begin(), outputs.end(), ch) - outputs.begin()));
        auto runOn = [&](Backend backend, const ParallelFor& parallel = {}, bool local = false) {
            const std::size_t n = outputs.size();
            std::vector<std::vector<double>> acc(n + 2, std::vector<double>(static_cast<std::size_t>(target.area()), 0.0));
            std::fill(acc[n + 1].begin(), acc[n + 1].end(), std::numeric_limits<double>::infinity());
            SplatTarget t;
            t.box = target;
            t.stride = target.width();
            t.numValues = static_cast<int>(n);
            for (std::size_t c = 0; c < n; ++c) t.planes.push_back(acc[c].data());
            t.weight = acc[n].data();
            t.zNear = acc[n + 1].data();
            t.depthTolerance = tolerance;
            if (local) {
                // Local replay: no planes; each block is copied into acc as it is resolved.
                std::fill(t.planes.begin(), t.planes.end(), nullptr);
                t.weight = nullptr;
                t.zNear = nullptr;
                t.resolve = [&](const SplatTarget::Block& b) {
                    for (int y = b.box.y1; y < b.box.y2; ++y)
                        for (int x = b.box.x1; x < b.box.x2; ++x) {
                            const std::int64_t i = std::int64_t(y - b.box.y1) * b.stride + (x - b.box.x1);
                            const std::size_t o = static_cast<std::size_t>(std::int64_t(y - target.y1) * target.width() + (x - target.x1));
                            for (std::size_t c = 0; c < n; ++c) acc[c][o] = b.planes[c][i];
                            acc[n][o] = b.weight[i];
                            if (b.zNear) acc[n + 1][o] = b.zNear[i];
                        }
                };
            }
            executeSplat(*r.program, ctx, source, t, backend, parallel);
            std::vector<std::vector<double>> planes;
            for (std::size_t c : order) planes.push_back(acc[c]);
            planes.push_back(acc[n]);
            planes.push_back(acc[n + 1]);
            for (std::size_t c = 0; c < n; ++c)
                if (std::find(order.begin(), order.end(), c) == order.end()) planes.push_back(acc[c]);
            return planes;
        };
        // The threaded path (record, then replay per output tile) must match the serial one bit for
        // bit. This stand-in for a thread pool runs the items backwards, so nothing may depend on
        // the order work happens in.
        const ParallelFor backwards = [](int n, const std::function<void(int)>& body) {
            for (int i = n - 1; i >= 0; --i) body(i);
        };
        auto requireSame = [](const std::vector<std::vector<double>>& a, const std::vector<std::vector<double>>& b, const char* what) {
            for (std::size_t c = 0; c < a.size(); ++c) {
                if (std::memcmp(a[c].data(), b[c].data(), a[c].size() * sizeof(double)) == 0) continue;
                for (std::size_t i = 0; i < a[c].size(); ++i)
                    if (std::memcmp(&a[c][i], &b[c][i], sizeof(double)) != 0)
                        FAIL(what << ": plane " << c << " index " << i << ": " << a[c][i] << " vs " << b[c][i]);
            }
        };
        const auto interp = runOn(Backend::Interpreter);
        requireSame(interp, runOn(Backend::Interpreter, backwards), "interpreter, serial vs threaded");
        if (kJitAvailable) requireSame(interp, runOn(Backend::Jit, backwards), "interpreter serial vs JIT threaded");
        requireSame(interp, runOn(Backend::Interpreter, backwards, true), "interpreter, serial vs local replay");
        requireSame(interp, runOn(Backend::Interpreter, {}, true), "interpreter, serial vs local replay on one thread");
        if (kJitAvailable) requireSame(interp, runOn(Backend::Jit, backwards, true), "interpreter serial vs JIT local replay");
        if (kJitAvailable) {
            REQUIRE(r.program->jit);
            requireSame(interp, runOn(Backend::Jit), "interpreter vs JIT");
        }
        return interp;
    }

    // Value of channel c at one pixel for a kernel.
    float at(const std::string& src, int x = 5, int y = 7, int c = 0) {
        return run(src, Box2i{x, y, x + 1, y + 1}).at(c, x, y);
    }
};

}  // namespace

TEST_CASE("Interpreter: arithmetic and built-ins match C++", "[expr][interp]") {
    Fixture fx;
    const auto out = fx.run(
        "float fx = float(x) * 0.5 + float(y);\n"
        "double dx = double(x) / 3.0 - double(y) * 1.5;\n"
        "int k = (x * 7 + y) % 5 - x / 3;\n"
        "return vec4(fx, float(dx), float(k), sqrt(fx + 1.0));\n",
        Box2i{0, 0, 40, 30});
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            const float fv = float(x) * 0.5f + float(y);
            const double dv = double(x) / 3.0 - double(y) * 1.5;
            const int k = (x * 7 + y) % 5 - x / 3;
            REQUIRE(out.at(0, x, y) == fv);
            REQUIRE(out.at(1, x, y) == float(dv));
            REQUIRE(out.at(2, x, y) == float(k));
            REQUIRE(out.at(3, x, y) == std::sqrt(fv + 1.0f));
        }

    CHECK(fx.at("return vec4(floor(-2.5), ceil(-2.5), abs(-3.0), float(abs(-4)));", 0, 0, 0) == -3.0f);
    CHECK(fx.at("return vec4(floor(-2.5), ceil(-2.5), abs(-3.0), float(abs(-4)));", 0, 0, 1) == -2.0f);
    CHECK(fx.at("return vec4(float(abs(-4)));") == 4.0f);
    CHECK(fx.at("return vec4(min(2.0, 3.0) + max(2.0, 3.0) * 10.0);") == 32.0f);
    CHECK(fx.at("return vec4(float(min(-2, 3) * max(5, 1)));") == -10.0f);
    CHECK(fx.at("return vec4(clamp(7.5, 0.0, 1.0) + clamp(-1.0, 0.0, 1.0));") == 1.0f);
    CHECK(fx.at("return vec4(pow(2.0, 10.0));") == 1024.0f);
    CHECK(fx.at("return vec4(2.0 ** 10.0);") == 1024.0f);
    CHECK(fx.at("return vec4(-2.0 ** 2.0);") == -4.0f);         // -(2 ** 2)
    CHECK(fx.at("return vec4(2.0 ** 3.0 ** 2.0);") == 512.0f);   // 2 ** 9
    CHECK(fx.at("return vec4(3.0 * 2.0 ** 2.0);") == 12.0f);
    CHECK(fx.at("return vec4(2.0 ** -1.0);") == 0.5f);
    CHECK(fx.at("return vec4(float(2 ** 3));") == 8.0f);         // ints become float, as in pow
    CHECK(fx.at("return vec4(vec3(1.0, 2.0, 3.0) ** 2.0, 1.0);", 5, 7, 2) == 9.0f);
    CHECK(fx.at("return vec4(float(atan2(1.0, 1.0) * 4.0));") == float(std::atan2(1.0f, 1.0f) * 4.0f));
    CHECK(fx.at("return vec4(dot(vec3(1.0, 2.0, 3.0), vec3(4.0, 5.0, 6.0)));") == 32.0f);
    CHECK(fx.at("return vec4(length(vec2(3.0, 4.0)));") == 5.0f);
    CHECK(fx.at("return vec4(normalize(vec3(0.0, 3.0, 4.0)).z);") == 0.8f);
    CHECK(fx.at("return vec4(cross(vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0)).z);") == 1.0f);
    CHECK(fx.at("return vec4(sin(0.5) + cos(0.5) + tan(0.5) + exp(0.5) + log(0.5));") ==
          std::sin(0.5f) + std::cos(0.5f) + std::tan(0.5f) + std::exp(0.5f) + std::log(0.5f));
    CHECK(fx.at("bool b = x > 3 ? true : false; return vec4(b ? 1.0 : 2.0);") == 1.0f);
}

TEST_CASE("Interpreter: ** gives the same bits as pow", "[expr][interp]") {
    Fixture fx;
    const auto out = fx.run(
        "float b = float(x) * 0.37 + 0.1;\n"
        "float e = float(y) * 0.11 - 1.3;\n"
        "double db = double(b);\n"
        "return vec4(b ** e, pow(b, e), float(db ** 0.5d), float(pow(db, 0.5d)));\n",
        Box2i{0, 0, 40, 30});
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            REQUIRE(std::bit_cast<std::uint32_t>(out.at(0, x, y)) == std::bit_cast<std::uint32_t>(out.at(1, x, y)));
            REQUIRE(std::bit_cast<std::uint32_t>(out.at(2, x, y)) == std::bit_cast<std::uint32_t>(out.at(3, x, y)));
        }
}

TEST_CASE("Interpreter: lerp, mix, smoothstep, step, fract, sign, mod", "[expr][interp]") {
    Fixture fx;
    CHECK(fx.at("return vec4(lerp(2.0, 6.0, 0.25));") == 3.0f);
    CHECK(fx.at("return vec4(mix(2.0, 6.0, 0.25));") == 3.0f);
    CHECK(fx.at("return vec4(lerp(vec3(0.0), vec3(2.0, 4.0, 8.0), vec3(0.5, 0.25, 1.5)), 1.0);", 0, 0, 2) == 12.0f);  // t outside [0, 1] extrapolates
    CHECK(fx.at("return vec4(smoothstep(0.0, 1.0, 0.5));") == 0.5f);
    CHECK(fx.at("return vec4(smoothstep(0.0, 1.0, -3.0) + smoothstep(0.0, 1.0, 7.0) * 10.0);") == 10.0f);
    CHECK(fx.at("return vec4(smoothstep(2.0, 4.0, 2.5));") == 0.15625f);  // t = 0.25: t*t*(3-2t)
    CHECK(fx.at("return vec4(smoothstep(1.0, 0.0, 0.25));") == 0.84375f);  // reversed edges fall
    CHECK(fx.at("return vec4(smoothstep(1.0, 1.0, 0.5) + smoothstep(1.0, 1.0, 1.0) * 10.0);") == 10.0f);  // e0 == e1: step
    CHECK(fx.at("return vec4(step(0.5, 0.25) + step(0.5, 0.5) * 10.0 + step(0.5, 0.75) * 100.0);") == 110.0f);
    CHECK(fx.at("return vec4(fract(2.75) + fract(-0.25) * 10.0);") == 0.75f + 7.5f);
    CHECK(fx.at("return vec4(sign(-3.5) + sign(0.0) * 10.0 + sign(2.0) * 100.0);") == 99.0f);
    CHECK(fx.at("return vec4(float(sign(-7) + sign(0) * 10 + sign(9) * 100));") == 99.0f);
    CHECK(fx.at("return vec4(mod(5.5, 2.0) + mod(-0.5, 2.0) * 10.0);") == 1.5f + 15.0f);
    CHECK(fx.at("return vec4(mod(5.0, -2.0));") == -1.0f);  // the sign of y
    CHECK(fx.at("return vec4(float(mod(-7, 3)), float(mod(7, -3)), float(mod(-6, 3)), float(-7 % 3));", 0, 0, 0) == 2.0f);
    CHECK(fx.at("return vec4(float(mod(-7, 3)), float(mod(7, -3)), float(mod(-6, 3)), float(-7 % 3));", 0, 0, 1) == -2.0f);
    CHECK(fx.at("return vec4(float(mod(-7, 3)), float(mod(7, -3)), float(mod(-6, 3)), float(-7 % 3));", 0, 0, 2) == 0.0f);
    CHECK(fx.at("return vec4(float(mod(-7, 3)), float(mod(7, -3)), float(mod(-6, 3)), float(-7 % 3));", 0, 0, 3) == -1.0f);  // % truncates
    // Defined where it could go wrong: int mod by 0 and INT_MIN by -1 give 0, as %.
    CHECK(fx.at("int z = x - x; return vec4(float(mod(7, z)));", 5, 7, 0) == 0.0f);
    CHECK(fx.at("int m = -2147483647 - 1; return vec4(float(mod(m, -1)));") == 0.0f);
    CHECK(fx.at("return vec4(float(sign(sqrt(-1.0))));") == 0.0f);  // NaN -> 0

    // Over a grid of values, both backends (bit for bit, run() checks), against the C++ formulas.
    const auto out = fx.run(
        "float a = float(x) * 0.37 - 7.3;\n"
        "float b = float(y) * 0.29 - 4.1;\n"
        "double da = double(a);\n"
        "double db = double(b);\n"
        "return vec4(lerp(a, b, 0.3) + smoothstep(-2.0, 3.0, a) + step(b, a),\n"
        "            fract(a) + sign(b),\n"
        "            mod(a, b),\n"
        "            float(mod(da, db) + smoothstep(db, 1.0d, da) + mix(da, db, 0.3d)));\n",
        Box2i{0, 0, 40, 30});
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            const float a = float(x) * 0.37f - 7.3f, b = float(y) * 0.29f - 4.1f;
            const double da = a, db = b;
            auto smooth = [](auto e0, auto e1, auto v) {
                using T = decltype(v);
                if (e0 == e1) return v < e1 ? T(0) : T(1);
                T t = (v - e0) / (e1 - e0);
                t = t < T(0) ? T(0) : (t > T(1) ? T(1) : t);
                return t * t * (T(3) - T(2) * t);
            };
            const float r = (a + (b - a) * 0.3f) + smooth(-2.0f, 3.0f, a) + (a < b ? 0.0f : 1.0f);
            const float g = (a - std::floor(a)) + (b > 0 ? 1.0f : (b < 0 ? -1.0f : 0.0f));
            const float bl = a - b * std::floor(a / b);
            const float al = float((da - db * std::floor(da / db)) + smooth(db, 1.0, da) + (da + (db - da) * 0.3));
            INFO(x << "," << y);
            REQUIRE(out.at(0, x, y) == r);
            REQUIRE(out.at(1, x, y) == g);
            REQUIRE(std::bit_cast<std::uint32_t>(out.at(2, x, y)) == std::bit_cast<std::uint32_t>(bl));  // b = 0: NaN on both sides
            REQUIRE(std::bit_cast<std::uint32_t>(out.at(3, x, y)) == std::bit_cast<std::uint32_t>(al));
        }
}

TEST_CASE("Interpreter: hypot", "[expr][interp]") {
    Fixture fx;
    // sqrt(x*x + y*y [+ z*z]), as length; both backends bit for bit (at() runs both).
    CHECK(fx.at("return vec4(hypot(vec2(3.0, 4.0)));") == 5.0f);
    CHECK(fx.at("return vec4(hypot(vec3(2.0, 3.0, 6.0)));") == 7.0f);
    CHECK(fx.at("return vec4(float(hypot(dvec2(5.0d, 12.0d))));") == 13.0f);
    const auto out = fx.run("vec3 v = vec3(float(x) * 0.37 - 7.0, float(y) * 0.29 - 4.0, 1.5);\n"
                            "return vec4(hypot(v.xy), hypot(v), length(v), 1.0);\n",
                            Box2i{0, 0, 40, 30});
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            const float a = float(x) * 0.37f - 7.0f, b = float(y) * 0.29f - 4.0f, c = 1.5f;
            // (the test's own arithmetic may be contracted into fmas: compare within rounding)
            REQUIRE(out.at(0, x, y) == Catch::Approx(std::sqrt(a * a + b * b)).epsilon(1e-6));
            REQUIRE(out.at(1, x, y) == Catch::Approx(std::sqrt((a * a + b * b) + c * c)).epsilon(1e-6));
            REQUIRE(out.at(1, x, y) == out.at(2, x, y));  // exactly length
        }
}

TEST_CASE("Interpreter: lerp with five arguments, fit", "[expr][interp]") {
    Fixture fx;
    // lerp(a, b, c, d, t): f(a) = b, f(c) = d, not clamped.
    CHECK(fx.at("return vec4(lerp(0.0, 2.0, 5.0, 10.0, 0.0));") == 2.0f);
    CHECK(fx.at("return vec4(lerp(0.0, 2.0, 5.0, 10.0, 5.0));") == 10.0f);
    CHECK(fx.at("return vec4(lerp(0.0, 2.0, 5.0, 10.0, 2.5));") == 6.0f);
    CHECK(fx.at("return vec4(lerp(0.0, 2.0, 5.0, 10.0, 10.0));") == 18.0f);
    CHECK(fx.at("return vec4(lerp(0, 2, 5, 10, 1));") == 3.6f);  // ints become float
    CHECK(fx.at("return vec4(lerp(3.0, 7.0, 3.0, 9.0, 100.0));") == 7.0f);  // a == c: b
    CHECK(fx.at("return vec4(lerp(0.0, vec3(0.0, 1.0, 2.0), 1.0, vec3(10.0), 0.5), 1.0);", 0, 0, 2) == 6.0f);
    // fit(v, lo, hi, nlo, nhi): clamped to [lo, hi], also when lo > hi.
    CHECK(fx.at("return vec4(fit(2.5, 0.0, 5.0, 2.0, 10.0));") == 6.0f);
    CHECK(fx.at("return vec4(fit(-3.0, 0.0, 5.0, 2.0, 10.0));") == 2.0f);
    CHECK(fx.at("return vec4(fit(10.0, 0.0, 5.0, 2.0, 10.0));") == 10.0f);
    CHECK(fx.at("return vec4(fit(1.0, 5.0, 0.0, 0.0, 1.0));") == 0.8f);    // reversed input range
    CHECK(fx.at("return vec4(fit(-1.0, 5.0, 0.0, 0.0, 1.0));") == 1.0f);   // clamped to 0, maps to 1
    CHECK(fx.at("return vec4(fit(0.5, 0.0, 1.0, 1.0, 0.0));") == 0.5f);    // reversed output range
    CHECK(fx.at("return vec4(fit(4.0, 2.0, 2.0, 7.0, 9.0));") == 7.0f);    // lo == hi: nlo

    // A grid of values, both backends bit for bit (run()), against the C++ formulas.
    const auto out = fx.run(
        "float a = float(x) * 0.31 - 6.0;\n"
        "float b = float(y) * 0.23 - 3.0;\n"
        "double da = double(a);\n"
        "double db = double(b);\n"
        "return vec4(lerp(-1.0, 2.0, b, 7.5, a), fit(a, -2.0, b, 0.25, 4.0), fit(a, b, 1.0, 3.0, -1.0),\n"
        "            float(lerp(db, 1.0d, 2.0d, -3.0d, da) + fit(da, 1.0d, db, -2.0d, 2.0d)));\n",
        Box2i{0, 0, 40, 30});
    auto lerp5 = [](auto a, auto b, auto c, auto d, auto t) { return a == c ? b : b + (t - a) * (d - b) / (c - a); };
    auto fit = [](auto v, auto lo, auto hi, auto nlo, auto nhi) {
        const auto mn = hi < lo ? hi : lo, mx = lo < hi ? hi : lo;
        v = v < mn ? mn : v;
        v = mx < v ? mx : v;
        return lo == hi ? nlo : nlo + (v - lo) * (nhi - nlo) / (hi - lo);
    };
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            const float a = float(x) * 0.31f - 6.0f, b = float(y) * 0.23f - 3.0f;
            const double da = a, db = b;
            const float want[4] = {lerp5(-1.0f, 2.0f, b, 7.5f, a), fit(a, -2.0f, b, 0.25f, 4.0f), fit(a, b, 1.0f, 3.0f, -1.0f),
                                   float(lerp5(db, 1.0, 2.0, -3.0, da) + fit(da, 1.0, db, -2.0, 2.0))};
            for (int c = 0; c < 4; ++c) {
                INFO(x << "," << y << " channel " << c);
                REQUIRE(std::bit_cast<std::uint32_t>(out.at(c, x, y)) == std::bit_cast<std::uint32_t>(want[c]));
            }
        }
}

TEST_CASE("Interpreter: vectors, swizzles and row-major matrices", "[expr][interp]") {
    Fixture fx;
    const std::string m = "mat3 m = mat3(1.0, 2.0, 3.0,  4.0, 5.0, 6.0,  7.0, 8.0, 9.0);\nvec3 v = vec3(1.0, 10.0, 100.0);\n";
    CHECK(fx.at(m + "return vec4(m * v, 0.0);", 0, 0, 0) == 321.0f);  // row 0 . v
    CHECK(fx.at(m + "return vec4(m * v, 0.0);", 0, 0, 2) == 987.0f);
    CHECK(fx.at(m + "return vec4(v * m, 0.0);", 0, 0, 0) == 741.0f);  // v . column 0
    CHECK(fx.at(m + "return vec4(transpose(m) * v, 0.0);", 0, 0, 0) == 741.0f);
    CHECK(fx.at(m + "return vec4((m * m) * v, 0.0);", 0, 0, 0) == float(1 * 321 + 2 * 654 + 3 * 987));
    CHECK(fx.at(m + "return vec4(v.zyx, 1.0);", 0, 0, 0) == 100.0f);
    CHECK(fx.at(m + "v.y = 7.0; return vec4(v, 1.0);", 0, 0, 1) == 7.0f);
    CHECK(fx.at(m + "return vec4(v.xy, v.zz);", 0, 0, 3) == 100.0f);
    CHECK(fx.at("vec4 c = vec4(1.0, 2.0, 3.0, 4.0); return c.abgr;", 0, 0, 0) == 4.0f);
}

TEST_CASE("Interpreter: float math stays float, double stays double", "[expr][interp]") {
    Fixture fx;
    // 2^24 + 1 is not representable in float.
    CHECK(fx.at("float a = 16777216.0; a = a + 1.0; return vec4(a - 16777216.0);") == 0.0f);
    CHECK(fx.at("double a = 16777216.0; a = a + 1.0; return vec4(float(a - 16777216.0));") == 1.0f);
    // A float variable holds float(0.1); widening it keeps that error, visible in double.
    CHECK(fx.at("float f = 0.1; double d = f; return vec4(float(d - 0.1));") == float(double(0.1f) - 0.1));
}

TEST_CASE("Interpreter: defined results where C++ has undefined behaviour", "[expr][interp]") {
    Fixture fx;
    constexpr float kIntMax = 2147483648.0f;  // float(INT_MAX)
    CHECK(fx.at("return vec4(float(int(1e30)));") == kIntMax);
    CHECK(fx.at("return vec4(float(int(-1e30)));") == -kIntMax);
    CHECK(fx.at("return vec4(float(int(sqrt(-1.0))));") == 0.0f);  // NaN -> 0
    CHECK(fx.at("return vec4(float(int(-2.7)));") == -2.0f);        // truncates toward zero
    CHECK(fx.at("int z = x - x; return vec4(float(7 / z), float(7 % z), 0.0, 0.0);", 5, 7, 0) == 0.0f);
    CHECK(fx.at("int z = x - x; return vec4(float(7 / z), float(7 % z), 0.0, 0.0);", 5, 7, 1) == 0.0f);
    CHECK(fx.at("int m = -2147483647 - 1; return vec4(float(m / -1), float(m % -1), float(m * 2), 0.0);", 0, 0, 0) == -kIntMax);
    CHECK(fx.at("int m = -2147483647 - 1; return vec4(float(m / -1), float(m % -1), float(m * 2), 0.0);", 0, 0, 1) == 0.0f);
    CHECK(fx.at("int m = -2147483647 - 1; return vec4(float(m / -1), float(m % -1), float(m * 2), 0.0);", 0, 0, 2) == 0.0f);
    CHECK(std::isinf(fx.at("float z = float(x - x); return vec4(1.0 / z);")));
}

TEST_CASE("Interpreter: input samples, edges, frames and channels", "[expr][interp]") {
    Fixture fx;
    CHECK(fx.at("return A(x, y).rgba;", 12, 34, 0) == 12.25f);
    CHECK(fx.at("return A(x, y).rgba;", 12, 34, 1) == 34.0f);
    CHECK(fx.at("return A(x, y).rgba;", 12, 34, 2) == 10.0f);  // frame
    CHECK(fx.at("return A(x, y).rgba;", 12, 34, 3) == 0.5f);
    CHECK(fx.at("return vec4(A(x + 3, y - 1).depth.Z);", 12, 34) == 115.0f);
    CHECK(fx.at("return vec4(A(x, y).b, A(x, y).g, A(x, y).r, A(x, y).a);", 12, 34, 2) == 12.25f);
    // Clamp edge mode: outside the input reads its nearest edge pixel.
    CHECK(fx.at("return vec4(A(x - 1000, y + 1000).rg, 0.0, 0.0);", 12, 34, 0) == 0.25f);
    CHECK(fx.at("return vec4(A(x - 1000, y + 1000).rg, 0.0, 0.0);", 12, 34, 1) == 199.0f);
    // Other frames: only the ones the node requested; anything else reads 0.
    auto frames = [&](const std::string& src) {
        return fx.run(src, Box2i{3, 3, 4, 4}, 10, {9, 10, 12}).at(0, 3, 3);
    };
    CHECK(frames("return vec4(A(x, y, frame - 1).b);") == 9.0f);
    CHECK(frames("return vec4(A(x, y, frame + 2).b);") == 12.0f);
    CHECK(frames("return vec4(A(x, y, frame + 1).b);") == 0.0f);   // 11 wasn't requested
    CHECK(frames("return vec4(A(x, y, frame - 50).b);") == 0.0f);
    // Missing channel reads 0.
    CHECK(fx.at("return vec4(A(x, y).motion.u + 1.0);") == 1.0f);
}

TEST_CASE("Interpreter: filtered reads", "[expr][interp][filters]") {
    Fixture fx;
    // The ramp: r = x + 0.25, g = y, b = frame, a = 0.5, depth = 100 + x, per pixel. Pixel centres
    // are at i + 0.5, so bilinear at position u gives (u - 0.5) + 0.25 = u - 0.25 inside the image.
    const auto lin = fx.run("return vec4(A(float(x) * 0.37 + 2.0, float(y) * 0.81 + 3.0).rgba);", Box2i{0, 0, 40, 30});
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            REQUIRE(lin.at(0, x, y) == Catch::Approx(float(x) * 0.37f + 2.0f - 0.25f).margin(1e-5));
            REQUIRE(lin.at(1, x, y) == Catch::Approx(float(y) * 0.81f + 3.0f - 0.5f).margin(1e-5));
            REQUIRE(lin.at(3, x, y) == 0.5f);
        }
    // At a pixel centre, interpolating filters return the pixel; impulse returns the pixel containing
    // the point.
    for (std::string f : {"bilinear", "cubic", "keys", "simon", "rifman", "lanczos4", "lanczos6", "sinc4"}) {
        INFO(f);
        CHECK(fx.at("return vec4(A(12.5, 34.5, frame, " + f + ").r);") == Catch::Approx(12.25f).margin(1e-5));
    }
    CHECK(fx.at("return vec4(A(12.9, 34.1, frame, impulse).r);") == 12.25f);
    CHECK(fx.at("return vec4(A(-0.1, 34.1, frame, impulse).r);") == 0.25f);  // pixel -1, clamped to 0
    // Smoothing filters on a ramp: still the ramp (they reproduce linear functions).
    CHECK(fx.at("return vec4(A(20.3, 40.0, frame, mitchell).g);") == Catch::Approx(39.5f).margin(1e-4));
    // Constant channel: every filter gives the constant, also where taps clamp at the edge.
    for (std::string f : {"impulse", "bilinear", "cubic", "keys", "simon", "rifman", "mitchell", "parzen", "notch",
                          "lanczos4", "lanczos6", "sinc4"}) {
        INFO(f);
        CHECK(fx.at("return vec4(A(1.3, 197.9, frame, " + f + ").a);") == Catch::Approx(0.5f).margin(1e-6));
    }
    // Edges clamp: far left reads column 0.
    CHECK(fx.at("return vec4(A(-50.0, 10.0).r);") == 0.25f);
    // Double positions: double result.
    CHECK(fx.at("double u = 10.5; return vec4(float(A(u, 3.5).depth.Z - 110.0));") == 0.0f);
    // Frames and channels as for exact reads.
    auto framed = [&](const std::string& src) { return fx.run(src, Box2i{3, 3, 4, 4}, 10, {9, 10, 12}).at(0, 3, 3); };
    CHECK(framed("return vec4(A(5.5, 5.5, frame - 1, cubic).b);") == Catch::Approx(9.0f));
    CHECK(framed("return vec4(A(5.5, 5.5, frame + 1, cubic).b);") == 0.0f);  // frame 11 not loaded
    CHECK(fx.at("return vec4(A(5.2, 5.7, frame, lanczos6).motion.u + 1.0);") == 1.0f);
}

TEST_CASE("Filtered reads across tile seams, edges and odd positions (JIT == interpreter)", "[expr][interp][filters]") {
    Fixture fx;  // the fixture checks every pixel of every run against the JIT, bit for bit
    for (std::string f : {"impulse", "bilinear", "cubic", "keys", "simon", "rifman", "mitchell", "parzen", "notch",
                          "lanczos4", "lanczos6", "sinc4"}) {
        INFO(f);
        // x positions 200..290 cross the tile seam at 256 and the right edge at 300; y runs from
        // -20 (below the image) through the bottom edge.
        fx.run("return A(float(x) * 0.731 + 200.0 + float(y) * 0.013, float(y) * 1.37 - 20.0, frame, " + f + ").rgba;",
               Box2i{0, 0, 120, 40});
        fx.run("double u = double(x) * 0.731 + 200.0; double v = double(y) * 0.37 + 180.0;\n"
               "return vec4(vec3(A(u, v, frame, " + f + ").rgb), float(A(u, v, frame, " + f + ").depth.Z));",
               Box2i{0, 0, 120, 40});
        fx.run("return vec4(A(sqrt(-1.0), 5.0, frame, " + f + ").r, A(1e30, -1e30, frame, " + f + ").g, "
               "A(float(x), 3.0, frame, " + f + ").motion.u, 1.0);",
               Box2i{0, 0, 4, 1});
        // Fractions 0 (pixel centres), 1 by rounding (the float just below a centre), and tiny.
        fx.run("float c = float(x) + 200.5; float below = c - c * 5.9604645e-8;\n"
               "return vec4(A(c, 10.5, frame, " + f + ").r, A(below, 10.5, frame, " + f + ").g, "
               "A(0.5 + 1e-30, 10.5 + float(y) * 1e-7, frame, " + f + ").b, A(double(x) + 0.5 + 1e-300, 7.5, frame, " + f + ").a);",
               Box2i{0, 0, 60, 4});
    }
}

TEST_CASE("Splat kernels accumulate weighted values", "[expr][interp][splat]") {
    Fixture fx;
    const Box2i box{0, 0, 40, 30};
    auto at = [&](const std::vector<std::vector<double>>& p, int c, int x, int y, Box2i t = Box2i{0, 0, 40, 30}) {
        return p[static_cast<std::size_t>(c)][static_cast<std::size_t>((y - t.y1) * t.width() + (x - t.x1))];
    };
    // Identity: each pixel lands on its own centre: weight 1, the pixel's value.
    const auto id = fx.splat("write(float(x) + 0.5, float(y) + 0.5, A(x, y).rgba);", box, box);
    for (int y = 0; y < 30; ++y)
        for (int x = 0; x < 40; ++x) {
            REQUIRE(at(id, 0, x, y) == double(float(x) + 0.25f));
            REQUIRE(at(id, 1, x, y) == double(y));
            REQUIRE(at(id, 4, x, y) == 1.0);
        }
    // Half a pixel to the right: each output gets half of itself and half of its left neighbour.
    const auto half = fx.splat("write(float(x) + 1.0, float(y) + 0.5, A(x, y).rgba);", box, box);
    CHECK(at(half, 4, 0, 5) == 0.5);  // nothing from the left at the edge
    CHECK(at(half, 4, 10, 5) == 1.0);
    CHECK(at(half, 0, 10, 5) == 0.5 * 9.25 + 0.5 * 10.25);
    // Weight, several splats per pixel, impulse.
    const auto w = fx.splat("write(3.7, 2.2, vec4(1.0, 2.0, 3.0, 4.0), 0.5, impulse);\n"
                            "if (x == 0 && y == 0) write(3.1, 2.9, vec4(10.0), 2.0, impulse);",
                            Box2i{0, 0, 4, 2}, Box2i{0, 0, 8, 8}, HostInterface{.inputs = {"A"}, .uniforms = {}});
    CHECK(at(w, 4, 3, 2, Box2i{0, 0, 8, 8}) == 8 * 0.5 + 2.0);  // 8 source pixels at 0.5, plus one at 2
    CHECK(at(w, 0, 3, 2, Box2i{0, 0, 8, 8}) == 8 * 0.5 * 1.0 + 2.0 * 10.0);
    CHECK(at(w, 3, 3, 2, Box2i{0, 0, 8, 8}) == 8 * 0.5 * 4.0 + 2.0 * 10.0);
    // Parzen spreads over 4x4 taps; inside the target the weights sum to 1 per splat.
    const auto pz = fx.splat("write(float(x) * 0.37 + 10.2, float(y) * 0.61 + 8.9, vec4(1.0), 1.0, parzen);", Box2i{0, 0, 20, 10}, box);
    double total = 0;
    for (double v : pz[4]) total += v;
    CHECK(total == Catch::Approx(200.0).epsilon(1e-6));  // float positions: weights in float
    // Taps outside the target are dropped; NaN and infinite positions too; early return.
    const auto off = fx.splat("if (x == 1) return;\n"
                              "write(-0.5 + float(x), 1.5, vec4(1.0));\n"
                              "write(sqrt(-1.0), 1.5, vec4(1.0));\n"
                              "write(1.0 / 0.0, 1.5, vec4(1.0));",
                              Box2i{0, 0, 3, 1}, Box2i{0, 0, 4, 4});
    CHECK(at(off, 4, 0, 1, Box2i{0, 0, 4, 4}) == 0.0);  // x=0 splats at -0.5: pixel -1 only, dropped
    CHECK(at(off, 4, 1, 1, Box2i{0, 0, 4, 4}) == 1.0);  // x=2 splats at 1.5: the centre of pixel 1
    double sum = 0;
    for (double v : off[4]) sum += v;
    CHECK(sum == 1.0);
}

TEST_CASE("Depth-tested splats: the nearest surface wins, close ones blend", "[expr][interp][splat]") {
    Fixture fx;
    const Box2i t{0, 0, 8, 8};
    auto at = [&](const std::vector<std::vector<double>>& p, int c, int x, int y) {
        return p[static_cast<std::size_t>(c)][static_cast<std::size_t>(y * 8 + x)];
    };
    // Two source pixels land on pixel (3, 2): x = 0 is near (z 10, red), x = 1 is far (z 20, green).
    const auto two = fx.splat("if (x == 0) write(3.5, 2.5, 10.0, vec4(1.0, 0.0, 0.0, 1.0));\n"
                              "else write(3.5, 2.5, 20.0, vec4(0.0, 1.0, 0.0, 1.0));",
                              Box2i{0, 0, 2, 1}, t);
    CHECK(at(two, 5, 3, 2) == 10.0);  // zNear
    CHECK(at(two, 0, 3, 2) == 1.0);   // only red accumulated
    CHECK(at(two, 1, 3, 2) == 0.0);
    CHECK(at(two, 4, 3, 2) == 1.0);
    // Within the tolerance (1%: 10.05 <= 10 + 0.1) both count.
    const auto close = fx.splat("write(3.5, 2.5, x == 0 ? 10.0 : 10.05, vec4(float(x + 1)));", Box2i{0, 0, 2, 1}, t);
    CHECK(at(close, 4, 3, 2) == 2.0);
    CHECK(at(close, 0, 3, 2) == 3.0);  // 1 + 2
    const auto tight = fx.splat("write(3.5, 2.5, x == 0 ? 10.0 : 10.05, vec4(float(x + 1)));", Box2i{0, 0, 2, 1}, t, {}, {}, 0.001);
    CHECK(at(tight, 4, 3, 2) == 1.0);
    // Splats without depth always accumulate and claim nothing; mixed in one kernel.
    const auto mixed = fx.splat("write(3.5, 2.5, 10.0, vec4(1.0));\nwrite(3.5, 2.5, vec4(5.0));", Box2i{0, 0, 1, 1}, t);
    CHECK(at(mixed, 4, 3, 2) == 2.0);
    CHECK(at(mixed, 5, 3, 2) == 10.0);
    // NaN / infinite depth: dropped. A tap with weight 0 claims no depth (bilinear at a centre).
    const auto odd = fx.splat("write(3.5, 2.5, sqrt(-1.0), vec4(1.0));\nwrite(3.5, 2.5, 1.0 / 0.0, vec4(1.0));\n"
                              "write(5.5, 5.5, 4.0, vec4(1.0));",
                              Box2i{0, 0, 1, 1}, t);
    CHECK(at(odd, 4, 3, 2) == 0.0);
    CHECK(at(odd, 5, 3, 2) == std::numeric_limits<double>::infinity());
    CHECK(at(odd, 5, 5, 5) == 4.0);
    CHECK(at(odd, 5, 6, 5) == std::numeric_limits<double>::infinity());  // the zero-weight neighbour tap
    // The whole footprint claims depth: a near splat half way between pixels 2 and 3 hides a far
    // one landing on pixel 3's centre.
    const auto leak = fx.splat("if (x == 0) write(3.0, 2.5, 10.0, vec4(1.0, 0.0, 0.0, 1.0));\n"
                               "else write(3.5, 2.5, 50.0, vec4(0.0, 1.0, 0.0, 1.0));",
                               Box2i{0, 0, 2, 1}, t);
    CHECK(at(leak, 5, 3, 2) == 10.0);
    CHECK(at(leak, 1, 3, 2) == 0.0);
    CHECK(at(leak, 4, 3, 2) == 0.5);
}

TEST_CASE("Splats across odd positions (JIT == interpreter)", "[expr][interp][splat]") {
    Fixture fx;  // splat() compares the JIT's accumulators bit for bit
    for (std::string f : {"impulse", "bilinear", "parzen"}) {
        INFO(f);
        fx.splat("write(float(x) * 1.731 - 3.0, float(y) * 0.37 - 1.0, A(x, y).rgba, 0.7, " + f + ");",
                 Box2i{0, 0, 60, 40}, Box2i{-2, -2, 50, 20});
        fx.splat("double u = double(x) * 0.5 + 0.25; write(u, double(y) + 0.75, dvec4(A(u, 3.5).rgba), 1.0, " + f + ");",
                 Box2i{0, 0, 30, 10}, Box2i{0, 0, 32, 12});
        fx.splat("write(1e30, -1e30, vec4(1.0), 1.0, " + f + "); write(sqrt(-1.0), 2.5, vec4(1.0), 1.0, " + f + ");",
                 Box2i{0, 0, 2, 2}, Box2i{0, 0, 4, 4});
        // Depth-tested, both passes; depths that collide within and outside the tolerance.
        fx.splat("write(float(x) * 0.731 - 3.0, float(y) * 0.5 - 1.0, 100.0 + float((x * 7 + y * 3) % 11) * 0.4, A(x, y).rgba, 0.7, " +
                     f + ");\nif (x % 4 == 0) write(float(y), 2.5, vec4(1.0), 2.0, " + f + ");",
                 Box2i{0, 0, 60, 40}, Box2i{-2, -2, 50, 20});
    }
}

TEST_CASE("Interpreter: uniforms and array indices clamp", "[expr][interp]") {
    Fixture fx;
    HostInterface h{.inputs = {"A"}, .uniforms = {}};
    h.uniforms = {{"gain", Type::floatType(), 0}, {"k", Type::doubleType(), 3}, {"R", Type::mat3(Scalar::Double), 1}};
    const UniformValues u{{2.5}, {10.0, 20.0, 30.0}, {0, 1, 0, 1, 0, 0, 0, 0, 1}};
    auto at = [&](const std::string& src) { return fx.run(src, Box2i{0, 0, 1, 1}, 10, {10}, h, u).at(0, 0, 0); };
    CHECK(at("return vec4(gain);") == 2.5f);
    CHECK(at("return vec4(float(k[1]));") == 20.0f);
    CHECK(at("return vec4(float(k[-5]));") == 10.0f);
    CHECK(at("return vec4(float(k[99]));") == 30.0f);
    CHECK(at("return vec4(vec3(R[0] * dvec3(1.0, 2.0, 3.0)), 1.0);") == 2.0f);  // rows swap x and y
}

TEST_CASE("Interpreter: loops, phis and short-circuit evaluation", "[expr][interp]") {
    Fixture fx;
    // Swapping through loop phis needs parallel copies.
    CHECK(fx.at("float a = 1.0; float b = 2.0;\nfor (int i = 0; i < 3; i++) { float t = a; a = b; b = t; }\nreturn vec4(a, b, 0.0, 0.0);", 0, 0, 0) == 2.0f);
    CHECK(fx.at("float a = 1.0; float b = 2.0;\nfor (int i = 0; i < 3; i++) { float t = a; a = b; b = t; }\nreturn vec4(a, b, 0.0, 0.0);", 0, 0, 1) == 1.0f);
    const auto out = fx.run(
        "int s = 0;\n"
        "int i = 0;\n"
        "while (true) {\n"
        "    i++;\n"
        "    if (i % 2 == 0) continue;\n"
        "    if (i > x) break;\n"
        "    s += i;\n"
        "}\n"
        "return vec4(float(s), float(i), 0.0, 0.0);\n",
        Box2i{0, 0, 20, 1});
    for (int x = 0; x < 20; ++x) {
        int s = 0, i = 0;
        for (;;) {
            ++i;
            if (i % 2 == 0) continue;
            if (i > x) break;
            s += i;
        }
        REQUIRE(out.at(0, x, 0) == float(s));
        REQUIRE(out.at(1, x, 0) == float(i));
    }
    // && doesn't evaluate its right side when the left is false: no division by zero, which
    // would give inf here.
    CHECK(fx.at("float z = float(x - x); bool ok = z != 0.0 && 1.0 / z > 1.0; return vec4(ok ? 1.0 : 0.0);") == 0.0f);
}

TEST_CASE("Interpreter: uniform entry code runs once per call", "[expr][interp]") {
    const CompileResult r = compile("float g = sqrt(2.0) * float(frame);\nreturn vec4(A(x, y).r * g);", HostInterface{.inputs = {"A"}, .uniforms = {}});
    REQUIRE(r.ok());
    const InterpCode& c = r.program->interp;
    CHECK(c.prologueCount >= 4);  // the constant, frame, the conversion, sqrt, the multiply
    for (std::uint32_t i = 0; i < c.prologueCount; ++i) CHECK(c.instrs[i].op != ir::Op::Sample);
}

TEST_CASE("compile() reports syntax errors before type errors", "[expr][interp]") {
    const CompileResult r = compile("float a = ofset\nreturn vec4(a);", HostInterface{.inputs = {"A"}, .uniforms = {}});
    CHECK_FALSE(r.ok());
    REQUIRE(r.diagnostics.errorCount() == 1);
    CHECK(r.diagnostics[0].message == "expected ';', found 'return'");
}

TEST_CASE("Filtered read cost per filter, 1M reads", "[!benchmark][expr][filters]") {
    Fixture fx;
    std::vector<tc::image::TileView> views{fx.ev.view(&fx.ramp, RenderContext{10.0}, fx.ramp.getRegionOfDefinition({}))};
    const std::vector<int> frames{10};
    const InputFrames in{views, frames};
    ExecContext ctx;
    ctx.frame = 10;
    ctx.width = 300;
    ctx.height = 200;
    ctx.inputs = std::span<const InputFrames>(&in, 1);
    const Box2i box{0, 0, 1000, 1000};
    tc::image::ImageBuffer out(box, tc::image::rgbaChannels());
    // Scattered positions over the whole 300x200 input (so some footprints cross tile seams).
    auto kernel = [](const std::string& f) {
        return "float u = float((x * 37 + y * 11) % 300) + 0.37; float v = float((y * 13 + x * 3) % 200) + 0.61;\n"
               "return vec4(A(u, v, frame, " + f + ").rgb, 1.0);";
    };
    const CompileResult exact = compile("return vec4(A((x * 37 + y * 11) % 300, (y * 13 + x * 3) % 200).rgb, 1.0);", HostInterface{.inputs = {"A"}, .uniforms = {}});
    REQUIRE(exact.ok());
    const Backend backend = kJitAvailable ? Backend::Jit : Backend::Interpreter;
    BENCHMARK("exact read A(ix, iy).rgb") {
        execute(*exact.program, ctx, box, out, backend);
        return out.at(0, 500, 500);
    };
    for (std::string f : {"impulse", "bilinear", "cubic", "mitchell", "lanczos4", "lanczos6", "sinc4"}) {
        const CompileResult r = compile(kernel(f), HostInterface{.inputs = {"A"}, .uniforms = {}});
        REQUIRE(r.ok());
        BENCHMARK("A(u, v, frame, " + f + ").rgb") {
            execute(*r.program, ctx, box, out, backend);
            return out.at(0, 500, 500);
        };
    }
}

TEST_CASE("Threaded scatter matches serial across chunks, bands and tile seams", "[expr][interp][splat]") {
    Fixture fx;  // splat() requires the threaded path to equal the serial one bit for bit
    const Box2i source{0, 0, 120, 600};   // 3 chunks of 256 rows, 38 bands of 16
    const Box2i target{-40, -30, 700, 620};  // several output tiles, negative coordinates
    for (const std::string f : {"impulse", "bilinear", "cubic", "lanczos4"}) {
        INFO(f);
        // Spread over the target, crossing seams.
        fx.splat("write(float(x) * 2.31 - 20.7, float(y) * 1.07 - 11.3, A(x, y).rgba, 0.75, " + f + ");", source, target);
        // Many bands land on the same pixels: their order is what the replay must keep.
        fx.splat("write(float(x % 37) + 250.5, float(y % 23) + 251.25, A(x, y).rgba * float(y + 1), 1.0 + float(x % 3), " + f +
                     ");\nwrite(float(y) * 0.5 + 0.25, float(x) + 0.75, vec4(float(x * y % 13)), 1.0, " + f + ");",
                 source, target);
        // Depth-tested, two passes, with nearer and farther layers from different bands.
        fx.splat("double z = 10.0 + double((x * 7 + y * 3) % 11);\n"
                 "write(float(x % 64) + 255.5, float(y % 48) + 255.5, z, A(x, y).rgba, 1.0, " + f + ");",
                 source, target);
        // Records written by JIT code (2026-12-10) next to the call's: double positions (SplatRecordD),
        // float and double writes in one kernel, several writes per pixel (the record buffer grows),
        // weights a float can't hold and NaN values (full records), in a float kernel too.
        fx.splat("write(double(x) * 2.31 - 20.7, double(y) * 1.07 - 11.3, A(x, y).rgba, 0.75, " + f + ");", source, target);
        fx.splat("write(float(x) * 0.5 + 3.25, float(y) + 0.5, A(x, y).rgba, 1.0, " + f + ");\n"
                 "write(double(x) * 0.7 + 1.1, double(y) * 0.9, A(x, y).rgba * 0.5, double(x) * 0.1 + 0.3, " + f + ");\n"
                 "if (x % 9 == 0) write(double(y) * 0.2, double(x) + 0.5, vec4(sqrt(float(x % 2) - 1.0)), 1.0, " + f + ");",
                 source, target);
        fx.splat("for (int k = 0; k < 3; ++k) write(float(x) * 0.5 + float(k) * 3.5, float(y) + 0.25, A(x, y).rgba, 1.0, " + f + ");\n"
                 "if (x % 11 == 0) write(float(y), float(x), A(x, y).rgba, sqrt(-1.0 - float(x % 2)), " + f + ");",
                 source, target);
    }
}

TEST_CASE("Windowed neighbourhood reads (JIT) == clamped view reads (interpreter)", "[expr][interp][ranges]") {
    // run() compares both backends bit for bit; the interpreter never reads windows, so this checks
    // the window copy: edges and corners (clamp), tile seams, negative coordinates, a frame that
    // isn't loaded, a missing channel, a knob radius, and windowed next to unwindowed reads.
    Fixture fx;
    const HostInterface host{.inputs = {"A"}, .uniforms = {{"r", Type::intType(), 0}}};
    const std::string blur =
        "vec4 a = vec4(0.0);\n"
        "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += A(x + i, y + j) * float(i + 2 * j + 7);\n"
        "float z = 0.0;\n"
        "for (int i = 0; i < 3; ++i) z += A(x + i, y, frame - 1).depth.Z + A(x, y + i, frame + 4).r;\n"  // frame + 4 isn't loaded
        "float m = A(x - 1, y + 1).motion.u;\n"   // a channel the input lacks: 0
        "float d = A(x + int(A(x, y).r) % 5, y).g;\n"  // data-dependent: the view path
        "return vec4(a.r + z, a.g + m, a.b + d, a.a);\n";
    for (int r : {0, 1, 3, 9}) {
        const UniformValues u{{double(r)}};
        // The ramp covers [-20, 300) x [-10, 200); boxes over its edges and corners and a tile seam.
        for (const Box2i box : {Box2i{-30, -15, 10, 20}, Box2i{240, 180, 310, 215}, Box2i{250, 0, 262, 40}, Box2i{-5, 100, 290, 103}})
            (void)fx.run(blur, box, 10, {9, 10}, host, u);
    }
}

TEST_CASE("User functions: inlined, both backends, arguments evaluated before binding", "[expr][interp][functions]") {
    Fixture fx;
    // Arguments are all evaluated before any is bound: f(1, f(2, 3)) = 1 * 10 + (2 * 10 + 3).
    CHECK(fx.at("float f(float a, float b) { return a * 10.0 + b; }\nreturn vec4(f(1.0, f(2.0, 3.0)));") == 33.0f);
    // Early returns, loops inside, calls inside loops, functions calling earlier functions.
    const std::string src =
        "float sq(float v) { return v * v; }\n"
        "int firstOver(float limit) {\n"
        "    for (int i = 0; i < 100; ++i) { if (sq(float(i)) > limit) return i; }\n"
        "    return -1;\n"
        "}\n"
        "double dist(dvec2 a, dvec2 b) { dvec2 d = a - b; return sqrt(dot(d, d)); }\n"
        "vec3 tint(vec3 c, float k) { if (k <= 0.0) return c; return c * vec3(1.0, k, k * k); }\n"
        "float acc = 0.0;\n"
        "for (int j = 0; j < 3; ++j) acc += sq(float(x + j)) * 0.001;\n"
        "return vec4(float(firstOver(float(x * y))), float(dist(dvec2(double(x), 0.0), dvec2(0.0, double(y)))),\n"
        "            tint(A(x, y).rgb, float(y) * 0.1 - 0.5).g + acc, 1.0);\n";
    const auto out = fx.run(src, Box2i{0, 0, 30, 20});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 20; y += 3)
        for (int x = 0; x < 30; x += 4) {
            int first = -1;
            for (int i = 0; i < 100; ++i)
                if (float(i) * float(i) > float(x * y)) {
                    first = i;
                    break;
                }
            CHECK(out.at(0, x, y) == float(first));
            CHECK(out.at(1, x, y) == float(std::sqrt(double(x) * double(x) + double(y) * double(y))));
        }
}

TEST_CASE("User functions: reads through a helper keep their proven ranges (windows), scatters", "[expr][interp][functions]") {
    Fixture fx;
    // tap(i, j) reads A at x + i, y + j: inlined, the loop's ranges still bound the read.
    const std::string blur = "vec4 tap(int i, int j) { return A(x + i, y + j); }\n"
                             "vec4 s = vec4(0.0);\n"
                             "for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) s += tap(i, j);\n"
                             "return s / 25.0;";
    const CompileResult r = compile(blur, HostInterface{.inputs = {"A"}, .uniforms = {}}, {.jit = false});
    REQUIRE(r.ok());
    bool bounded = false;
    for (const ir::SampleRef& s : r.program->function.samples) bounded = bounded || (s.bounded() && s.bounds.size() > 4);
    CHECK(bounded);
    (void)fx.run(blur, Box2i{-25, -15, 20, 12});  // across the ramp's edge: both backends, bit for bit

    // A void function that writes (scatter).
    const auto acc = fx.splat("void put(float dx, vec4 v) { write(float(x) + 0.5 + dx, float(y) + 0.5, v); }\n"
                              "put(0.0, vec4(1.0));\nput(1.0, vec4(2.0));",
                              Box2i{0, 0, 4, 1}, Box2i{0, 0, 5, 1});
    CHECK(acc[4][0] == 1.0);  // weight at x = 0: the first write only
    CHECK(acc[4][1] == 2.0);  // x = 1: both
    CHECK(acc[0][1] == 3.0);  // r: 1 + 2
}

TEST_CASE("User functions: out and inout parameters (copied back left to right, out starts at 0)", "[expr][interp][functions]") {
    Fixture fx;
    // Two results at once; a non-void function with out parameters may be called on its own line.
    const std::string src =
        "void polar(vec2 p, out float r, out float a) { r = length(p); a = atan2(p.y, p.x); }\n"
        "void bump(inout int n, int by) { n += by; }\n"
        "float zero(out float z) { return z + 1.0; }\n"  // z starts at 0
        "float twice(inout vec3 v) { v = v * 2.0; return v.x; }\n"
        "float r = 0.0; float a = 0.0;\n"
        "polar(vec2(float(x), float(y)), r, a);\n"
        "int n = 1; bump(n, 2); bump(n, x);\n"
        "float z = 5.0; float one = zero(z);\n"
        "vec3 v = vec3(1.0, 2.0, 3.0); twice(v); twice(v);\n"
        "vec4 c = vec4(0.0); polar(vec2(3.0, 4.0), c.x, c.y);\n"  // one component of a vector
        "out = vec4(r, a, float(n), one + z + v.z + c.x);";
    const auto out = fx.run(src, Box2i{0, 0, 12, 9});
    for (int y = 0; y < 9; y += 2)
        for (int x = 0; x < 12; x += 3) {
            CHECK(out.at(0, x, y) == std::sqrt(float(x) * float(x) + float(y) * float(y)));
            CHECK(out.at(2, x, y) == float(3 + x));
            CHECK(out.at(3, x, y) == 1.0f + 0.0f + 12.0f + 5.0f);
        }
    // Output channels as an out argument.
    CHECK(fx.at("void grey(out vec3 c) { c = vec3(0.5); }\ngrey(out.rgb);", 3, 4, 1) == 0.5f);
}

TEST_CASE("User functions: array parameters read the uniform array each call passes (both backends)", "[expr][interp][functions]") {
    Fixture fx;
    HostInterface h{.inputs = {"A"}, .uniforms = {}};
    h.uniforms = {{"gains", Type::floatType(), 4}};
    const UniformValues u{{1.0, 2.0, 3.0, 4.0}};
    // Arrays are read-only; a call passes a uniform array or the caller's array parameter, which
    // is how nested calls see the same uniform. The index may vary per pixel.
    const std::string src =
        "float total(float v[4]) { float s = 0.0; for (int i = 0; i < 4; i++) s += v[i]; return s; }\n"
        "float second(float v[4]) { return v[1]; }\n"
        "float nested(float v[4]) { return total(v) + second(v); }\n"
        "float pick(float v[4], int i) { return v[i]; }\n"
        "float count(float v[4]) { return float(v.length); }\n"
        "out = vec4(total(gains), nested(gains), pick(gains, x), count(gains) + float(gains.length) * 10.0);";
    const auto out = fx.run(src, Box2i{0, 0, 4, 1}, 10, {10}, h, u);
    for (int x = 0; x < 4; ++x) {
        CHECK(out.at(0, x, 0) == 10.0f);
        CHECK(out.at(1, x, 0) == 12.0f);
        CHECK(out.at(2, x, 0) == float(x + 1));
        CHECK(out.at(3, x, 0) == 44.0f);  // v.length 4 + gains.length 4 * 10
    }
}

TEST_CASE("mat4 and dmat4: constructors, products, transpose, inverse (both backends)", "[expr][interp]") {
    Fixture fx;
    const std::string m = "mat4 m = mat4(2.0, 0.0, 0.0, 1.0,  0.0, 3.0, 0.0, 2.0,  0.0, 0.0, 4.0, 3.0,  0.0, 0.0, 0.0, 1.0);\n"
                          "vec4 p = vec4(1.0, 1.0, 1.0, 1.0);\n";
    CHECK(fx.at(m + "return m * p;", 0, 0, 0) == 3.0f);   // row 0 . p
    CHECK(fx.at(m + "return m * p;", 0, 0, 2) == 7.0f);
    CHECK(fx.at(m + "return p * m;", 0, 0, 3) == 7.0f);   // p . column 3
    CHECK(fx.at(m + "return transpose(m) * p;", 0, 0, 3) == 7.0f);
    CHECK(fx.at(m + "return (m * m) * vec4(0.0, 0.0, 0.0, 1.0);", 0, 0, 0) == 3.0f);  // 2*1 + 1*1
    // Rows as vec4s.
    CHECK(fx.at("mat4 r = mat4(vec4(1.0, 2.0, 3.0, 4.0), vec4(0.0), vec4(0.0), vec4(0.0));\nreturn r * vec4(1.0);", 0, 0, 0) == 10.0f);
    // inverse: M * inverse(M) is the identity (to rounding), also for mat3 and doubles.
    CHECK(fx.at(m + "return (m * inverse(m)) * vec4(0.0, 0.0, 0.0, 1.0);", 0, 0, 3) == 1.0f);
    CHECK(fx.at(m + "return inverse(m) * (m * vec4(0.5, -2.0, 7.0, 1.0));", 0, 0, 2) == 7.0f);
    CHECK(std::fabs(fx.at("dmat4 d = dmat4(4.0, 7.0, 2.0, 1.0,  3.0, 6.0, 1.0, 0.5,  2.0, 5.0, 3.0, 2.0,  1.0, 1.0, 1.0, 9.0);\n"
                          "dvec4 q = dvec4(0.3, 0.7, -1.1, 2.0);\nreturn vec4((inverse(d) * (d * q)) - q) * 1e6;",
                          0, 0, 1)) < 1.0f);
    CHECK(fx.at("mat3 a = mat3(2.0, 0.0, 0.0,  0.0, 4.0, 0.0,  0.0, 0.0, 8.0);\nreturn vec4(inverse(a) * vec3(1.0), 1.0);", 0, 0, 2) == 0.125f);
    // A per-pixel matrix (varying), so the backends really compute it (run() compares their bits).
    (void)fx.run("dmat4 d = dmat4(double(x) + 2.0, 1.0, 0.0, 0.5,  0.0, double(y) + 1.0, 2.0, 0.0,  1.0, 0.0, 3.0, 1.0,  0.0, 0.0, 0.0, 1.0);\n"
                 "mat4 f = mat4(float(x) + 1.5, 1.0, 0.0, 0.0,  0.0, 2.0, float(y), 0.0,  0.0, 1.0, 3.0, 1.0,  1.0, 0.0, 0.0, 1.0);\n"
                 "return vec4(inverse(d) * dvec4(1.0, 2.0, 3.0, 1.0)) + inverse(f) * vec4(1.0) + transpose(f) * vec4(float(x));",
                 Box2i{0, 0, 9, 7});
    // Singular: 1 / 0 as the arithmetic says (here 0 * inf = NaN).
    CHECK(std::isnan(fx.at("mat3 s = mat3(1.0, 0.0, 0.0,  0.0, 1.0, 0.0,  0.0, 0.0, 0.0);\nreturn vec4(inverse(s) * vec3(1.0), 1.0);", 0, 0, 0)));
}

TEST_CASE("Hoisting: per-iteration uniform work in a frame loop runs once per call, same bits", "[expr][interp][hoist]") {
    Fixture fx;
    HostInterface h{.inputs = {"A"}, .uniforms = {}};
    h.uniforms = {{"angles", Type::vec(Scalar::Double, 3), 64}, {"n", Type::intType(), 0}};
    UniformValues u(2);
    for (int i = 0; i < 64; ++i)
        for (double v : {10.0 + i, 20.0 - 0.5 * i, 3.0 * i}) u[0].push_back(v);
    u[1] = {10.0};
    // rotation() of a per-frame value, a division and a sqrt of uniforms: hoisted; the varying
    // product stays in the loop. `continue` at the current frame, as the reprojection does.
    const std::string src =
        "dvec3 acc = dvec3(0.0);\n"
        "for (int f = frame - n; f <= frame + n; f++) {\n"
        "    if (f == frame) continue;\n"
        "    int i = f - frame + n;\n"
        "    dmat3 R = rotation(angles[i], xzy);\n"
        "    double k = sqrt(double(i) + 1.0) / (double(n) + 0.5);\n"
        "    acc += R * dvec3(double(x), double(y), 1.0) * k;\n"
        "}\n"
        "out = vec4(vec3(acc * 1e-3), 1.0);";
    const CompileResult r = compile(src, h);
    REQUIRE(r.ok());
    REQUIRE(r.program->function.hoisted.size() == 1);
    CHECK(r.program->function.hoisted[0].roots.size() >= 2);
    (void)fx.run(src, Box2i{0, 0, 24, 9}, 10, {10}, h, u);  // the JIT's bits are the interpreter's
    // Longer than a table holds: the general version runs (same bits).
    u[1] = {31.0};
    (void)fx.run(src, Box2i{0, 0, 8, 3}, 40, {40}, h, u);
    // A counting-down loop, and one whose bound is a knob.
    const std::string down = "dvec3 acc = dvec3(0.0);\nfor (int i = 2 * n; i >= 0; --i) acc += rotation(angles[i]) * dvec3(double(x), 1.0, double(y));\n"
                             "out = vec4(vec3(acc * 1e-3), 1.0);";
    u[1] = {10.0};
    const CompileResult r2 = compile(down, h);
    REQUIRE(r2.ok());
    CHECK(r2.program->function.hoisted.size() == 1);
    (void)fx.run(down, Box2i{0, 0, 16, 5}, 10, {10}, h, u);
    // More iterations than a table holds (5000 > 8192 slots / 9): the general version runs.
    const std::string many = "dvec3 acc = dvec3(0.0);\nfor (int i = 0; i < n * 500; i++) acc += rotation(angles[i % 64]) * dvec3(double(x), 1.0, 0.5);\n"
                             "out = vec4(vec3(acc * 1e-4), 1.0);";
    const CompileResult r3 = compile(many, h);
    REQUIRE(r3.ok());
    CHECK(r3.program->function.hoisted.size() == 1);
    (void)fx.run(many, Box2i{0, 0, 3, 2}, 10, {10}, h, u);
    // Steps other than +-1: by 3 up, by 2 down (from an odd start), and a bound the counter
    // steps over (`!=` would never stop, so `<`).
    for (const char* loop : {"for (int i = 1; i < 2 * n + 1; i += 3)", "for (int i = 2 * n + 1; i >= 0; i -= 2)",
                             "for (int i = -n; i < n; i = i + 7)"}) {
        const std::string stepped = std::string("dvec3 acc = dvec3(0.0);\n") + loop +
                                    " acc += rotation(angles[i + n]) * dvec3(double(x), 1.0, double(y));\n"
                                    "out = vec4(vec3(acc * 1e-3), 1.0);";
        const CompileResult rs = compile(stepped, h);
        REQUIRE(rs.ok());
        CHECK(rs.program->function.hoisted.size() == 1);
        (void)fx.run(stepped, Box2i{0, 0, 16, 5}, 10, {10}, h, u);
    }
    // Nested loops (2026-12-07): work in an inner loop that depends only on the outer counter goes
    // into the outer loop's table, work on the inner counter into the inner's; an inner bound from
    // the outer counter (no inner table), a varying break and continue.
    const std::string nested =
        "dvec3 acc = dvec3(0.0);\n"
        "for (int f = 0; f < n; f++) {\n"
        "    for (int s = 0; s < 3; s++) {\n"
        "        if (s == 1) continue;\n"
        "        dmat3 R = rotation(angles[f], xzy);\n"
        "        dmat3 Q = rotation(angles[s + 20]);\n"
        "        acc += (R * Q) * dvec3(double(x), double(s), double(y));\n"
        "    }\n"
        "    for (int t = 0; t < f % 3 + 1; t++) {\n"
        "        if (x + t > 12) break;\n"
        "        acc += rotation(angles[f + 30]) * dvec3(1.0, double(t), double(x));\n"
        "    }\n"
        "}\n"
        "out = vec4(vec3(acc * 1e-3), 1.0);";
    const CompileResult rn = compile(nested, h);
    REQUIRE(rn.ok());
    CHECK(rn.program->function.hoisted.size() == 2);  // f (with the inner loops' f-only work) and s
    (void)fx.run(nested, Box2i{0, 0, 16, 5}, 10, {10}, h, u);
    // Cheap per-iteration work isn't worth a table.
    const CompileResult cheap = compile("float s = 0.0;\nfor (int i = 0; i < n; i++) s += float(i) * 2.0 + float(x);\nout = vec4(s);", h);
    REQUIRE(cheap.ok());
    CHECK(cheap.program->function.hoisted.empty());
}

#include <catch2/benchmark/catch_benchmark.hpp>

#include "tc/expr/jit.h"
#include "tc/nodes/expression.h"

TEST_CASE("Hoisting 1080p: rotation(angles@(f)) in a frame loop vs a host-derived camera", "[!benchmark][expr][hoist]") {
    tc::graph::Graph g;
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const Box2i hd{0, 0, 1920, 1080};
    // nested: the rotation is computed in a loop over 4 samples inside the frame loop (it depends
    // only on the frame: hoisted into the frame loop's table all the same).
    auto make = [&](const std::string& rot, bool nested = false) {
        auto& e = g.create<tc::nodes::Expression>();
        e.setFormat(hd);
        e.setFrameWindow(-10, 10);
        const std::string body = nested ? "    for (int s = 0; s < 4; s++) {\n        dmat3 R = " + rot + ";\n"
                                          "        acc += R * dvec3(double(x) + double(s) * 0.25, double(y), 1.0);\n    }\n"
                                        : "    dmat3 R = " + rot + ";\n    acc += R * dvec3(double(x), double(y), 1.0);\n";
        REQUIRE(e.setSource("param dvec3 rot;\nparam camera cam;\nparam int gen;\ndvec3 acc = dvec3(0.0);\n"
                            "for (int f = frame - 10; f <= frame + 10; f++) {\n" + body + "}\nout.rgb = vec3(acc * 1e-4);").empty());
        for (int f : {0, 20}) {
            e.setParamKey("rot", f, {10.0 + f, 20.0 + f, 30.0 + f}, tc::graph::Interp::Linear);
            e.setParamKey("cam", f, {0, 0, 0, 10.0 + f, 20.0 + f, 30.0 + f, 50, 24.576, 1}, tc::graph::Interp::Linear);
        }
        if (e.program()->jit) std::printf("%-28s compile %.1f ms, hoisted loops %zu\n", rot.c_str(), e.program()->jit->compileMs, e.program()->function.hoisted.size());
        return &e;
    };
    tc::nodes::Expression* lit = make("rotation(rot@(f), xzy)");
    tc::nodes::Expression* knob = make("cam@(f).rotation");
    tc::nodes::Expression* nested = make("rotation(rot@(f), xzy)", true);
    int gen = 0;
    BENCHMARK("rotation(rot@(f)) in a nested sample loop, all threads") {
        nested->setParam("gen", {double(++gen)});
        return ev.readRegion(nested, {10.0}, hd).byteSize();
    };
    BENCHMARK("rotation(rot@(f)) in the loop, all threads") {
        lit->setParam("gen", {double(++gen)});
        return ev.readRegion(lit, {10.0}, hd).byteSize();
    };
    BENCHMARK("cam@(f).rotation (host-derived), all threads") {
        knob->setParam("gen", {double(++gen)});
        return ev.readRegion(knob, {10.0}, hd).byteSize();
    };
}

TEST_CASE("Local arrays: computed indices read and write elements, clamped; both backends", "[expr][interp][arrays]") {
    Fixture fx;
    // A sort with computed indices, clamped reads, a counter array, vector elements, an out
    // argument and an array parameter fed a local array.
    const std::string src =
        "float sum(float a[5]) { float s = 0.0; for (int i = 0; i < a.length; ++i) s += a[i]; return s; }\n"
        "void put(out float r, float v) { r = v; }\n"
        "float v[5] = {float(x), 3.0, float(y), 1.0, 2.0};\n"
        "for (int i = 1; i < v.length; ++i)\n"
        "    for (int j = i; j > 0 && v[j - 1] > v[j]; --j) { float t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }\n"
        "int c[4];\n"
        "c[x % 4] += 1; c[x % 4]++;\n"
        "float w[] = {10.0, 20.0, 30.0};\n"
        "w[x - 10] = w[x - 10] + 1.0;\n"     // x < 10: clamps to w[0]
        "vec3 cs[2];\n"
        "cs[y % 2].y = 5.0;\n"
        "float o[2];\n"
        "put(o[y % 2], 7.0);\n"
        "out = vec4(v[2] + v[0] * 100.0 + v[4] * 10000.0,\n"
        "           float(c[x % 4] * 10 + c[(x + 1) % 4]) + w[0] * 100.0 + w[-5] + w[x + 100] * 1000.0,\n"
        "           cs[y % 2].y + cs[(y + 1) % 2].y * 10.0 + o[y % 2] * 100.0 + o[(y + 1) % 2] * 1000.0,\n"
        "           sum(v) + float(w.length));\n";
    const auto out = fx.run(src, Box2i{0, 0, 7, 6});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 6; ++y)
        for (int x = 0; x < 7; ++x) {
            std::vector<float> v{float(x), 3.0f, float(y), 1.0f, 2.0f};
            std::sort(v.begin(), v.end());
            CHECK(out.at(0, x, y) == v[2] + v[0] * 100.0f + v[4] * 10000.0f);
            CHECK(out.at(1, x, y) == 20.0f + 1100.0f + 11.0f + 30000.0f);
            CHECK(out.at(2, x, y) == 5.0f + 700.0f);
            CHECK(out.at(3, x, y) == float(x) + 3.0f + float(y) + 1.0f + 2.0f + 3.0f);
        }
}

TEST_CASE("Structs: fields, constructors, copies, functions (in, out, inout, returned), ?: ; both backends", "[expr][interp][structs]") {
    Fixture fx;
    const std::string src =
        "struct Hit { vec3 p; float d; int id; };\n"
        "Hit closer(Hit a, Hit b) { return a.d <= b.d ? a : b; }\n"
        "Hit make(float d) { return Hit(vec3(d, 2.0 * d, 3), d, int(d) * 10); }\n"
        "void push(inout Hit h, float by) { h.d += by; h.p.x = h.p.x + by; }\n"
        "void split(Hit h, out vec3 p, out Hit copy) { p = h.p; copy = h; copy.id += 1; }\n"
        "Hit a = make(float(x));\n"
        "Hit b = Hit(vec3(1.0), float(y), 7);\n"
        "Hit c = b;\n"                       // a copy: changing c leaves b alone
        "c.d = 100.0; c.p.y = 5.0;\n"
        "push(a, 0.5);\n"
        "Hit n = closer(a, b);\n"
        "vec3 p = vec3(0.0);\n"
        "Hit q = Hit(vec3(0.0), 0.0, 0);\n"
        "split(n, p, q);\n"
        "out = vec4(n.d + float(n.id) * 100.0, b.d + c.d * 10.0 + c.p.y * 1000.0 + b.p.y * 10000.0,\n"
        "           p.x + float(q.id) * 100.0, make(2.0).p.y + closer(b, c).d * 10.0);\n";
    const auto out = fx.run(src, Box2i{0, 0, 6, 5});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 5; ++y)
        for (int x = 0; x < 6; ++x) {
            INFO(x << ", " << y);
            const float ad = float(x) + 0.5f, apx = float(x) + 0.5f;
            const int aid = x * 10;
            const bool firstA = ad <= float(y);
            const float nd = firstA ? ad : float(y), npx = firstA ? apx : 1.0f;
            const int nid = firstA ? aid : 7;
            CHECK(out.at(0, x, y) == nd + float(nid) * 100.0f);
            CHECK(out.at(1, x, y) == float(y) + 1000.0f + 5000.0f + 10000.0f);
            CHECK(out.at(2, x, y) == npx + float(nid + 1) * 100.0f);
            CHECK(out.at(3, x, y) == 4.0f + float(y) * 10.0f);
        }
}

TEST_CASE("Structs: struct fields (nested), copies, ?:, functions, field writes; both backends", "[expr][interp][structs]") {
    Fixture fx;
    const std::string src =
        "struct P { vec2 at; float w; };\n"
        "struct Seg { P a; P b; int id; };\n"
        "Seg make(float t) { return Seg(P(vec2(t, 1.0), 2.0), P(vec2(3.0, t), 4.0), 5); }\n"
        "void bump(inout P p, float by) { p.at.y += by; p.w *= by; }\n"
        "Seg s = make(float(x));\n"
        "Seg c = s;\n"
        "c.b = P(vec2(-1.0), float(y));\n"     // a whole nested field
        "c.a.at.x = 10.0;\n"                   // one component three levels down
        "bump(c.a, 2.0);\n"                    // a nested field as an inout argument
        "P q = (x > 2 ? s : c).b;\n"           // a field of a ?: of structs
        "out = vec4(s.a.at.x + s.b.at.y * 10.0, c.a.at.x + c.a.at.y * 10.0 + c.a.w * 100.0,\n"
        "           c.b.w + float(c.id) * 10.0, q.w + make(7.0).b.at.y * 10.0);\n";
    const auto out = fx.run(src, Box2i{0, 0, 6, 3});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 6; ++x) {
            INFO(x << ", " << y);
            const float t = float(x);
            CHECK(out.at(0, x, y) == t + t * 10.0f);
            CHECK(out.at(1, x, y) == 10.0f + 3.0f * 10.0f + 4.0f * 100.0f);
            CHECK(out.at(2, x, y) == float(y) + 50.0f);
            CHECK(out.at(3, x, y) == (x > 2 ? 4.0f : float(y)) + 70.0f);
        }
}

TEST_CASE("Structs: arrays of structs (lists, computed indices, field writes, out arguments, array parameters); both backends", "[expr][interp][structs]") {
    Fixture fx;
    const std::string src =
        "struct P { vec2 at; float w; };\n"
        "struct Seg { P a; int id; };\n"
        "float total(Seg s[3]) { float t = 0.0; for (int i = 0; i < s.length; ++i) t += s[i].a.w * float(s[i].id); return t; }\n"
        "void grow(out P p, float by) { p = P(vec2(by), by * 2.0); }\n"
        "Seg segs[3] = {Seg(P(vec2(1.0, 2.0), 3.0), 1), Seg(P(vec2(4.0), 5.0), 2), Seg(P(vec2(float(x)), 6.0), 3)};\n"
        "P ps[4];\n"                               // zeros
        "for (int i = 0; i < ps.length; ++i) ps[i] = P(vec2(float(i), float(y)), float(i * i));\n"
        "int k = x % 3;\n"
        "segs[k].a.w += 10.0;\n"                   // a field of a computed element
        "segs[k].a.at.y = 100.0;\n"                // one component two fields down
        "grow(ps[k + 1], float(x));\n"             // an element as an out argument
        "Seg s0 = segs[k];\n"                      // a copy of an element
        "segs[0] = segs[2];\n"
        "out = vec4(total(segs), s0.a.at.y + s0.a.w * 10.0, ps[(k + 1) % 4].w + ps[3].at.y * 10.0, segs[0].a.at.x + float(segs[0].id) * 10.0);\n";
    const auto out = fx.run(src, Box2i{0, 0, 7, 3});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 7; ++x) {
            INFO(x << ", " << y);
            float w[3] = {3.0f, 5.0f, 6.0f};
            float aty[3] = {2.0f, 4.0f, float(x)};
            float atx[3] = {1.0f, 4.0f, float(x)};
            int id[3] = {1, 2, 3};
            float pw[4] = {0.0f, 1.0f, 4.0f, 9.0f};
            float pty[4] = {float(y), float(y), float(y), float(y)};
            const int k = x % 3;
            w[k] += 10.0f;
            aty[k] = 100.0f;
            pw[k + 1] = float(x) * 2.0f;
            pty[k + 1] = float(x);
            const float s0 = aty[k] + w[k] * 10.0f;
            w[0] = w[2], aty[0] = aty[2], atx[0] = atx[2], id[0] = id[2];
            float t = 0.0f;
            for (int i = 0; i < 3; ++i) t += w[i] * float(id[i]);
            CHECK(out.at(0, x, y) == t);
            CHECK(out.at(1, x, y) == s0);
            CHECK(out.at(2, x, y) == pw[(k + 1) % 4] + pty[3] * 10.0f);
            CHECK(out.at(3, x, y) == atx[0] + float(id[0]) * 10.0f);
        }
}

TEST_CASE("Structs: array fields (constructors, zeros, computed and nested indices, copies, functions, ?:); both backends", "[expr][interp][structs]") {
    Fixture fx;
    const std::string src =
        "struct Poly { vec2 pts[4]; int n; };\n"
        "struct Bag { Poly polys[2]; float w[3]; };\n"
        "float area(Poly p) { float a = 0.0; for (int i = 0; i < p.n; ++i) { vec2 u = p.pts[i]; vec2 v = p.pts[(i + 1) % p.n]; a += u.x * v.y - v.x * u.y; } return a * 0.5; }\n"
        "void scale(inout Poly p, float s) { for (int i = 0; i < p.pts.length; ++i) p.pts[i] *= s; }\n"
        "float sum3(float v[3]) { return v[0] + v[1] + v[2]; }\n"
        "vec2 sq[4] = {vec2(0.0), vec2(1.0, 0.0), vec2(1.0), vec2(0.0, 1.0)};\n"
        "Poly p = Poly(sq, 4);\n"
        "Poly q;\n"                                  // zeros
        "q.n = 3;\n"
        "q.pts[1] = vec2(float(x), 0.0);\n"
        "q.pts[2].y = float(y) + 1.0;\n"
        "scale(p, 2.0);\n"
        "Bag b;\n"
        "b.polys[x % 2] = q;\n"
        "b.polys[1 - x % 2] = p;\n"
        "b.w[y % 3] = 5.0;\n"
        "b.polys[0].pts[3].x += 7.0;\n"              // two indices
        "Bag c = b;\n"                               // a copy: c changes alone
        "c.w[0] = -1.0;\n"
        "int k = x % 4;\n"
        "Poly r = x > 2 ? p : q;\n"
        "out = vec4(area(p) + area(q) * 10.0, b.polys[x % 2].pts[k].x + c.polys[0].pts[3].x * 100.0, sum3(b.w) + sum3(c.w) * 10.0,\n"
        "           float(r.n) + r.pts[k].y * 10.0 + float(b.polys.length * 100 + b.polys[0].pts.length * 1000));\n";
    const auto out = fx.run(src, Box2i{0, 0, 6, 4});  // run() checks the JIT gives the same bits
    struct V2 { float x = 0, y = 0; };
    struct Poly { V2 pts[4]; int n = 0; };
    auto area = [](const Poly& p) {
        float a = 0.0f;
        for (int i = 0; i < p.n; ++i) {
            const V2 u = p.pts[i], v = p.pts[(i + 1) % p.n];
            a += u.x * v.y - v.x * u.y;
        }
        return a * 0.5f;
    };
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 6; ++x) {
            INFO(x << ", " << y);
            Poly p{{{0, 0}, {1, 0}, {1, 1}, {0, 1}}, 4};
            Poly q;
            q.n = 3;
            q.pts[1] = {float(x), 0.0f};
            q.pts[2].y = float(y) + 1.0f;
            for (V2& v : p.pts) v.x *= 2.0f, v.y *= 2.0f;
            Poly polys[2];
            float w[3] = {0, 0, 0};
            polys[x % 2] = q;
            polys[1 - x % 2] = p;
            w[y % 3] = 5.0f;
            polys[0].pts[3].x += 7.0f;
            float cw[3] = {-1.0f, w[1], w[2]};
            const int k = x % 4;
            const Poly& r = x > 2 ? p : q;
            CHECK(out.at(0, x, y) == area(p) + area(q) * 10.0f);
            CHECK(out.at(1, x, y) == polys[x % 2].pts[k].x + polys[0].pts[3].x * 100.0f);
            CHECK(out.at(2, x, y) == (w[0] + w[1] + w[2]) + (cw[0] + cw[1] + cw[2]) * 10.0f);
            CHECK(out.at(3, x, y) == float(r.n) + r.pts[k].y * 10.0f + 4200.0f);
        }
}

TEST_CASE("Structs: long array fields are zeroed and copied by loops (declarations, copies, elements, out and in parameters); both backends", "[expr][interp][structs]") {
    Fixture fx;
    const std::string src =
        "struct Hist { float bins[100]; int total; };\n"
        "void put(out Hist o, float v) { o.bins[3] = v; o.total = 2; }\n"
        "float sumBins(Hist h) { float s = 0.0; for (int i = 0; i < h.bins.length; ++i) s += h.bins[i]; return s; }\n"
        "Hist h;\n"
        "for (int i = 0; i < 10; ++i) h.bins[(x + i * 7) % 100] += 1.0;\n"
        "Hist g = h;\n"
        "g.bins[x % 100] = 50.0;\n"
        "Hist hs[3];\n"
        "hs[y % 3] = g;\n"
        "put(hs[0], 9.0);\n"
        "out = vec4(h.bins[x % 100] + g.bins[(x + 7) % 100] * 10.0 + hs[y % 3].bins[x % 100] + hs[(y + 1) % 3].bins[x % 100] * 1000.0,\n"
        "           hs[0].bins[3] + float(hs[0].total) + hs[0].bins[x % 100] * 100.0, sumBins(g), sumBins(hs[1]));\n";
    const auto out = fx.run(src, Box2i{0, 0, 8, 4});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 8; ++x) {
            INFO(x << ", " << y);
            float h[100] = {}, g[100], hs[3][100] = {};
            for (int i = 0; i < 10; ++i) h[(x + i * 7) % 100] += 1.0f;
            std::copy(h, h + 100, g);
            g[x % 100] = 50.0f;
            std::copy(g, g + 100, hs[y % 3]);
            std::fill(hs[0], hs[0] + 100, 0.0f);
            hs[0][3] = 9.0f;
            auto sum = [](const float* v) { float s = 0.0f; for (int i = 0; i < 100; ++i) s += v[i]; return s; };
            CHECK(out.at(0, x, y) == h[x % 100] + g[(x + 7) % 100] * 10.0f + hs[y % 3][x % 100] + hs[(y + 1) % 3][x % 100] * 1000.0f);
            CHECK(out.at(1, x, y) == hs[0][3] + 2.0f + hs[0][x % 100] * 100.0f);
            CHECK(out.at(2, x, y) == sum(g));
            CHECK(out.at(3, x, y) == sum(hs[1]));
        }
}

TEST_CASE("Local arrays: long arrays are zero-filled by a loop; the memory per pixel is capped; both backends", "[expr][interp][arrays]") {
    Fixture fx;
    // A histogram of 1000 bins, filled afresh at every pixel (and in every loop iteration).
    const std::string src = "float total = 0.0;\n"
                            "for (int r = 0; r < 2; ++r) {\n"
                            "    float h[1000];\n"
                            "    for (int i = 0; i <= x; ++i) h[(i * 37 + y) % h.length] += 1.0;\n"
                            "    h[999] += float(r);\n"
                            "    for (int i = 0; i < h.length; ++i) total += h[i] * float(i);\n"
                            "}\n"
                            "out = vec4(total);";
    const auto out = fx.run(src, Box2i{0, 0, 5, 3});  // run() checks the JIT gives the same bits
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 5; ++x) {
            float total = 0.0f;
            for (int r = 0; r < 2; ++r) {
                std::vector<float> h(1000, 0.0f);
                for (int i = 0; i <= x; ++i) h[static_cast<std::size_t>((i * 37 + y) % 1000)] += 1.0f;
                h[999] += float(r);
                for (int i = 0; i < 1000; ++i) total += h[static_cast<std::size_t>(i)] * float(i);
            }
            CHECK(out.at(0, x, y) == total);
        }
    const HostInterface host{.inputs = {"A"}, .uniforms = {}};
    CHECK(compile("vec4 v[16384]; out = v[x];", host, {.jit = false}).diagnostics.errorCount() == 0);  // 256 KB
    const CompileResult big = compile("vec4 v[16384];\nfloat w[10]; out = v[x] + w[y];", host, {.jit = false});
    REQUIRE(big.diagnostics.errorCount() == 1);
    CHECK(big.diagnostics[0].message == "local arrays need 257 KB per pixel (every call of a function holding one has its own); at most 256 KB");
    CHECK(big.diagnostics[0].line == 1);
}

TEST_CASE("Lowering: a loop whose condition uses && inside another loop (phi cycles), both backends", "[expr][interp]") {
    // Lowering used to assert ("use of a dropped value"): a phi removed as trivial was still
    // returned as the variable's value when a cycle of phis through the loops collapsed.
    Fixture fx;
    const auto out = fx.run("float a = float(x);\n"
                            "for (int i = 1; i < 5; ++i) { while (a > 0.5 && a < 9.0) { a = a - 0.1; } }\n"
                            "for (int i = 1; i < 3; ++i) for (int j = i; j > 0 && a > 0.0; --j) a -= 0.25;\n"
                            "out = vec4(a);",
                            Box2i{0, 0, 6, 2});
    for (int x = 0; x < 6; ++x) {
        float a = float(x);
        for (int i = 1; i < 5; ++i)
            while (a > 0.5f && a < 9.0f) a = a - 0.1f;
        for (int i = 1; i < 3; ++i)
            for (int j = i; j > 0 && a > 0.0f; --j) a -= 0.25f;
        CHECK(out.at(0, x, 0) == a);
    }
}

TEST_CASE("Local arrays: reads at offsets from a table stay proven (ROIs and windows)", "[expr][interp][arrays]") {
    // An element's range is the union of what is stored into the array: offsets -2..2 here.
    const std::string src = "int dx[5] = {-2, -1, 0, 1, 2};\n"
                            "vec4 s = vec4(0.0);\n"
                            "for (int i = 0; i < dx.length; ++i) s += A(x + dx[i], y + dx[4 - i]);\n"
                            "return s / 5.0;";
    const CompileResult r = compile(src, HostInterface{.inputs = {"A"}, .uniforms = {}}, {.jit = false});
    REQUIRE(r.ok());
    bool bounded = false;
    for (const ir::SampleRef& s : r.program->function.samples) bounded = bounded || s.bounded();
    CHECK(bounded);
    Fixture fx;
    (void)fx.run(src, Box2i{-20, -12, 18, 10});  // across the ramp's edge: both backends, bit for bit
}
