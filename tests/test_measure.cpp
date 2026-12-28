// Output params (2026-12-28): `output` declares a value, a `measure { ... }` block computes it from
// every pixel of the image.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include <atomic>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/graph/measure.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#if defined(TC_HAVE_IO)
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

using namespace tc::expr;
using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

CompileResult build(const std::string& source, bool jit = false) { return compile(source, {}, {.jit = jit}); }

std::string errorsOf(const std::string& source) {
    std::string out;
    for (const auto& i : build(source).diagnostics)
        if (i.severity == Diagnostic::Severity::Error) out += i.message + "\n";
    return out;
}

// An rgba image given by a function of the pixel.
class Pixels final : public tc::graph::Node {
public:
    using Fn = std::function<void(int x, int y, double frame, float* rgba)>;
    Pixels(Box2i rod, Fn fn) : Node(0), rod_(rod), fn_(std::move(fn)) {}
    std::string_view typeName() const override { return "test.Pixels"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                float v[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                fn_(x, y, ctx.frame, v);
                for (int c = 0; c < 4; ++c) out.at(c, x, y) = v[c];
            }
    }

private:
    Box2i rod_;
    Fn fn_;
};

constexpr Box2i kBox{-37, 11, 263, 211};

// Measures `source` (one input, `p`) over the image in one call; every output's components.
std::vector<double> measureBox(const std::string& source, const Pixels::Fn& fn, Box2i box = kBox) {
    tc::graph::Graph g;
    Pixels& node = g.create<Pixels>(box, fn);
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    const CompileResult r = compile(source, {});
    INFO(formatDiagnostics(source, r.diagnostics));
    REQUIRE(r.ok());
    REQUIRE(r.program->measure);
    const Program& m = *r.program->measure;
    const std::vector<tc::image::TileView> views{ev.view(&node, RenderContext{1.0}, box)};
    const std::vector<int> frames{1};
    const InputFrames in{views, frames};
    ExecContext ctx;
    ctx.frame = 1;
    ctx.width = box.width();
    ctx.height = box.height();
    ctx.inputs = std::span<const InputFrames>(&in, 1);
    UniformValues uniforms(m.host.uniforms.size());
    for (std::size_t u = 0; u < uniforms.size(); ++u) uniforms[u].assign(std::size_t(m.host.uniforms[u].type.components()), 0.0);
    ctx.uniforms = &uniforms;
    auto run = [&](Backend b) {
        std::vector<tc::core::MeasureSlot> slots(std::size_t(r.program->measureSlots()));
        executeMeasure(m, ctx, box, slots, b);
        std::vector<double> out;
        for (const OutputInfo& o : r.program->outputParams)
            for (int c = 0; c < o.type.components(); ++c)
                out.push_back(tc::core::finish(slots[std::size_t(o.firstSlot + c)], o.type.scalar == Scalar::Int, o.type.scalar == Scalar::Float));
        return out;
    };
    const std::vector<double> ref = run(Backend::Interpreter);
#if defined(TC_HAS_JIT)
    REQUIRE(m.jit);
#endif
    if (m.jit) {
        const std::vector<double> jit = run(Backend::Jit);
        for (std::size_t i = 0; i < ref.size(); ++i)
            CHECK((std::bit_cast<std::uint64_t>(ref[i]) == std::bit_cast<std::uint64_t>(jit[i]) || (std::isnan(ref[i]) && std::isnan(jit[i]))));
    }
    return ref;
}

float hashValue(int x, int y, int salt = 0) {
    std::uint32_t h = std::uint32_t(x) * 73856093u ^ std::uint32_t(y) * 19349663u ^ std::uint32_t(salt) * 83492791u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xffff) / 40000.0f;  // [0, 1.64)
}
void hashed(int x, int y, double, float* v) {
    for (int c = 0; c < 3; ++c) v[c] = hashValue(x, y, c) - 0.3f;
}
template <class F>
void eachPixel(Box2i b, F f) {
    for (int y = b.y1; y < b.y2; ++y)
        for (int x = b.x1; x < b.x2; ++x) f(x, y);
}

}  // namespace

TEST_CASE("Measure: outputs are declared and typed", "[measure][expr]") {
    const auto r = build("input plate;\noutput int whites \"White pixels\" tooltip \"How many\";\noutput dvec3 total hidden;\n"
                         "output float peak frames 2;\n"
                         "measure { if (in.r >= 1.0) whites += 1; total += dvec3(in.rgb); peak = max(peak, in.r); }\n"
                         "out = in / float(max(whites, 1));");
    REQUIRE(r.ok());
    const auto& o = r.program->outputParams;
    REQUIRE(o.size() == 3);
    CHECK(o[0].name == "whites");
    CHECK(o[0].label == "White pixels");
    CHECK(o[0].tooltip == "How many");
    CHECK(o[0].reduction == tc::core::Reduction::Sum);
    CHECK_FALSE(o[0].hidden);
    CHECK(o[1].hidden);
    CHECK(o[1].firstSlot == 1);
    CHECK(o[2].firstSlot == 4);
    CHECK(o[2].reduction == tc::core::Reduction::Max);
    CHECK(o[2].framesConstant == 2);
    CHECK(r.program->host.uniforms[std::size_t(o[1].uniform)].name == "total");
}

TEST_CASE("Measure: the allowed writes", "[measure][expr]") {
    CHECK(errorsOf("input p; output int n; measure { n++; }") == "");
    CHECK(errorsOf("input p; output vec3 lo; measure { lo = min(lo, in.rgb); }") == "");
    CHECK(errorsOf("input p; output vec3 lo; measure { lo.x = min(lo.x, in.r); lo.z = min(lo.z, in.b); }") == "");
    CHECK(errorsOf("input p; output vec3 s; measure { s += 1.0; }") == "");
    CHECK(errorsOf("float two(float a) { return a * 2.0; }\noutput float v; measure { if (x > 3) return; v += two(float(x)); }") == "");
}

TEST_CASE("Measure: output and measure stay usable as names", "[measure][expr]") {
    CHECK(errorsOf("param int output = 1;\nfloat measure = 2.0;\nout = vec4(measure * float(output));") == "");
    const std::filesystem::path root = std::filesystem::path(TC_TEST_DATA_DIR) / ".." / "..";
    int scripts = 0;
    for (const char* dir : {"examples/scripts", "macros"})
        for (const auto& f : std::filesystem::directory_iterator(root / dir)) {
            if (f.path().extension() != ".tcx") continue;
            std::ifstream in(f.path());
            const std::string text((std::istreambuf_iterator<char>(in)), {});
            INFO(f.path().string());
            CHECK(errorsOf(text) == "");
            ++scripts;
        }
    CHECK(scripts > 20);
}

TEST_CASE("Measure: refused scripts say why", "[measure][expr]") {
    const std::string forms = "'v += x;', 'v = min(v, x);' or 'v = max(v, x);'";
    struct Case {
        std::string code, message;
    };
    const std::string head = "input plate;\noutput float v;\n";
    const Case cases[] = {
        {head, "output 'v' is never measured: add measure { v += ...; }"},
        {head + "measure { }", "output 'v' is never measured"},
        {head + "measure { v = in.r; }", forms},
        {head + "measure { v -= in.r; }", forms},
        {head + "measure { v += v; }", forms},
        {head + "measure { v = max(in.r, v); }", forms},
        {head + "measure { float a = v; v += a; }", forms},
        {head + "measure { v += in.r; v = max(v, in.r); }", "'v' is already a sum"},
        {head + "measure { v += in.r; out.r = 1.0; }", "measure can't write out"},
        {head + "measure { v += in.r; float a = out.r; }", "measure can't write out"},
        {head + "measure { v += in.r; return in; }", "measure returns nothing"},
        {head + "measure { v += in.r; write(x, y); }", "measure can't write"},
        {head + "void w() { write(1, 1, vec4(1.0)); }\nmeasure { v += in.r; w(); }", "measure can't write"},
        {"input plate;\nfeedback prev start 1;\noutput float v;\nmeasure { v += prev(x, y, frame - 1).r; }", "measure can't read 'prev'"},
        {"input plate;\nfeedback prev start 1;\noutput float v;\nfloat p() { return prev(x, y, frame - 1).r; }\nmeasure { v += p(); }",
         "measure can't read 'prev'"},
        {"input plate;\nfeedback prev start 1;\noutput float v;\nfloat p(input s) { return s(x, y, frame - 1).r; }\nmeasure { v += p(prev); }",
         "measure can't read 'prev'"},
        {head + "measure { v += in.r; }\nv = 1.0;", "'v' is an output: only measure writes it"},
        {head + "measure { v += in.r; }\nv += 1.0;", "'v' is an output: only measure writes it"},
        {head + "measure { v += in.r; }\nmeasure { v += in.g; }", "only one measure block"},
        {"output float v = 1.0;\nmeasure { v += 1.0; }", "an output has no default"},
        {"output float v[3];\nmeasure { v += 1.0; }", "an output can't be an array"},
        {"output bool b;\nmeasure { b += 1; }", "int, float, double or their vectors"},
        {"output mat3 m;\nmeasure { m += 1; }", "int, float, double or their vectors"},
        {"param float gain = 1.0;\noutput float gain;\nmeasure { gain += 1.0; }", "'gain' is already a param"},
        {"output float v;\noutput float v;\nmeasure { v += 1.0; }", "'v' is already an output"},
        {head + "if (x > 1) { measure { v += in.r; } }", "goes at the top level"},
        {head + "void f() { measure { v += in.r; } }", "goes at the top level"},
        {head + "float f() { return v; }\nmeasure { v += f(); }", "measure can't read 'v'"},
        {"output float v frames 300;\nmeasure { v += 1.0; }", "0 to 256"},
        {"param float g = 1.0;\noutput float v frames g;\nmeasure { v += 1.0; }", "an int param"},
        {"output int n;\nmeasure { n += 0.5; }", "needs an int"},
        {"float a = 1.0;\noutput float v;\nmeasure { v += 1.0; }", "go at the top of the script"},
        {head + "float a = 1.0;\nmeasure { v += a; }", "unknown name 'a'"},
    };
    for (const Case& c : cases) {
        INFO(c.code);
        const std::string e = errorsOf(c.code);
        INFO(e);
        CHECK(e.find(c.message) != std::string::npos);
    }
}

TEST_CASE("Measure: counts and sums equal a plain loop", "[measure][expr]") {
    int count = 0;
    double sum = 0.0;
    double dsum = 0.0;
    eachPixel(kBox, [&](int x, int y) {
        float v[4];
        hashed(x, y, 0, v);
        if (v[0] >= 1.0f) ++count;
        sum += double(v[1]);
        dsum += double(v[2]) * 0.1;
    });
    const auto r = measureBox("input p; output int n; output float s; output double d;\n"
                              "measure { if (in.r >= 1.0) n++; s += in.g; d += double(in.b) * 0.1d; }", hashed);
    REQUIRE(r.size() == 3);
    CHECK(count > 100);
    CHECK(r[0] == count);
    CHECK(r[1] == double(float(sum)));
    CHECK(r[2] == dsum);
}

TEST_CASE("Measure: minimum and maximum, per component", "[measure][expr]") {
    float lo[3] = {9, 9, 9}, hi[3] = {-9, -9, -9};
    int iy = 1 << 30;
    eachPixel(kBox, [&](int x, int y) {
        float v[4];
        hashed(x, y, 0, v);
        for (int c = 0; c < 3; ++c) lo[c] = std::min(lo[c], v[c]), hi[c] = std::max(hi[c], v[c]);
        iy = std::min(iy, y - x);
    });
    const auto q = measureBox("input p; output vec3 lo; output vec3 hi; output vec3 one; output int i;\n"
                              "measure { lo = min(lo, in.rgb); hi = max(hi, in.rgb); one.y = min(one.y, in.g); i = min(i, y - x); }", hashed);
    REQUIRE(q.size() == 10);
    for (int c = 0; c < 3; ++c) {
        CHECK(q[std::size_t(c)] == double(lo[c]));
        CHECK(q[std::size_t(3 + c)] == double(hi[c]));
    }
    CHECK(q[6] == 0.0);
    CHECK(q[7] == double(lo[1]));
    CHECK(q[8] == 0.0);
    CHECK(q[9] == iy);
}

TEST_CASE("Measure: NaN, nothing measured, infinities and int limits", "[measure][expr]") {
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    auto oneNan = [&](int x, int y, double, float* v) { v[0] = x == 3 && y == 20 ? nan : float(x); };
    const std::string all = "input p; output float lo; output float hi; output float s;\n"
                            "measure { lo = min(lo, in.r); hi = max(hi, in.r); s += in.r; }";
    auto r = measureBox(all, oneNan);
    CHECK(r[0] == -37.0);
    CHECK(r[1] == 262.0);
    CHECK(std::isnan(r[2]));
    // Only NaN, or no pixel at all: 0.
    r = measureBox(all, [&](int, int, double, float* v) { v[0] = nan; });
    CHECK(r[0] == 0.0);
    CHECK(r[1] == 0.0);
    r = measureBox("input p; output int n; output float s; output float lo; output float hi; output int i;\n"
                   "measure { if (in.r > 1000.0) { n += 1; s += 1.0; lo = min(lo, 5.0); hi = max(hi, -5.0); i = max(i, -5); } }", hashed);
    for (double v : r) CHECK(v == 0.0);
    r = measureBox("input p; output float hi; measure { if (x == 0) hi = max(hi, in.r); }", [&](int, int, double, float* v) { v[0] = -inf; });
    CHECK(r[0] == -std::numeric_limits<double>::infinity());
    r = measureBox("input p; output int n; output int m; measure { n += 2000000000; m += -2000000000; }", hashed, {0, 0, 2, 2});
    CHECK(r[0] == 2147483647.0);
    CHECK(r[1] == -2147483648.0);
}

TEST_CASE("Measure: control flow, functions, params and neighbours", "[measure][expr]") {
    int kept = 0;
    double edges = 0.0;
    eachPixel(kBox, [&](int x, int y) {
        kept += x % 3 == 0 ? 0 : 1;
        float a[4], b[4];
        hashed(std::min(x + 1, kBox.x2 - 1), y, 0, a);
        hashed(std::max(x - 1, kBox.x1), y, 0, b);
        edges += double(a[0] - b[0]);
    });
    const auto r = measureBox("input p;\noutput int n; output int loops; output vec2 v; output float e;\n"
                              "float diff(int i, int j) { return p(i + 1, j).r - p(i - 1, j).r; }\n"
                              "float unused = 3.0;\n"
                              "measure {\n  e += diff(x, y);\n  for (int i = 0; i < 4; ++i) loops += i;\n  v += 0.5;\n  if (x % 3 == 0) return;\n  n += 1;\n}\n"
                              "out = in * unused;", hashed);
    CHECK(r[0] == kept);
    CHECK(r[1] == 6 * 300 * 200);
    CHECK(r[2] == 30000.0);
    CHECK(r[3] == 30000.0);
    CHECK(r[4] == double(float(edges)));
}

TEST_CASE("Measure: slots merge as one run would", "[measure]") {
    using namespace tc::core;
    MeasureSlot a, b, none;
    addReal(a, Reduction::Min, 3.0);
    addReal(b, Reduction::Min, -2.0);
    merge(a, none, Reduction::Min, false);
    CHECK(a.count == 1);
    merge(a, b, Reduction::Min, false);
    CHECK(finish(a, false, true) == -2.0);
    MeasureSlot i, j;
    addInt(i, Reduction::Max, -7);
    merge(j, i, Reduction::Max, true);  // into an empty one: no 0 creeps in
    CHECK(finish(j, true, false) == -7.0);
    addInt(j, Reduction::Max, -9);
    CHECK(finish(j, true, false) == -7.0);
}

// ---- measuring in the evaluator (Evaluator::measure) -----------------------------------------

namespace {

using tc::nodes::Script;

Script& script(tc::graph::Graph& g, const std::string& source, tc::graph::Node* input = nullptr) {
    Script& s = g.create<Script>();
    s.setSource(source);
    INFO(formatDiagnostics(source, s.diagnostics()));
    REQUIRE(s.ok());
    if (input) g.connect(s, 0, input);
    return s;
}

struct Eval {
    tc::render::TileCache cache{512ull << 20};
    tc::render::Evaluator ev;
    explicit Eval(int threads = 0) : ev(cache, {.threads = threads}) {}
    std::vector<double> operator()(const tc::graph::Node& n, double frame = 1.0) { return *ev.measure(n, RenderContext{frame}); }
};

const char* const kStats = "input p;\noutput int n; output float s; output float lo; output vec3 hi;\n"
                           "measure { if (in.r >= 0.5) n += 1; s += in.g; lo = min(lo, in.b); hi = max(hi, in.rgb); }";

}  // namespace

TEST_CASE("Measure: the same bits for any thread count", "[measure][threads]") {
    tc::graph::Graph g;
    const Box2i rod{-70, -130, 530, 370};
    Pixels& px = g.create<Pixels>(rod, hashed);
    Script& noise = script(g, "input p; out.rgb = in.rgb + vec3(noise(vec2(float(x) * 0.03, float(y) * 0.05)));", &px);
    Script& m = script(g, kStats, &noise);
    Eval one(1), many(12);
    const auto a = one(m), b = many(m);
    REQUIRE(a.size() == 6);
    for (std::size_t i = 0; i < a.size(); ++i) CHECK(std::bit_cast<std::uint64_t>(a[i]) == std::bit_cast<std::uint64_t>(b[i]));
    int n = 0;
    const auto img = one.ev.readRegion(&noise, RenderContext{1.0}, rod);
    float hi = -9;
    eachPixel(rod, [&](int x, int y) {
        n += img.at(0, x, y) >= 0.5f;
        hi = std::max(hi, img.at(2, x, y));
    });
    CHECK(a[0] == n);
    CHECK(a[5] == double(hi));
}

TEST_CASE("Measure: values are kept by a key of what the block reads", "[measure][cache]") {
    tc::graph::Graph g;
    Pixels& px = g.create<Pixels>(Box2i{0, 0, 300, 280}, [](int x, int, double f, float* v) { v[0] = float(x) + float(f) * 1000.0f; });
    Script& up = script(g, "input p; param float gain = 1.0; out.r = in.r * gain;", &px);
    Script& m = script(g, "input p; param float t = 10.0; param float look = 1.0; output int n; output float before;\n"
                          "measure { if (in.r < t) n++; before = max(before, p(x, y, frame - 1).r); }\nout.r = in.r * look;", &up);
    Eval e;
    CHECK(e(m, 0.0) == std::vector<double>{10.0 * 280, 299.0 - 1000.0});
    CHECK(e.ev.measuresRun() == 1);
    e(m, 0.0);
    CHECK(e.ev.measuresRun() == 1);
    {
        Eval other;
        other(m, 0.0);
        CHECK(other.ev.measuresRun() == 1);
    }
    const RenderContext c0{0.0};
    const auto key = e.ev.measureKey(m, c0);
    m.setParam("look", {2.0});  // only the pixels use it
    CHECK(e.ev.measureKey(m, c0) == key);
    m.setParam("t", {20.0});
    CHECK(e.ev.measureKey(m, c0) != key);
    CHECK(e(m, 0.0)[0] == 20.0 * 280);
    m.setParam("t", {10.0});
    CHECK(e.ev.measureKey(m, c0) == key);
    up.setParam("gain", {2.0});
    CHECK(e.ev.measureKey(m, c0) != key);
    CHECK(e(m, 0.0)[0] == 5.0 * 280);
    // Keyed at frame -1 only: the previous frame's pixels are part of frame 0's key.
    up.setParamKey("gain", -1.0, {1.0}, tc::graph::Interp::Constant);
    up.setParamKey("gain", 0.0, {2.0}, tc::graph::Interp::Constant);
    const auto k2 = e.ev.measureKey(m, c0);
    up.setParamKey("gain", -1.0, {3.0}, tc::graph::Interp::Constant);
    CHECK(e.ev.measureKey(m, c0) != k2);
    // Keys never measure.
    const auto runs = e.ev.measuresRun();
    for (int f = 0; f < 1000; ++f) e.ev.measureKey(m, RenderContext{double(f)});
    CHECK(e.ev.measuresRun() == runs);
}

TEST_CASE("Measure: nothing to measure gives 0 without running", "[measure]") {
    tc::graph::Graph g;
    const std::string src = "input p; output float s; output int n; measure { s += 1.0; n++; }";
    Script& alone = script(g, src);  // a required input missing
    Pixels& empty = g.create<Pixels>(Box2i{}, hashed);
    Script& none = script(g, src, &empty);
    Pixels& px = g.create<Pixels>(Box2i{0, 0, 10, 10}, hashed);
    Script& off = script(g, src, &px);
    Eval e;
    CHECK(e(off) == std::vector<double>{100.0, 100.0});
    off.setDisabled(true);
    const std::vector<double> zeros{0.0, 0.0};
    CHECK(e(alone) == zeros);
    CHECK(e(none) == zeros);
    CHECK(e(off) == zeros);
    CHECK(e.ev.measuresRun() == 1);
    CHECK(e.ev.measure(px, RenderContext{1.0}) == nullptr);  // no outputs
}

TEST_CASE("Measure: many threads asking at once measure once", "[measure][threads]") {
    tc::graph::Graph g;
    Pixels& px = g.create<Pixels>(Box2i{0, 0, 900, 700}, hashed);
    Script& m = script(g, kStats, &px);
    Eval e;
    std::vector<std::shared_ptr<const tc::graph::MeasureValues>> got(8);
    std::vector<std::thread> threads;
    for (auto& r : got) threads.emplace_back([&] { r = e.ev.measure(m, RenderContext{1.0}); });
    for (auto& t : threads) t.join();
    CHECK(e.ev.measuresRun() == 1);
    for (const auto& r : got) CHECK(*r == *got[0]);
}

TEST_CASE("Measure: a cancelled measurement leaves nothing behind", "[measure][cancel]") {
    tc::graph::Graph g;
    std::atomic<bool> cancel{false}, armed{true};
    std::atomic<int> tiles{0};
    Pixels& px = g.create<Pixels>(Box2i{0, 0, 1024, 768}, [&](int x, int y, double, float* v) {
        v[0] = 1.0f;
        if (x % 256 == 0 && y % 256 == 0 && armed && ++tiles == 5) cancel = true;
    });
    Script& m = script(g, "input p; output int n; measure { if (in.r > 0.0) n++; }", &px);
    Eval e;
    RenderContext ctx{1.0};
    ctx.cancel = &cancel;
    CHECK_THROWS_AS(e.ev.measure(m, ctx), tc::graph::RenderCancelled);
    armed = false;
    CHECK(e(m)[0] == 1024.0 * 768.0);
}

TEST_CASE("Measure: a failing input fails the measurement with its message", "[measure]") {
    tc::graph::Graph g;
    auto& bad = g.create<Pixels>(Box2i{0, 0, 300, 300}, [](int, int, double, float*) { throw std::runtime_error("no such file"); });
    Script& m = script(g, kStats, &bad);
    Eval e;
    CHECK_THROWS_WITH(e(m), "no such file");
    CHECK_THROWS_WITH(e(m), "no such file");
}

#if defined(TC_HAVE_IO)
TEST_CASE("Measure: a rewritten file measures again", "[measure][io]") {
    const auto path = (std::filesystem::temp_directory_path() / "tc_measure_reread.exr").string();
    auto write = [&](float v) {
        tc::image::ImageBuffer img(Box2i{0, 0, 20, 10}, tc::image::rgbaChannels());
        eachPixel(img.bounds(), [&](int x, int y) { img.at(0, x, y) = v; });
        REQUIRE(tc::io::writeImage(path, img, {.format = Box2i{0, 0, 20, 10}}) == "");
    };
    write(0.25f);
    tc::graph::Graph g;
    auto& read = g.create<tc::io::Read>(path);
    Script& m = script(g, "input p; output float s; measure { s += in.r; }", &read);
    Eval e;
    CHECK(e(m)[0] == 50.0);
    write(0.5f);
    read.reload();
    CHECK(e(m)[0] == 100.0);
    std::filesystem::remove(path);
}
#endif

// ---- a script reading its own outputs --------------------------------------------------------

namespace {

const char* const kNormalise = "input p; param float amount = 1.0; output float peak;\n"
                               "measure { peak = max(peak, max(in.r, max(in.g, in.b))); }\n"
                               "out.rgb = in.rgb / max(peak, 0.001) * amount;";

void ramp(int x, int y, double, float* v) {
    v[0] = float(x) * 0.01f;
    v[1] = float(y) * 0.007f;
    v[2] = 0.5f;
}

int differing(const tc::image::ImageBuffer& a, const tc::image::ImageBuffer& b, const Box2i& box, int step = 1) {
    int n = 0;  // a in sample units
    for (int c = 0; c < 4; ++c)
        for (int y = box.y1; y < box.y2; ++y)
            for (int x = box.x1; x < box.x2; ++x)
                n += std::bit_cast<std::uint32_t>(a.at(c, x, y)) != std::bit_cast<std::uint32_t>(b.at(c, x * step, y * step));
    return n;
}

}  // namespace

TEST_CASE("Measure: a script normalises by its own output", "[measure]") {
    for (const Backend backend : {Backend::Interpreter, Backend::Auto}) {
        tc::graph::Graph g;
        const Box2i rod{0, 0, 600, 500};
        Script& m = script(g, kNormalise, &g.create<Pixels>(rod, ramp));
        m.setBackend(backend);
        Eval e;
        const RenderContext ctx{1.0};
        const auto full = e.ev.readRegion(&m, ctx, rod);
        float peak = 0;
        eachPixel(rod, [&](int x, int y) { peak = std::max(peak, full.at(0, x, y)); });
        CHECK(peak == 1.0f);
        CHECK(e.ev.measuresRun() == 1);
        for (int step : {1, 2, 4}) {
            Eval fresh;
            const auto s = fresh.ev.sampled(&m, ctx, rod, step);
            CHECK(differing(s, full, s.bounds(), step) == 0);
        }
        Eval fresh;
        const Box2i part{240, 230, 280, 270};
        CHECK(differing(fresh.ev.readRegion(&m, ctx, part), full, part) == 0);
    }
}

TEST_CASE("Measure: edits and the pixels that read an output", "[measure][cache]") {
    tc::graph::Graph g;
    const Box2i rod{0, 0, 300, 200};
    Script& up = script(g, "input p; param float gain = 1.0; out.rgb = min(in.rgb * gain, 2.0);", &g.create<Pixels>(rod, ramp));
    Script& m = script(g, kNormalise, &up);
    Eval e;
    auto at = [&](int x, int y) { return e.ev.sample(m, RenderContext{1.0}, x, y, "rgba.red"); };
    CHECK(at(100, 0) == 0.5f);  // the upstream caps the peak at 2
    m.setParam("amount", {0.5});
    CHECK(at(100, 0) == 0.25f);
    CHECK(e.ev.measuresRun() == 1);
    // Pixel (100, 0) of the input keeps its value (1.0); only the peak changes.
    up.setParam("gain", {1.0});
    m.setSource("input p; output float peak; measure { peak = max(peak, in.r); } out.rgb = vec3(peak);");
    CHECK(at(0, 0) == 2.0f);
    up.setParam("gain", {0.5});
    CHECK(at(0, 0) == 2.99f * 0.5f);
}

TEST_CASE("Measure: outputs the pixels don't read aren't measured by a render", "[measure]") {
    tc::graph::Graph g;
    const Box2i rod{0, 0, 300, 200};
    Script& m = script(g, "input p; output float peak; measure { peak = max(peak, in.r); } out.r = in.r * 2.0;", &g.create<Pixels>(rod, ramp));
    Eval e;
    CHECK(e.ev.sample(m, RenderContext{1.0}, 100, 0, "rgba.red") == 2.0f);
    CHECK(e.ev.measuresRun() == 0);
}

TEST_CASE("Measure: a scatter reads its output", "[measure][splat]") {
    tc::graph::Graph g;
    Script& m = script(g, "input p; output int n; measure { n++; } write(x, y, vec4(float(n)));", &g.create<Pixels>(Box2i{0, 0, 300, 20}, ramp));
    REQUIRE(m.isScatter());
    m.setClampAlpha(false);
    Eval e;
    CHECK(e.ev.sample(m, RenderContext{1.0}, 290, 7, "rgba.red") == 6000.0f);
}

TEST_CASE("Measure: a normalise inside a chain of grades", "[measure][interleave]") {
    tc::graph::Graph g;
    const Box2i rod{0, 0, 600, 300};
    Script& a = script(g, "input p; out.rgb = in.rgb * 1.7 + 0.1;", &g.create<Pixels>(rod, ramp));
    Script& m = script(g, kNormalise, &a);
    Script& b = script(g, "input p; out.rgb = in.rgb * 0.3 + 0.01;", &m);
    Script& c = script(g, "input p; out.rgb = in.rgb * in.rgb;", &b);
    tc::render::TileCache c1{256ull << 20}, c2{256ull << 20};
    tc::render::Evaluator on(c1, {.interleave = true}), off(c2, {.interleave = false});
    const RenderContext ctx{1.0};
    const auto ref = off.readRegion(&c, ctx, rod);
    CHECK(differing(on.readRegion(&c, ctx, rod), ref, rod) == 0);
    for (int step : {2, 4}) {
        const auto s = on.sampled(&c, ctx, rod, step);
        CHECK(differing(s, ref, s.bounds(), step) == 0);
    }
}
