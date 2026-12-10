// The DSL's own float math (own_math.h): accuracy against double libm, special values, and the
// JIT (scalar and SPMD) giving the interpreter's bits.
#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/expr/interpreter.h"
#include "tc/expr/jit.h"
#include "tc/expr/own_math.h"
#include "tc/image/image_buffer.h"
#include "tc/image/tile_view.h"

using namespace tc::expr;

namespace {
// Distance in units in the last place (same sign; huge across signs).
std::int64_t ulps(float a, float b) {
    if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b) ? 0 : 1 << 30;
    auto key = [](float v) {
        const std::int32_t i = std::bit_cast<std::int32_t>(v);
        return i < 0 ? std::int64_t(std::numeric_limits<std::int32_t>::min()) - i : std::int64_t(i);
    };
    const std::int64_t d = key(a) - key(b);
    return d < 0 ? -d : d;
}
float randomFloat(std::mt19937& rng, float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); }
// Any float bit pattern (NaNs, infinities, subnormals included).
float anyBits(std::mt19937& rng) { return std::bit_cast<float>(static_cast<std::uint32_t>(rng())); }
// A float of a random magnitude 2^[lo, hi], either sign.
float anyScale(std::mt19937& rng, int lo, int hi, bool negative = true) {
    const float m = randomFloat(rng, 1.0f, 2.0f);
    const int e = std::uniform_int_distribution<int>(lo, hi)(rng);
    const float v = std::ldexp(m, e);
    return negative && (rng() & 1) ? -v : v;
}

struct Stats {
    std::int64_t worst = 0;
    long long off = 0, n = 0;
    void add(float got, float want) {
        const std::int64_t u = ulps(got, want);
        worst = std::max(worst, u);
        off += u != 0;
        ++n;
    }
};
}  // namespace

TEST_CASE("Own math: within one float ulp of double libm", "[expr][math]") {
    std::mt19937 rng(1234);
    Stats sinS, cosS, tanS, expS, logS, powS, atanS;
    for (int i = 0; i < 400000; ++i) {
        const float x = i % 2 ? randomFloat(rng, -50.0f, 50.0f) : anyScale(rng, -30, 20);
        sinS.add(ownSinF(x), float(std::sin(double(x))));
        cosS.add(ownCosF(x), float(std::cos(double(x))));
        // tan near its poles: the double reference rounds there too; compare away from them
        const double tr = std::tan(double(x));
        if (std::fabs(tr) < 1e6) tanS.add(ownTanF(x), float(tr));
        const float e = randomFloat(rng, -110.0f, 95.0f);
        expS.add(ownExpF(e), float(std::exp(double(e))));
        const float l = std::fabs(anyScale(rng, -149, 127));
        logS.add(ownLogF(l), float(std::log(double(l))));
        const float px = i % 3 == 0 ? std::fabs(anyScale(rng, -20, 20)) : randomFloat(rng, 0.0f, 4.0f);
        const float py = i % 5 == 0 ? std::round(randomFloat(rng, -30.0f, 30.0f)) : randomFloat(rng, -12.0f, 12.0f);
        powS.add(ownPowF(px, py), float(std::pow(double(px), double(py))));
        const float ay = anyScale(rng, -40, 40), ax = anyScale(rng, -40, 40);
        atanS.add(ownAtan2F(ay, ax), float(std::atan2(double(ay), double(ax))));
    }
    INFO("sin " << sinS.worst << " / " << sinS.off << ", cos " << cosS.worst << " / " << cosS.off << ", tan " << tanS.worst << " / " << tanS.off
                << ", exp " << expS.worst << " / " << expS.off << ", log " << logS.worst << " / " << logS.off << ", pow " << powS.worst
                << " / " << powS.off << ", atan2 " << atanS.worst << " / " << atanS.off << " (worst ulps / values off, of 400000)");
    CHECK(sinS.worst <= 1);
    CHECK(cosS.worst <= 1);
    CHECK(tanS.worst <= 1);
    CHECK(expS.worst <= 1);
    CHECK(logS.worst <= 1);
    CHECK(powS.worst <= 1);
    CHECK(atanS.worst <= 1);
    // Nearly always the correctly rounded value.
    CHECK(sinS.off + cosS.off + expS.off + logS.off + powS.off + atanS.off < 60);
    // Huge arguments: approximate, but in range and deterministic.
    for (int i = 0; i < 10000; ++i) {
        const float x = anyScale(rng, 21, 127);
        CHECK(std::fabs(ownSinF(x)) <= 1.0f);
        CHECK(std::fabs(ownCosF(x)) <= 1.0f);
    }
}

TEST_CASE("Own math: special values as C's", "[expr][math]") {
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float vals[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 2.0f, -2.0f, 3.0f, -3.0f, 1.5f, -1.5f, inf, -inf, nan,
                          1e-45f, -1e-45f, 3.4e38f, -3.4e38f, 1e-30f, 88.8f, -104.0f, 1e7f, -1e7f};
    auto same = [](float a, float b) {
        if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
        return ulps(a, b) <= 1 && std::signbit(a) == std::signbit(b);
    };
    for (float x : vals) {
        INFO("x " << x);
        if (std::fabs(x) < 1e6f || !std::isfinite(x)) {
            CHECK(same(ownSinF(x), std::sin(x)));
            CHECK(same(ownCosF(x), std::cos(x)));
            CHECK(same(ownTanF(x), std::tan(x)));
        }
        CHECK(same(ownExpF(x), std::exp(x)));
        CHECK(same(ownLogF(x), std::log(x)));
        for (float y : vals) {
            INFO("y " << y);
            CHECK(same(ownPowF(x, y), std::pow(x, y)));
            CHECK(same(ownAtan2F(x, y), std::atan2(x, y)));
        }
    }
    // A NaN argument comes back as it is (its payload kept).
    const float payload = std::bit_cast<float>(0x7fc12345u);
    CHECK(std::bit_cast<std::uint32_t>(ownSinF(payload)) == 0x7fc12345u);
    CHECK(std::bit_cast<std::uint32_t>(ownPowF(payload, 2.0f)) == 0x7fc12345u);
    CHECK(std::bit_cast<std::uint32_t>(ownAtan2F(1.0f, payload)) == 0x7fc12345u);
}

namespace {
// Distance from a long double reference in units of the double's last place.
double ulpsD(double got, long double want) {
    const double w = static_cast<double>(want);
    if (std::isnan(got) || std::isnan(w)) return std::isnan(got) && std::isnan(w) ? 0.0 : 1e9;
    if (std::isinf(got) || std::isinf(w)) return got == w ? 0.0 : 1e9;
    const long double ulp = static_cast<long double>(std::nextafter(std::fabs(w), std::numeric_limits<double>::infinity())) - std::fabs(w);
    return static_cast<double>(std::fabs(static_cast<long double>(got) - want) / ulp);
}
double anyScaleD(std::mt19937_64& rng, int lo, int hi) {
    const double m = std::uniform_real_distribution<double>(1.0, 2.0)(rng);
    const double v = std::ldexp(m, std::uniform_int_distribution<int>(lo, hi)(rng));
    return rng() & 1 ? -v : v;
}
}  // namespace

TEST_CASE("Own math: doubles within one ulp", "[expr][math]") {
    if (std::numeric_limits<long double>::digits <= 53) SKIP("no wider long double for a reference");
    std::mt19937_64 rng(77);
    auto uni = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
    double worst[7] = {};
    for (int i = 0; i < 300000; ++i) {
        const double x = i % 2 ? uni(-50.0, 50.0) : anyScaleD(rng, -30, 20);
        const long double t = tanl(x);
        worst[0] = std::max(worst[0], ulpsD(ownSinD(x), sinl(x)));
        worst[1] = std::max(worst[1], ulpsD(ownCosD(x), cosl(x)));
        if (fabsl(t) < 1e8L) worst[2] = std::max(worst[2], ulpsD(ownTanD(x), t));
        const double e = uni(-745.0, 709.7);
        worst[3] = std::max(worst[3], ulpsD(ownExpD(e), expl(e)));
        const double l = i % 4 ? std::fabs(anyScaleD(rng, -1074, 1023)) : 1.0 + uni(-0.01, 0.01);
        worst[4] = std::max(worst[4], ulpsD(ownLogD(l), logl(l)));
        double px = i % 3 == 0 ? std::fabs(anyScaleD(rng, -20, 20)) : uni(0.0, 4.0);
        double py = i % 5 == 0 ? std::round(uni(-60.0, 60.0)) : uni(-40.0, 40.0);
        if (i % 7 == 0) px = 1.0 + uni(-1e-6, 1e-6), py = uni(-1e6, 1e6);
        const long double pw = powl(px, py);
        if (fabsl(pw) < 1e300L && fabsl(pw) > 1e-300L) worst[5] = std::max(worst[5], ulpsD(ownPowD(px, py), pw));
        const double ay = anyScaleD(rng, -40, 40), ax = anyScaleD(rng, -40, 40);
        worst[6] = std::max(worst[6], ulpsD(ownAtan2D(ay, ax), atan2l(ay, ax)));
    }
    INFO("sin " << worst[0] << " cos " << worst[1] << " tan " << worst[2] << " exp " << worst[3] << " log " << worst[4] << " pow " << worst[5]
                << " atan2 " << worst[6] << " (worst ulps)");
    for (double w : worst) CHECK(w < 1.0);
    // Huge arguments: approximate, but in range.
    for (int i = 0; i < 10000; ++i) {
        const double x = anyScaleD(rng, 21, 1023);
        CHECK(std::fabs(ownSinD(x)) <= 1.0);
        CHECK(std::fabs(ownCosD(x)) <= 1.0);
    }
}

TEST_CASE("Own math: double special values as C's", "[expr][math]") {
    const double inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    const double vals[] = {0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0, -3.0, 1.5, -1.5, inf, -inf, nan, 5e-324, -5e-324, 1.7e308, -1.7e308,
                           1e-300, 709.7, -745.0, 1e15, -1e15, 2.2250738585072014e-308, 9007199254740993.0};
    auto same = [](double a, double b) {
        if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
        if (std::signbit(a) != std::signbit(b)) return false;
        if (a == b) return true;
        return std::nextafter(a, b) == b;  // within one ulp
    };
    for (double x : vals) {
        INFO("x " << x);
        if (std::fabs(x) < 1e6 || !std::isfinite(x)) {
            CHECK(same(ownSinD(x), std::sin(x)));
            CHECK(same(ownCosD(x), std::cos(x)));
            CHECK(same(ownTanD(x), std::tan(x)));
        }
        CHECK(same(ownExpD(x), std::exp(x)));
        CHECK(same(ownLogD(x), std::log(x)));
        for (double y : vals) {
            INFO("y " << y);
            CHECK(same(ownPowD(x, y), std::pow(x, y)));
            CHECK(same(ownAtan2D(x, y), std::atan2(x, y)));
        }
    }
    const double payload = std::bit_cast<double>(0x7ff8000000012345ull);
    CHECK(std::bit_cast<std::uint64_t>(ownSinD(payload)) == 0x7ff8000000012345ull);
    CHECK(std::bit_cast<std::uint64_t>(ownPowD(payload, 2.0)) == 0x7ff8000000012345ull);
    CHECK(std::bit_cast<std::uint64_t>(ownAtan2D(1.0, payload)) == 0x7ff8000000012345ull);
}

#if defined(TC_HAS_JIT)
TEST_CASE("Own math: the JIT (scalar and 8 lanes) gives the interpreter's bits", "[expr][math][jit]") {
    struct Restore {
        SpmdMode m = jitSpmd();
        ~Restore() { jitSetSpmd(m); }
    } restore;
    const tc::core::Box2i box{0, 0, 251, 61};  // not a multiple of 8: partial chunks
    auto buf = std::make_shared<tc::image::ImageBuffer>(box, tc::image::rgbaChannels());
    std::mt19937 rng(99);
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float specials[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -2.0f, 3.0f, inf, -inf, nan, std::bit_cast<float>(0x7fc12345u),
                              1e-45f, 3.4e38f, -1.5f, 88.7f, -103.9f, 1e7f, 1.5707964f};
    const char* scripts[] = {
        "input A; vec4 a = A(x, y); out = vec4(sin(a.r), cos(a.g), tan(a.b), exp(a.a));",
        "input A; vec4 a = A(x, y); out = vec4(log(a.r), pow(a.g, a.b), atan2(a.a, a.r), pow(abs(a.r), a.g));",
        "input A; vec4 a = A(x, y); vec3 v = sin(a.rgb) * cos(a.gba); out = vec4(v, exp(log(abs(a.a)) * 0.5));",
        // inside a varying branch (the masked body) and a loop
        "input A; vec4 a = A(x, y); float s = 0.0; if (a.r > 0.0) s = pow(a.r, a.g); else s = atan2(a.b, a.r);\n"
        "for (int i = 0; i < 3; ++i) s += sin(s * float(i) + a.a); out = vec4(s, tan(a.g), a.b, 1.0);",
    };
    // Doubles: one function per script, its result's 53 bits as three floats (hi, mid, lo); the
    // arguments get full mantissas from the input's floats. One in a varying branch (masked body).
    std::vector<std::string> all(std::begin(scripts), std::end(scripts));
    const char* dfns[] = {"sin(u)", "cos(u)", "tan(u)", "exp(u)", "log(u)", "pow(u, w)", "atan2(u, w)", "pow(abs(u), w * 0.25)",
                          "a.r > 0.0 ? atan2(w, u) : exp(w * 0.01)"};
    for (const char* f : dfns)
        all.push_back(std::string("input A; vec4 a = A(x, y); double u = double(a.r) * 1.2345678901234567 + double(a.g) * 1e-9;\n"
                                  "double w = double(a.b) + double(a.a) * 3e-10; double v = ") +
                      f + ";\nfloat h = float(v); float m = float(v - double(h)); out = vec4(h, m, float((v - double(h)) - double(m)), 1.0);");
    for (int round = 0; round < 6; ++round) {
        for (int c = 0; c < 4; ++c)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x) {
                    const int k = static_cast<int>(rng() % 10);
                    float v = k == 0   ? specials[rng() % (sizeof(specials) / sizeof(float))]
                              : k == 1 ? anyBits(rng)
                              : k < 5  ? anyScale(rng, -30, 30)
                                       : randomFloat(rng, -8.0f, 8.0f);
                    buf->at(c, x, y) = v;
                }
        std::vector<tc::image::TileView> views{tc::image::TileView(box, tc::image::rgbaChannels(), {buf, buf, buf, buf})};
        const std::vector<int> frames{1};
        const InputFrames in{views, frames};
        ExecContext ctx;
        ctx.frame = 1;
        ctx.width = box.width();
        ctx.height = box.height();
        ctx.inputs = std::span<const InputFrames>(&in, 1);
        for (const std::string& script : all) {
            INFO(script);
            std::vector<tc::image::ImageBuffer> results;
            for (int run = 0; run < 3; ++run) {  // interpreter, JIT scalar, JIT 8 lanes
                jitSetSpmd(run == 2 ? SpmdMode::Always : SpmdMode::Off);
                const CompileResult r = compile(script, HostInterface{});
                REQUIRE(r.ok());
                results.emplace_back(box, tc::image::rgbaChannels());
                execute(*r.program, ctx, box, results.back(), run == 0 ? Backend::Interpreter : Backend::Jit);
            }
            int differ = 0;
            for (int c = 0; c < 4; ++c)
                for (int y = box.y1; y < box.y2; ++y)
                    for (int x = box.x1; x < box.x2; ++x)
                        for (int run = 1; run < 3; ++run) {
                            const float a = results[0].at(c, x, y), v = results[std::size_t(run)].at(c, x, y);
                            // Two NaNs meeting in + or *: which survives depends on the operand
                            // order, which LLVM may swap (the language leaves NaN payloads open).
                            if (std::isnan(a) && std::isnan(v)) continue;
                            if (std::memcmp(&a, &v, sizeof(float)) != 0 && differ < 5)
                                WARN("run " << run << " c " << c << " (" << x << ", " << y << "): " << a << " vs " << v << " in " << buf->at(0, x, y)
                                            << " " << buf->at(1, x, y) << " " << buf->at(2, x, y) << " " << buf->at(3, x, y));
                            differ += std::memcmp(&a, &v, sizeof(float)) != 0;
                        }
            CHECK(differ == 0);
        }
        // The first script against the C++ functions themselves.
        jitSetSpmd(SpmdMode::Always);
        const CompileResult r = compile(scripts[0], HostInterface{});
        tc::image::ImageBuffer out(box, tc::image::rgbaChannels());
        execute(*r.program, ctx, box, out, Backend::Jit);
        int differ = 0;
        for (int y = box.y1; y < box.y2; ++y)
            for (int x = box.x1; x < box.x2; ++x) {
                const float want[4] = {ownSinF(buf->at(0, x, y)), ownCosF(buf->at(1, x, y)), ownTanF(buf->at(2, x, y)), ownExpF(buf->at(3, x, y))};
                for (int c = 0; c < 4; ++c) {
                    const float got = out.at(c, x, y);
                    differ += std::memcmp(&got, &want[c], sizeof(float)) != 0;
                }
            }
        CHECK(differ == 0);
    }
}
#endif
