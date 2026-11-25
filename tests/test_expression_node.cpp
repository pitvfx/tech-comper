#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stdexcept>
#include <string>

#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "fixtures/translate.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

// rgba = (x + 0.5, y, frame, 1): distinct per pixel and frame.
class RgbRamp final : public tc::graph::Node {
public:
    explicit RgbRamp(Box2i rod) : Node(0), rod_(rod) {}
    std::string_view typeName() const override { return "test.RgbRamp"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                out.at(0, x, y) = float(x) + 0.5f;
                out.at(1, x, y) = float(y);
                out.at(2, x, y) = float(ctx.frame);
                out.at(3, x, y) = 1.0f;
            }
    }

private:
    Box2i rod_;
};

struct Scene {
    tc::graph::Graph g;
    RgbRamp& ramp = g.create<RgbRamp>(Box2i{-20, -10, 600, 300});  // spans several tiles, negative coords
    Expression& expr = g.create<Expression>();
    tc::render::TileCache cache{256ull << 20};
    tc::render::Evaluator ev{cache};
    Scene() { expr.setInput("A", &ramp); }
};

}  // namespace

TEST_CASE("Expression reads neighbours across tile boundaries like Translate", "[expr][node]") {
    Scene s;
    auto& move = s.g.create<tc::fixtures::Translate>(-1, 2);  // out(x, y) = in(x + 1, y - 2)
    move.setInput(0, &s.ramp);
    REQUIRE(s.expr.setSource("input A;\nreturn A(x + 1, y - 2).rgba;").empty());

    const RenderContext ctx{5.0};
    const auto rois = s.expr.getRegionsOfInterest(ctx, Box2i{0, 0, 256, 256});
    CHECK(rois[0] == Box2i{1, -2, 257, 254});  // exactly the shifted tile
    const auto frames = s.expr.getFramesNeeded(ctx);
    REQUIRE(frames);
    CHECK((*frames)[0] == std::vector<double>{5.0});

    // Interior: identical to Translate, including across the tiles at x = 256 and y = 0, 256.
    const Box2i region{200, -5, 520, 290};
    const auto a = s.ev.readRegion(&s.expr, ctx, region);
    const auto b = s.ev.readRegion(&move, ctx, region);
    for (int y = region.y1; y < region.y2; ++y)
        for (int x = region.x1; x < region.x2; ++x)
            for (int c = 0; c < 4; ++c) REQUIRE(a.at(c, x, y) == b.at(c, x, y));
    // Edges clamp: the last column reads the input's last column, the bottom rows its first row.
    CHECK(s.ev.sample(s.expr, ctx, 599, 100, "rgba.red") == 599.5f);
    CHECK(s.ev.sample(s.expr, ctx, 10, -10, "rgba.green") == -10.0f);
}

TEST_CASE("Expression reads other frames; requests follow the code", "[expr][node][frames]") {
    Scene s;
    REQUIRE(s.expr.setSource("input A;\nreturn vec4(A(x, y, frame - 2).b, A(x, y, frame + 1).b, A(x, y).b, 1.0);").empty());
    const RenderContext ctx{10.0};
    const auto frames = s.expr.getFramesNeeded(ctx);
    REQUIRE(frames);
    CHECK((*frames)[0] == std::vector<double>{8.0, 10.0, 11.0});
    CHECK(s.ev.sample(s.expr, ctx, 300, 100, "rgba.red") == 8.0f);
    CHECK(s.ev.sample(s.expr, ctx, 300, 100, "rgba.green") == 11.0f);
    CHECK(s.ev.sample(s.expr, ctx, 300, 100, "rgba.blue") == 10.0f);
}

TEST_CASE("Expression: computed frames need a frame window", "[expr][node][frames]") {
    Scene s;
    const std::string src =
        "input A;\n"
        "float sum = 0.0;\n"
        "for (int f = frame - 2; f <= frame + 2; f++) sum += A(x, y, f).b;\n"
        "return vec4(sum);\n";
    const auto& d = s.expr.setSource(src);
    REQUIRE(s.expr.ok());
    REQUIRE(d.size() == 1);
    CHECK(d[0].severity == tc::expr::Diagnostic::Severity::Warning);
    CHECK(d[0].line == 3);
    CHECK(d[0].message.find("set a frame window") != std::string::npos);
    const RenderContext ctx{10.0};
    CHECK(s.ev.sample(s.expr, ctx, 3, 3, "rgba.red") == 0.0f);  // frames 8..12 aren't loaded

    s.expr.setFrameWindow(-2, 2);
    CHECK(s.expr.diagnostics().empty());
    CHECK((*s.expr.getFramesNeeded(ctx))[0] == std::vector<double>{8, 9, 10, 11, 12});
    CHECK(s.ev.sample(s.expr, ctx, 3, 3, "rgba.red") == 50.0f);  // 8 + 9 + 10 + 11 + 12
    // Only the frame is computed; positions are x, y: just the tile.
    CHECK(s.expr.getRegionsOfInterest(ctx, Box2i{0, 0, 256, 256})[0] == Box2i{0, 0, 256, 256});
    // Data-dependent positions: the whole input RoD.
    REQUIRE(s.expr.setSource("input A;\nreturn A(int(A(x, y).r) * 2, y).rgba;").empty());
    CHECK(s.expr.getRegionsOfInterest(ctx, Box2i{0, 0, 256, 256})[0] == Box2i{-20, -10, 600, 300});
    CHECK(s.ev.sample(s.expr, ctx, 100, 3, "rgba.red") == 200.5f);  // reads x = 200, another tile
}

TEST_CASE("Expression: uniforms, cache keys, compile errors", "[expr][node][cache]") {
    Scene s;
    s.expr.declareUniform("gain", tc::expr::Type::floatType());
    s.expr.declareUniform("offsets", tc::expr::Type::vec(tc::expr::Scalar::Float, 2), 2);
    REQUIRE(s.expr.setSource("input A;\nreturn vec4(A(x, y).r * gain + offsets[1].y);").empty());
    const RenderContext ctx{1.0};
    CHECK(s.ev.sample(s.expr, ctx, 9, 9, "rgba.red") == 0.0f);  // uniforms start at 0

    const auto key0 = s.ev.nodeHash(s.expr, ctx);
    s.expr.setUniform("gain", {2.0});
    s.expr.setUniform("offsets", {0, 0, 0, 100});
    const auto key1 = s.ev.nodeHash(s.expr, ctx);
    CHECK(key1 != key0);
    CHECK(s.ev.sample(s.expr, ctx, 9, 9, "rgba.red") == 9.5f * 2.0f + 100.0f);

    s.expr.setSource("input A;\nreturn vec4(A(x, y).r * gain + offsets[1].y + 1.0);");
    CHECK(s.ev.nodeHash(s.expr, ctx) != key1);
    CHECK(s.ev.sample(s.expr, ctx, 9, 9, "rgba.red") == 9.5f * 2.0f + 101.0f);

    // A compile error renders black and keeps the diagnostics.
    const auto& d = s.expr.setSource("input A;\nreturn vec4(A(x, y).r * gian);");
    CHECK_FALSE(s.expr.ok());
    REQUIRE(d.errorCount() == 1);
    CHECK(d[0].message == "unknown name 'gian'; did you mean 'gain'?");
    CHECK(s.ev.sample(s.expr, ctx, 9, 9, "rgba.red") == 0.0f);

    CHECK_THROWS_AS(s.expr.setUniform("nope", {1.0}), std::invalid_argument);
    CHECK_THROWS_AS(s.expr.setUniform("gain", {1.0, 2.0}), std::invalid_argument);
    CHECK_THROWS_AS(s.expr.declareUniform("x", tc::expr::Type::floatType()), std::invalid_argument);
    CHECK_THROWS_AS(s.expr.declareUniform("2b", tc::expr::Type::floatType()), std::invalid_argument);
    // Inputs come from the script, so a clash with one is a compile error on the declaration.
    s.expr.declareUniform("A", tc::expr::Type::floatType());
    CHECK_FALSE(s.expr.ok());
    REQUIRE(s.expr.diagnostics().errorCount() >= 1);
    std::string all;
    for (const auto& m : s.expr.diagnostics()) all += std::to_string(m.line) + ":" + std::to_string(m.column) + " " + m.message + "\n";
    INFO(all);
    CHECK(s.expr.diagnostics()[0].message == "'A' is a uniform the node provides; pick another name");
}

TEST_CASE("Expression: unconnected and unread inputs", "[expr][node]") {
    tc::graph::Graph g;
    auto& ramp = g.create<RgbRamp>(Box2i{0, 0, 100, 100});
    auto& e = g.create<Expression>();
    e.setInput("A", &ramp);  // B stays unconnected
    REQUIRE(e.setSource("input A, B;\nreturn vec4(A(x, y).r, B(x, y).r, 0.0, 1.0);").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    // B is required: nothing renders, and the node says why.
    CHECK(e.missingInputs() == std::vector<std::string>{"B"});
    CHECK(e.getRegionOfDefinition({}).empty());
    // Optional: it reads 0.
    REQUIRE(e.setSource("input A;\noptional input B;\nreturn vec4(A(x, y).r, B(x, y).r, 0.0, 1.0);").empty());
    CHECK(e.missingInputs().empty());
    CHECK(ev.sample(e, {}, 7, 7, "rgba.red") == 7.5f);
    CHECK(ev.sample(e, {}, 7, 7, "rgba.green") == 0.0f);

    REQUIRE(e.setSource("input A;\nreturn vec4(1.0);").empty());  // reads nothing: requests nothing
    const auto frames = e.getFramesNeeded({});
    CHECK((*frames)[0].empty());
    CHECK(e.getRegionsOfInterest({}, Box2i{0, 0, 10, 10})[0].empty());
    CHECK(ev.sample(e, {}, 7, 7, "rgba.alpha") == 1.0f);
}

TEST_CASE("Expression: the script declares its inputs; connections follow names", "[expr][node]") {
    tc::graph::Graph g;
    auto& a = g.create<RgbRamp>(Box2i{0, 0, 100, 100});
    auto& b = g.create<RgbRamp>(Box2i{0, 0, 50, 50});
    auto& e = g.create<Expression>();
    CHECK(e.inputCount() == 0);
    e.setInput("plate", &a);  // before any script: remembered by name
    REQUIRE(e.setSource("input plate, matte;\nout = plate(x, y) * matte(x, y).r;").empty());
    CHECK(e.inputNames() == std::vector<std::string>{"plate", "matte"});
    REQUIRE(e.inputCount() == 2);
    CHECK(e.input(0) == &a);
    CHECK(e.input(1) == nullptr);
    e.setInput("matte", &b);
    CHECK_THROWS_AS(e.setInput("mate", &b), std::invalid_argument);
    CHECK_THROWS_AS(e.setInput(2, &b), std::out_of_range);

    // Reordered: the connections move with the names. Renamed: dropped.
    REQUIRE(e.setSource("input matte;\ninput plate;\nout = in;").empty());
    CHECK(e.input(0) == &b);
    CHECK(e.input(1) == &a);
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    CHECK(ev.sample(e, {}, 7, 7, "rgba.red") == 7.5f);  // `in` = the first input: matte (b)
    CHECK(e.getRegionOfDefinition({}) == Box2i{0, 0, 50, 50});
    REQUIRE(e.setSource("input matte, background;\nout = background(x, y);").empty());
    CHECK(e.input(0) == &b);
    CHECK(e.input(1) == nullptr);
    // A broken script keeps the slots and connections.
    CHECK_FALSE(e.setSource("input matte;\nout = nope;").empty());
    CHECK(e.inputCount() == 2);
    CHECK(e.input(0) == &b);

    // No inputs: a generator over the format.
    REQUIRE(e.setSource("out = vec4(float(x), float(y), 0.0, 1.0);").empty());
    CHECK(e.inputCount() == 0);
    e.setFormat(Box2i{0, 0, 64, 32});
    CHECK(ev.sample(e, {}, 10, 20, "rgba.green") == 20.0f);
    CHECK(e.getChannels({}) == tc::image::rgbaChannels());

    // Names must be free.
    auto err = [&](const char* src) {
        e.setSource(src);
        return e.diagnostics().empty() ? std::string() : e.diagnostics()[0].message;
    };
    CHECK(err("input x;\nout = 1.0;") == "'x' is a built-in value; pick another name");
    CHECK(err("input plate, plate;\nout = 1.0;") == "'plate' is already an input");
    CHECK(err("input cubic;\nout = 1.0;") == "'cubic' is a filter; pick another name");
    CHECK(err("input p;\nparam float p;\nout = 1.0;") == "'p' is an input; pick another name");
    CHECK(err("out = 1.0;\ninput late;") == "inputs go at the top of the script, before the code");
}

TEST_CASE("Expression: outputs aren't cleared first, and recycled memory never shows", "[expr][node][cache]") {
    // Fill the plane pool with non-zero garbage: render big values, then supersede them.
    tc::render::TileCache cache(512ull << 20);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    const Box2i box{-20, -10, 600, 300};  // several tiles, negative coordinates
    auto& src = g.create<Expression>();
    src.setFormat(box);
    src.setClampAlpha(false);  // alpha 7 marks what passed through
    REQUIRE(src.setSource("param float k = 1.0; out = vec4(float(x) * k, float(y) * k, float(frame) * k, 7.0 * k); out.depth.Z = 3.0 * k;").empty());
    for (int i = 0; i < 4; ++i) {
        src.setParam("k", {1e6 + i});
        (void)ev.view(&src, {5}, box);
    }
    src.setParam("k", {1.0});

    const RenderContext ctx{5};
    auto& e = g.create<Expression>();
    REQUIRE(g.connect(e, 0, &src) == false);  // no inputs before a script declares them
    // Writes red only: green, blue, alpha and depth.Z pass through.
    REQUIRE(e.setSource("input s; out.r = s(x, y).r + 1.0;").empty());
    REQUIRE(g.connect(e, 0, &src));
    CHECK(e.writesEveryPixel(ctx));
    for (int y : {-10, 0, 255, 256, 299})
        for (int x : {-20, 0, 255, 256, 599}) {
            CHECK(ev.sample(e, ctx, x, y, "rgba.red") == float(x) + 1.0f);
            CHECK(ev.sample(e, ctx, x, y, "rgba.green") == float(y));
            CHECK(ev.sample(e, ctx, x, y, "rgba.alpha") == 7.0f);
            CHECK(ev.sample(e, ctx, x, y, "depth.Z") == 3.0f);
        }
    // Reads only another frame: pass-through still comes from this frame.
    REQUIRE(e.setSource("input s; out.r = s(x, y, frame - 1).b;").empty());
    CHECK(ev.sample(e, ctx, 300, 100, "rgba.red") == 4.0f);
    CHECK(ev.sample(e, ctx, 300, 100, "rgba.blue") == 5.0f);
    CHECK(ev.sample(e, ctx, 300, 100, "depth.Z") == 3.0f);
    // Reads far away only: pass-through at (x, y) all the same.
    REQUIRE(e.setSource("input s; out.r = s(x + 400, y).r;").empty());
    CHECK(ev.sample(e, ctx, 10, 10, "rgba.red") == 410.0f);
    CHECK(ev.sample(e, ctx, 10, 10, "rgba.green") == 10.0f);
    CHECK(ev.sample(e, ctx, 590, 10, "rgba.red") == 599.0f);  // clamped to the edge
    // A broken script renders black: its buffer is cleared.
    (void)e.setSource("input s; out = gian;");
    REQUIRE_FALSE(e.ok());
    CHECK_FALSE(e.writesEveryPixel(ctx));
    for (int x : {-20, 300, 599}) {
        CHECK(ev.sample(e, ctx, x, 5, "rgba.red") == 0.0f);
        CHECK(ev.sample(e, ctx, x, 5, "depth.Z") == 0.0f);
    }
}

TEST_CASE("Expression clamps what the script writes: black, white, alpha", "[expr][node]") {
    Scene s;  // A = (x + 0.5, y, frame, 1)
    const RenderContext ctx{5.0};
    auto px = [&](int x, int y, const char* c) { return s.ev.sample(s.expr, ctx, x, y, c); };

    // Defaults: rgb unclamped, alpha clamped to [0, 1].
    CHECK_FALSE(s.expr.clampBlack());
    CHECK_FALSE(s.expr.clampWhite());
    CHECK(s.expr.clampAlpha());
    REQUIRE(s.expr.setSource("input A;\nout.r = float(x) * 0.01 - 1.0;\nout.g = -2.0;\nout.a = float(x) * 0.01 - 1.0;").empty());
    CHECK(px(50, 3, "rgba.red") == -0.5f);
    CHECK(px(350, 3, "rgba.red") == 2.5f);
    CHECK(px(50, 3, "rgba.alpha") == 0.0f);
    CHECK(px(150, 3, "rgba.alpha") == 0.5f);
    CHECK(px(350, 3, "rgba.alpha") == 1.0f);
    CHECK(px(350, 3, "rgba.blue") == 5.0f);  // passed through: never clamped

    s.expr.setClampBlack(true);
    CHECK(px(50, 3, "rgba.red") == 0.0f);
    CHECK(px(350, 3, "rgba.red") == 2.5f);
    CHECK(px(350, 3, "rgba.green") == 0.0f);
    s.expr.setClampWhite(true);
    CHECK(px(350, 3, "rgba.red") == 1.0f);
    CHECK(px(150, 3, "rgba.red") == 0.5f);
    CHECK(px(350, 3, "rgba.blue") == 5.0f);
    s.expr.setClampAlpha(false);
    CHECK(px(50, 3, "rgba.alpha") == -0.5f);
    CHECK(px(350, 3, "rgba.alpha") == 2.5f);

    // Other written channels are left alone.
    REQUIRE(s.expr.setSource("input A;\nout.depth.Z = -3.0;\nout.rgb = vec3(9.0);").empty());
    CHECK(px(10, 3, "depth.Z") == -3.0f);
    CHECK(px(10, 3, "rgba.green") == 1.0f);
}

TEST_CASE("Expression clamps change the cache key and notify", "[expr][node]") {
    Scene s;
    REQUIRE(s.expr.setSource("input A;\nout.a = 2.0;").empty());
    int changes = 0;
    struct Counter final : tc::graph::GraphListener {
        int* n;
        explicit Counter(int* c) : n(c) {}
        void nodeChanged(tc::graph::Node&) override { ++*n; }
    } counter(&changes);
    s.g.addListener(&counter);
    const RenderContext ctx{1.0};
    CHECK(s.ev.sample(s.expr, ctx, 0, 0, "rgba.alpha") == 1.0f);
    s.expr.setClampAlpha(false);
    CHECK(changes == 1);
    CHECK(s.ev.sample(s.expr, ctx, 0, 0, "rgba.alpha") == 2.0f);  // not served from the cache
    s.expr.setClampAlpha(false);
    CHECK(changes == 1);  // unchanged: no notification
    s.g.removeListener(&counter);
}

TEST_CASE("Scatter scripts clamp the resolved rgba", "[expr][node][splat]") {
    Scene s;
    REQUIRE(s.expr.setSource("input A;\nwrite(x, y, vec4(-1.0, 3.0, 0.5, 4.0));").empty());
    const RenderContext ctx{1.0};
    CHECK(s.ev.sample(s.expr, ctx, 5, 5, "rgba.alpha") == 1.0f);
    CHECK(s.ev.sample(s.expr, ctx, 5, 5, "rgba.red") == -1.0f);
    s.expr.setClampBlack(true);
    s.expr.setClampWhite(true);
    CHECK(s.ev.sample(s.expr, ctx, 5, 5, "rgba.red") == 0.0f);
    CHECK(s.ev.sample(s.expr, ctx, 5, 5, "rgba.green") == 1.0f);
    CHECK(s.ev.sample(s.expr, ctx, 5, 5, "rgba.blue") == 0.5f);
    CHECK(s.ev.sample(s.expr, ctx, 5, 5, "write.weight") == 1.0f);  // not a colour: unclamped
}

TEST_CASE("Expression requests exactly what loops over knobs read", "[expr][node][ranges]") {
    Scene s;  // A: [-20, 600) x [-10, 300)
    REQUIRE(s.expr.setSource("input A;\nparam int r = 2;\nvec4 a = vec4(0.0);\n"
                             "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) a += A(x + i, y + j);\n"
                             "out = a;").empty());
    const RenderContext ctx{1.0};
    // [-r, r + 1]: the counter's exit value is included (conservative by one pixel).
    CHECK(s.expr.getRegionsOfInterest(ctx, Box2i{256, 0, 512, 256})[0] == Box2i{254, -2, 515, 259});
    s.expr.setParam("r", {5});
    CHECK(s.expr.getRegionsOfInterest(ctx, Box2i{256, 0, 512, 256})[0] == Box2i{251, -5, 518, 262});
    s.expr.setParamKey("r", 1, {1});
    s.expr.setParamKey("r", 10, {7});
    CHECK(s.expr.getRegionsOfInterest(RenderContext{10.0}, Box2i{0, 0, 256, 256})[0] == Box2i{-7, -7, 264, 264});
    // Clamped to the input's RoD.
    CHECK(s.expr.getRegionsOfInterest(RenderContext{10.0}, Box2i{512, 256, 600, 300})[0] == Box2i{505, 249, 600, 300});
    // Pixels match a reference computed by hand at the RoD's corner (reads clamp to the edge).
    s.expr.setParam("r", {1});
    float want = 0.0f;
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i) want += float(std::clamp(599 + i, -20, 599)) + 0.5f;
    CHECK(s.ev.sample(s.expr, ctx, 599, 299, "rgba.red") == want);
}
