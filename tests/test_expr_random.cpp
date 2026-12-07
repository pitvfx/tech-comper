#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <chrono>
#include <map>
#include <cmath>
#include <cstring>
#include <string>

#include "tc/expr/compile.h"
#include "tc/expr/noise.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using namespace tc::expr;
using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

std::string firstError(const std::string& src) {
    const CompileResult r = compile(src, {}, {.jit = false});
    for (const Diagnostic& d : r.diagnostics.items())
        if (d.severity == Diagnostic::Severity::Error) return d.message;
    return {};
}

// The script on both backends over `box` at `frame`; the interpreter's pixels (REQUIREs the JIT's
// are the same bits).
tc::image::ImageBuffer render(const std::string& src, Box2i box, double frame = 7.0) {
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(box);
    e.setClampAlpha(false);
    const auto& d = e.setSource(src);
    INFO(formatDiagnostics(src, d));
    REQUIRE_FALSE(d.hasErrors());
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    e.setBackend(Backend::Interpreter);
    auto a = ev.readRegion(&e, RenderContext{frame}, box);
    if (kJitAvailable) {
        tc::render::TileCache cache2(256ull << 20);
        tc::render::Evaluator ev2(cache2);
        e.setBackend(Backend::Jit);
        const auto b = ev2.readRegion(&e, RenderContext{frame}, box);
        for (int c = 0; c < 4; ++c)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x) {
                    const float u = a.at(c, x, y), v = b.at(c, x, y);
                    if (std::memcmp(&u, &v, sizeof u) != 0) FAIL("JIT differs at " << x << "," << y << " channel " << c << ": " << u << " vs " << v);
                }
    }
    return a;
}

}  // namespace

TEST_CASE("random() is the same everywhere and uniform in 0..1 for every argument kind", "[expr][random]") {
    constexpr Box2i box{-20, -10, 236, 118};
    const auto img = render(R"(
param int seed = 3;
out = vec4(random(x, y), random(x, y, frame, seed), random(float(x) * 0.5, double(y)), random(x));
)", box);
    double sum = 0.0;
    int n = 0, same = 0;
    for (int y = box.y1; y < box.y2; ++y)
        for (int x = box.x1; x < box.x2; ++x) {
            for (int c = 0; c < 4; ++c) {
                const float v = img.at(c, x, y);
                REQUIRE(v >= 0.0f);
                REQUIRE(v < 1.0f);
            }
            sum += img.at(0, x, y);
            ++n;
            same += img.at(0, x, y) == img.at(1, x, y) ? 1 : 0;
        }
    CHECK(std::fabs(sum / n - 0.5) < 0.01);
    CHECK(same < 5);  // other arguments, other values
    // The definition, spelled out: hashMix per word from kHashSeed, top 24 bits.
    const std::uint32_t h = hashMix(hashMix(kHashSeed, std::uint32_t(5)), std::uint32_t(-3));
    CHECK(img.at(0, 5, -3) == hashToUnit(h));
    const auto bits = std::bit_cast<std::uint64_t>(double(9));
    const std::uint32_t h2 = hashMix(hashMix(hashMix(kHashSeed, std::bit_cast<std::uint32_t>(2.5f)), std::uint32_t(bits)), std::uint32_t(bits >> 32));
    CHECK(img.at(2, 5, 9) == hashToUnit(h2));
    // Pinned: a change to the hash would change every saved comp's grain.
    CHECK(hashMix(hashMix(kHashSeed, 1u), 2u) == 1833388140u);
}

TEST_CASE("noise() and fbm() in 1 to 3 dimensions and float or double stay within -1..1 and are smooth", "[expr][random]") {
    constexpr Box2i box{0, 0, 200, 120};
    const auto img = render(R"(
vec2 p = vec2(float(x), float(y)) * 0.0731;
out.r = noise(p);
out.g = noise(vec3(p, float(frame) * 0.37), 11);
out.b = float(fbm(dvec2(double(x), double(y)) * 0.031, 5));
out.a = noise(float(x) * 0.093 + float(y) * 0.011);
out.depth.Z = noise(vec2(float(x), float(y)));        // on the lattice: 0
out.motion.u = fbm(vec3(float(x), float(y), 2.5) * 0.05, 4, 2);
)", box);
    float lo = 0.0f, hi = 0.0f;
    for (int y = box.y1; y < box.y2; ++y)
        for (int x = box.x1; x < box.x2; ++x) {
            for (int c : {0, 1, 2, 3, 5}) {
                lo = std::min(lo, img.at(c, x, y));
                hi = std::max(hi, img.at(c, x, y));
            }
            CHECK(img.at(4, x, y) == 0.0f);
            // Smooth: neighbours a small step apart differ a little.
            if (x > 0) REQUIRE(std::fabs(img.at(0, x, y) - img.at(0, x - 1, y)) < 0.25f);
        }
    CHECK(lo >= -1.05f);
    CHECK(hi <= 1.05f);
    CHECK(lo < -0.6f);  // and it uses the range
    CHECK(hi > 0.6f);
    // The node's values are noiseF / noiseD.
    const float p[2] = {17.0f * 0.0731f, 9.0f * 0.0731f};
    CHECK(img.at(0, 17, 9) == noiseF(p, 2, 0, 0));
}

TEST_CASE("noise() and fbm() inline in the JIT give noiseF / noiseD's bits, odd positions and knob octaves too", "[expr][random]") {
    // The JIT emits noise.cpp's operations (2026-11-29); every channel is compared bit for bit.
    const Box2i box{-40, -6, 160, 10};
    const char* positions =
        "float big = float(x) * 3.0e8;\n"
        "float odd = x == 3 ? sqrt(-1.0) : x == 4 ? 1.0 / 0.0 : x == 5 ? -1.0 / 0.0 : x == 6 ? 2147483520.0 : x == 7 ? -2147483648.0 : float(x) * 0.37 + 0.5;\n"
        "double dodd = x == 3 ? double(sqrt(-1.0)) : x == 6 ? 2147483647.0d : x == 7 ? -2147483649.0d : double(x) * 0.37d;\n";
    for (const std::string body : {
             "out = vec4(noise(odd), noise(vec2(odd, float(y) * 0.29)), noise(vec3(float(x) * 0.13, odd, float(y) * 0.71), -5), noise(big));",
             "out = vec4(float(noise(dodd)), float(noise(dvec2(dodd, double(y) * 0.29d), 9)), float(noise(dvec3(double(x) * 0.13d, dodd, double(y)))), float(fbm(dodd, 3)));",
             "out = vec4(fbm(vec2(odd, float(y) * 0.1), 16), fbm(vec3(float(x), float(y), odd) * 0.07, 20, 3), fbm(odd, 1), float(fbm(dvec3(dodd, 0.5d, double(y)), 2)));",
             "out = vec4(fbm(vec2(odd, float(y) * 0.1), oct), fbm(vec3(float(x), float(y), odd) * 0.07, oct, 3), fbm(odd, oct), float(fbm(dvec2(dodd, double(y)), oct)));"}) {
        for (const int oct : {0, -2, 3, 40}) {
            INFO(body << " oct " << oct);
            const std::string src = std::string("param int oct = ") + std::to_string(oct) + ";\n" + positions + body;
            (void)render(src, box);
            if (body.find("oct)") == std::string::npos && body.find("oct,") == std::string::npos) break;  // no knob: once
        }
    }
}

TEST_CASE("random and noise messages", "[expr][random]") {
    CHECK(firstError("float r = random();").find("'random' takes 1 to 4 numbers") == 0);
    CHECK(firstError("float r = random(1, 2, 3, 4, 5);").find("'random' takes 1 to 4 numbers") == 0);
    CHECK(firstError("float r = random(vec2(1.0));") == "'random' hashes numbers (int, float or double), found a vec2");
    CHECK(firstError("float r = random(true);") == "'random' hashes numbers (int, float or double), found a bool");
    CHECK(firstError("float n = noise(vec4(1.0));").find("'noise' needs a position: a float, vec2 or vec3") == 0);
    CHECK(firstError("float n = noise(vec2(1.0), 1.5);") == "the seed of 'noise' must be an int, found a float");
    CHECK(firstError("float n = fbm(vec2(1.0));").find("'fbm' takes a position, the octaves") == 0);
    CHECK(firstError("float n = fbm(vec2(1.0), 2.0);") == "the octaves of 'fbm' must be an int, found a float");
    CHECK(firstError("double n = noise(dvec3(1.0)); float m = noise(1); float r = random(0.5);").empty());
}

TEST_CASE("random and noise cost at 1080p", "[!benchmark][expr][random]") {
    constexpr Box2i hd{0, 0, 1920, 1080};
    tc::graph::Graph g;
    auto make = [&](const char* src) -> Expression& {
        auto& e = g.create<Expression>();
        e.setFormat(hd);
        REQUIRE(e.setSource(src).empty());
        return e;
    };
    auto& r = make("param float k = 1.0;\nout = vec4(random(x, y, frame) * k);");
    auto& n = make("param float k = 1.0;\nout = vec4(noise(vec2(float(x), float(y)) * 0.01 * k));");
    auto& f = make("param float k = 1.0;\nout = vec4(fbm(vec3(float(x), float(y), float(frame)) * 0.01 * k, 5));");
    auto& n3 = make("param float k = 1.0;\nout = vec4(noise(vec3(float(x), float(y), float(frame)) * 0.01 * k));");
    double v = 1.0;
    for (const int threads : {0, 1}) {
        tc::render::TileCache cache(1ull << 30);
        tc::render::Evaluator ev(cache, tc::render::EvaluatorOptions{threads});
        const std::string label = threads == 0 ? "" : ", 1 thread";
        for (auto [name, e] : {std::pair<const char*, Expression*>{"random(x, y, frame)", &r}, {"noise(vec2)", &n}, {"noise(vec3)", &n3}, {"fbm(vec3, 5)", &f}}) {
            BENCHMARK(name + label) {
                e->setParam("k", {v += 1e-6});
                return ev.readRegion(e, RenderContext{1.0}, hd).at(0, 10, 10);
            };
        }
    }
}

TEST_CASE("worley() and curl(): F1 is a distance to a feature point, curl is noise's gradient turned by 90 degrees", "[expr][random]") {
    constexpr Box2i box{0, 0, 120, 80};
    // Both backends agree (render checks the bits); the curl also matches its written-out formula.
    const auto img = render(R"(
vec2 p = vec2(float(x), float(y)) * 0.0731;
float h = 0.0009765625;  // 2^-10
out.r = worley(p);
out.g = float(worley(dvec2(double(x), double(y)) * 0.05d, 3));
out.b = curl(p, 5).x;
out.a = curl(p, 5).y;
out.depth.Z = (noise(p + vec2(0.0, h), 5) - noise(p + vec2(0.0, -h), 5)) * 512.0 - curl(p, 5).x;
out.motion.u = (noise(p + vec2(h, 0.0), 5) - noise(p + vec2(-h, 0.0), 5)) * 512.0 + curl(p, 5).y;
)", box);
    float lo = 1e9f, hi = -1e9f, sum = 0.0f;
    for (int y = box.y1; y < box.y2; ++y)
        for (int x = box.x1; x < box.x2; ++x) {
            const float w = img.at(0, x, y);
            lo = std::min(lo, w);
            hi = std::max(hi, w);
            sum += w;
            CHECK(img.at(1, x, y) >= 0.0f);
            CHECK(img.at(4, x, y) == 0.0f);  // the curl's x: the same bits as the formula
            CHECK(img.at(5, x, y) == 0.0f);
        }
    const float n = float(box.width() * box.height());
    CHECK(lo >= 0.0f);
    CHECK(hi < 1.5f);      // a 3 x 3 neighbourhood reaches every nearest point of a unit cell
    CHECK(sum / n > 0.2f); // on average a fraction of a cell
    CHECK(sum / n < 0.9f);
    CHECK(hi > 0.5f);      // and it spreads over the range
}

TEST_CASE("worley() and curl() in 3D: a 27-cell F1, and the curl of a vector potential of three noises", "[expr][random]") {
    constexpr Box2i box{0, 0, 40, 30};
    // The curl's x matches its written-out formula (potential y at seed 6 and z at seed 7 are
    // the differences along z and y); the rest renders on both backends (render checks the bits).
    const auto img = render(R"(
vec3 q = vec3(float(x), float(y), 0.37) * 0.0731;
float h = 0.0009765625;  // 2^-10
out.r = worley(q, 3);
out.g = curl(q, 5).x;
out.b = curl(q, 5).y;
out.a = curl(q, 5).z;
out.depth.Z = (noise(q + vec3(0.0, h, 0.0), 7) - noise(q + vec3(0.0, -h, 0.0), 7)) * 512.0
             - (noise(q + vec3(0.0, 0.0, h), 6) - noise(q + vec3(0.0, 0.0, -h), 6)) * 512.0 - curl(q, 5).x;
)", box);
    float lo = 1e9f, hi = -1e9f, sum = 0.0f;
    for (int y = box.y1; y < box.y2; ++y)
        for (int x = box.x1; x < box.x2; ++x) {
            const float w = img.at(0, x, y);
            lo = std::min(lo, w);
            hi = std::max(hi, w);
            sum += w;
            CHECK(img.at(4, x, y) == 0.0f);
        }
    const float n = float(box.width() * box.height());
    CHECK(lo >= 0.0f);
    CHECK(hi > 0.5f);
    CHECK(sum / n > 0.2f);
    CHECK(sum / n < 1.0f);
}

TEST_CASE("worley and curl messages", "[expr][random]") {
    CHECK(firstError("float w = worley(1.0);") == "'worley' needs a 2D or 3D position: a vec2, dvec2, vec3 or dvec3, found a float");
    CHECK(firstError("float w = worley(vec4(1.0));") == "'worley' needs a 2D or 3D position: a vec2, dvec2, vec3 or dvec3, found a vec4");
    CHECK(firstError("float w = worley(vec3(1.0), 2);").empty());
    CHECK(firstError("float w = worley(vec2(1.0), 1.5);") == "the seed of 'worley' must be an int, found a float");
    CHECK(firstError("float w = worley(vec2(1.0), 1, 2);").find("'worley' takes a position") == 0);
    CHECK(firstError("dvec2 c = curl(dvec2(1.0), 2);").empty());
    CHECK(firstError("vec3 c = curl(vec3(1.0));").empty());
    CHECK(firstError("vec3 c = curl(vec2(1.0));") == "the initial value of 'c' needs a vec3, found a vec2");
    CHECK(firstError("vec2 c = curl(vec3(1.0));") == "the initial value of 'c' needs a vec2, found a vec3");
}

TEST_CASE("Local arrays: 3x3 median cost at 1080p", "[!benchmark][expr][arrays]") {
    constexpr Box2i hd{0, 0, 1920, 1080};
    tc::graph::Graph g;
    const std::string taps = "param float k = 1.0;\nfloat v[9];\n"
                             "for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) v[(j + 1) * 3 + i + 1] = random(x + i, y + j) * k;\n";
    const std::map<std::string, std::string> scripts{
        {"mean of the 9 taps", "param float k = 1.0;\nfloat s = 0.0;\n"
                               "for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) s += random(x + i, y + j) * k;\nout = vec4(s / 9.0);"},
        {"median, insertion sort", taps + "for (int i = 1; i < 9; ++i) for (int m = i; m > 0 && v[m - 1] > v[m]; --m) "
                                          "{ float t = v[m]; v[m] = v[m - 1]; v[m - 1] = t; }\nout = vec4(v[4]);"},
        {"median, fixed-count sort", taps + "for (int i = 0; i < 8; ++i) for (int m = 0; m < 8 - i; ++m) "
                                            "{ float a = v[m]; float b = v[m + 1]; v[m] = min(a, b); v[m + 1] = max(a, b); }\nout = vec4(v[4]);"},
    };
    for (const auto& [name, src] : scripts) {
        const auto t0 = std::chrono::steady_clock::now();
        auto& e = g.create<Expression>();
        e.setFormat(hd);
        REQUIRE(e.setSource(src).empty());
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        WARN(name << ": compile " << ms << " ms");
        double v = 1.0;
        for (const int threads : {0, 1}) {
            tc::render::TileCache cache(1ull << 30);
            tc::render::Evaluator ev(cache, tc::render::EvaluatorOptions{threads});
            BENCHMARK(name + (threads == 0 ? "" : ", 1 thread")) {
                e.setParam("k", {v += 1e-6});
                return ev.readRegion(&e, RenderContext{1.0}, hd).at(0, 10, 10);
            };
        }
    }
}
