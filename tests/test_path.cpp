// Path knobs and the path geometry behind draw(), fill() and the other path functions.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

#include "tc/expr/path.h"
#include "tc/graph/knob.h"

using Catch::Approx;
using tc::expr::PathData;

namespace {

// A point without handles (a corner), width 1, no feather.
std::vector<double> corner(double x, double y) { return {x, y, 0, 0, 0, 0, 1, 0}; }

std::vector<double> points(std::initializer_list<std::vector<double>> ps) {
    std::vector<double> v;
    for (const auto& p : ps) v.insert(v.end(), p.begin(), p.end());
    return v;
}

// A circle of radius r around (cx, cy) from four points with the usual handle length.
std::vector<double> circle(double cx, double cy, double r) {
    const double k = 0.5522847498 * r;
    return points({{cx + r, cy, 0, -k, 0, k, 1, 0}, {cx, cy + r, k, 0, -k, 0, 1, 0}, {cx - r, cy, 0, k, 0, -k, 1, 0}, {cx, cy - r, -k, 0, k, 0, 1, 0}});
}

}  // namespace

TEST_CASE("Path knobs: points of eight components inserted and removed with their keys and expressions", "[path][knob]") {
    tc::graph::Knob k("p", tc::graph::KnobKind::Path, {});
    CHECK(k.pathPoints() == 0);
    CHECK(k.isDefault());
    {  // values are real numbers (they rounded like int knobs' before 2026-11-30)
        tc::graph::Knob f("f", tc::graph::KnobKind::Path, {});
        const double p[8] = {10.25, 20.5, -1.5, 0.75, 1.5, -0.75, 2.5, -3.5};
        f.insertPathPoint(0, p);
        for (int i = 0; i < 8; ++i) CHECK(f.value(1.0, i) == p[i]);
    }
    const double a[8] = {1, 2, 0, 0, 3, 4, 1, 0}, b[8] = {10, 20, -1, -1, 1, 1, 1, 0};
    k.insertPathPoint(0, a);
    k.insertPathPoint(1, b);
    CHECK(k.pathPoints() == 2);
    CHECK(k.components() == 16);
    k.setKey(5.0, 8, 11.0);  // point 1's x animated
    REQUIRE(k.setExpression(9, "frame * 2").empty());
    const double mid[8] = {5, 5, 0, 0, 0, 0, 1, 0};
    k.insertPathPoint(1, mid);  // point 1 becomes point 2, with its key and expression
    CHECK(k.pathPoints() == 3);
    CHECK(k.value(1.0, 8) == 5.0);
    CHECK(k.animated(16));
    CHECK(k.expression(17) == "frame * 2");
    CHECK(!k.animated(8));
    CHECK(k.keyFrames() == std::vector<double>{5.0});
    k.setClosed(true);
    k.setSmooth(0, false);
    CHECK(k.closed());
    CHECK(!k.smooth(0));
    CHECK(k.smooth(1));
    k.removePathPoint(0);
    CHECK(k.pathPoints() == 2);
    CHECK(k.smooth(0));  // the old point 1
    CHECK(k.value(1.0, 0) == 5.0);
    CHECK(!k.isDefault());
    k.reset();
    CHECK(k.pathPoints() == 0);
    CHECK(!k.closed());
    CHECK(k.isDefault());
    CHECK_THROWS(k.removePathPoint(0));
    tc::graph::Knob real("r", tc::graph::KnobKind::Real, {1.0});
    CHECK_THROWS_AS(real.insertPathPoint(0, a), std::logic_error);
}

TEST_CASE("Paths: flattened length, positions along the arc and tangents", "[path]") {
    // A straight open path: length 100, path_at by arc length.
    const PathData line = tc::expr::buildPath(points({corner(0, 0), corner(60, 0), corner(60, 40)}), false);
    CHECK(line.length == Approx(100.0));
    float p[2];
    tc::expr::pointAt(&line, 0.0, p);
    CHECK(p[0] == 0.0f);
    tc::expr::pointAt(&line, 0.3, p);
    CHECK(p[0] == Approx(30.0));
    tc::expr::pointAt(&line, 0.8, p);
    CHECK(p[0] == Approx(60.0));
    CHECK(p[1] == Approx(20.0));
    tc::expr::pointAt(&line, 7.0, p);  // open: clamped
    CHECK(p[1] == Approx(40.0));
    tc::expr::tangentAt(&line, 0.9, p);
    CHECK(p[0] == Approx(0.0).margin(1e-6));
    CHECK(p[1] == Approx(1.0));
    // A circle of radius 50: its length 2 pi r within the flattening tolerance; closed paths wrap.
    const PathData c = tc::expr::buildPath(circle(100, 100, 50), true);
    CHECK(c.length == Approx(2 * 3.14159265358979 * 50).epsilon(2e-3));
    float q[2];
    tc::expr::pointAt(&c, 0.0, p);
    tc::expr::pointAt(&c, 1.0, q);
    CHECK(p[0] == Approx(q[0]));
    for (double t = 0.0; t < 1.0; t += 0.0625) {
        tc::expr::pointAt(&c, t, p);
        CHECK(std::hypot(p[0] - 100.0, p[1] - 100.0) == Approx(50.0).margin(0.1));  // the cubic's own error ~0.03%
    }
    // Empty and single-point paths.
    tc::expr::pointAt(nullptr, 0.5, p);
    CHECK(p[0] == 0.0f);
    const PathData dot = tc::expr::buildPath(corner(5, 6), false);
    CHECK(dot.length == 0.0);
    tc::expr::pointAt(&dot, 0.5, p);
    CHECK(p[0] == 5.0f);
    CHECK(tc::expr::drawCoverage(&dot, 5.5, 6.0, 2.0, 0.0, 0.0, 1.0) == 1.0f);  // a dot of radius 1
}

TEST_CASE("Paths: stroke coverage, write-on, fill with nonzero winding, signed distance", "[path]") {
    const PathData line = tc::expr::buildPath(points({corner(0, 10), corner(100, 10)}), false);
    // Width 4, softness 1: full within 1.5 of the line, half at 2, none beyond 2.5.
    CHECK(tc::expr::drawCoverage(&line, 50, 11.0, 4, 1, 0, 1) == 1.0f);
    CHECK(tc::expr::drawCoverage(&line, 50, 12.0, 4, 1, 0, 1) == 0.5f);
    CHECK(tc::expr::drawCoverage(&line, 50, 12.6, 4, 1, 0, 1) == 0.0f);
    CHECK(tc::expr::drawCoverage(&line, 50, 30.0, 4, 1, 0, 1) == 0.0f);
    // Write-on: only [0.2, 0.5] of the length (x 20..50).
    CHECK(tc::expr::drawCoverage(&line, 30, 10, 4, 1, 0.2, 0.5) == 1.0f);
    CHECK(tc::expr::drawCoverage(&line, 70, 10, 4, 1, 0.2, 0.5) == 0.0f);
    CHECK(tc::expr::drawCoverage(&line, 30, 10, 4, 1, 0.6, 0.5) == 0.0f);  // t0 > t1: nothing
    // Fill: a closed square; an open path is closed by a straight segment.
    const auto sq = points({corner(10, 10), corner(50, 10), corner(50, 50), corner(10, 50)});
    const PathData closedSq = tc::expr::buildPath(sq, true), openSq = tc::expr::buildPath(sq, false);
    for (const PathData* s : {&closedSq, &openSq}) {
        CHECK(tc::expr::fillCoverage(s, 30, 30, 1) == 1.0f);
        CHECK(tc::expr::fillCoverage(s, 5, 30, 1) == 0.0f);
        CHECK(tc::expr::fillCoverage(s, 10, 30, 1) == 0.5f);  // on the edge
        CHECK(tc::expr::fillCoverage(s, 10.25, 30, 1) == 0.75f);
    }
    CHECK(tc::expr::fillCoverage(&openSq, 10.0, 30, 1) == 0.5f);  // the closing edge x = 10 too
    // Nonzero: a square inside a square, same direction: inside both is filled; opposite (a hole)
    // is not. A self-intersecting bow tie fills both lobes.
    const auto inner = points({corner(20, 20), corner(40, 20), corner(40, 40), corner(20, 40)});
    std::vector<double> both = sq;
    both.insert(both.end(), inner.begin(), inner.end());
    (void)both;
    const PathData bow = tc::expr::buildPath(points({corner(0, 0), corner(40, 40), corner(40, 0), corner(0, 40)}), true);
    CHECK(tc::expr::fillCoverage(&bow, 5, 20, 0) == 1.0f);
    CHECK(tc::expr::fillCoverage(&bow, 35, 20, 0) == 1.0f);
    CHECK(tc::expr::fillCoverage(&bow, 20, 35, 0) == 0.0f);
    // Signed distance: negative inside closed paths, unsigned for open ones.
    CHECK(tc::expr::signedDistance(&closedSq, 30, 30) == Approx(-20.0));
    CHECK(tc::expr::signedDistance(&closedSq, 70, 30) == Approx(20.0));
    CHECK(tc::expr::signedDistance(&line, 50, 300) == Approx(290.0));  // far: the unbounded search
    CHECK(std::isinf(tc::expr::signedDistance(nullptr, 0, 0)));
    // The grid answers the same as a brute-force search, everywhere around a curvy path.
    const PathData c = tc::expr::buildPath(circle(100, 100, 50), true);
    for (double y = 30; y < 170; y += 3.7)
        for (double x = 30; x < 170; x += 3.3) {
            double brute = INFINITY;
            for (const auto& g : c.segs) {
                const double vx = g.x1 - g.x0, vy = g.y1 - g.y0, wx = x - g.x0, wy = y - g.y0;
                const double t = std::clamp((wx * vx + wy * vy) / (vx * vx + vy * vy), 0.0, 1.0);
                brute = std::min(brute, std::hypot(wx - t * vx, wy - t * vy));
            }
            REQUIRE(c.distanceUnbounded(x, y) == Approx(brute).margin(1e-9));
            const double r = std::hypot(x - 100, y - 100);
            if (r < 49.5) REQUIRE(c.winding(x, y) != 0);
            if (r > 50.5) REQUIRE(c.winding(x, y) == 0);
        }
    // The cache: the same values give the same data.
    CHECK(tc::expr::pathData(sq, true) == tc::expr::pathData(sq, true));
    CHECK(tc::expr::pathData(sq, true) != tc::expr::pathData(sq, false));
}

#include <bit>
#include <cstdint>
#include <cstring>
#include <string>

#include "tc/expr/compile.h"
#include "tc/expr/jit.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

namespace {

using tc::core::Box2i;
using tc::graph::RenderContext;

// A curvy closed path across tile seams (x 200..320, y 150..300).
void setShape(tc::graph::Knob& k) {
    const std::vector<double> pts = points({{200, 150, 0, 0, 40, 30, 1, 0}, {330, 200, -20, -30, 10, 40, 1, 0}, {260, 300, 30, 0, -30, 0, 1, 0},
                                             {205, 240, 0, 20, 0, -20, 1, 0}});
    for (int i = 0; i < 4; ++i) k.insertPathPoint(i, std::span<const double>(pts).subspan(std::size_t(i) * 8, 8));
}

std::string firstMessage(const std::string& src) {
    const auto r = tc::expr::compile(src, {}, {.jit = false});
    return r.diagnostics.empty() ? std::string() : r.diagnostics[0].message;
}

}  // namespace

TEST_CASE("Path params in scripts: every function, both backends bit for bit, sampled = full", "[path][expr]") {
    const Box2i box{150, 100, 400, 340};
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(box);
    e.setClampAlpha(false);
    REQUIRE_FALSE(e.setSource("param path p \"Shape\";\nparam float w = 5.0;\n"
                        "vec2 m = path_at(p, fract(float(frame) * 0.1));\nvec2 tg = path_tangent(p, 0.3);\n"
                        "out.r = draw(p, w);\nout.g = fill(p, 2.0) + draw(p, 3.0, 1.0, 0.25, 0.6) * 0.5;\n"
                        "out.b = path_distance(p) * 0.01 + path_distance(p, m) + path_length(p) * 1e-4;\n"
                        "out.a = (length(vec2(float(x), float(y)) - m) < 6.0 ? 1.0 : 0.0) + tg.x;\n").hasErrors());
    tc::graph::Knob* k = e.knob("p");
    REQUIRE(k);
    CHECK(k->kind() == tc::graph::KnobKind::Path);
    CHECK(k->hints().typeName == "path");
    setShape(*k);
    k->setClosed(true);
    e.notifyChanged();
    std::vector<tc::image::ImageBuffer> out;
    for (const auto b : tc::expr::kJitAvailable ? std::vector{tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}
                                                : std::vector{tc::expr::Backend::Interpreter}) {
        e.setBackend(b);
        tc::render::TileCache cache(256ull << 20);
        tc::render::Evaluator ev(cache);
        out.push_back(ev.readRegion(&e, RenderContext{3.0}, box));
        // Sampled at step 3: exactly every third pixel of the full render.
        const auto s = ev.sampled(&e, RenderContext{3.0}, box, 3);
        for (int c = 0; c < 4; ++c)
            for (int y = s.bounds().y1; y < s.bounds().y2; ++y)
                for (int x = s.bounds().x1; x < s.bounds().x2; ++x)
                    if (std::bit_cast<std::uint32_t>(s.at(c, x, y)) != std::bit_cast<std::uint32_t>(out.back().at(c, x * 3, y * 3)))
                        FAIL("sampled differs at " << x * 3 << "," << y * 3);
    }
    for (std::size_t i = 1; i < out.size(); ++i)
        for (int c = 0; c < 4; ++c)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x)
                    if (std::bit_cast<std::uint32_t>(out[0].at(c, x, y)) != std::bit_cast<std::uint32_t>(out[i].at(c, x, y)))
                        FAIL("JIT differs at " << x << "," << y << " channel " << c);
    const auto& img = out[0];
    // The stroke along the first point, the fill inside, nothing far outside.
    CHECK(img.at(0, 200, 150) == 1.0f);
    CHECK(img.at(1, 260, 230) >= 1.0f);
    CHECK(img.at(0, 380, 330) == 0.0f);
    CHECK(img.at(1, 380, 330) == 0.0f);
    // The same values as the path functions on the host.
    std::vector<double> v(static_cast<std::size_t>(k->components()));
    k->values(3.0, v);
    const auto data = tc::expr::pathData(v, true);
    CHECK(img.at(0, 250, 180) == tc::expr::drawCoverage(data.get(), 250.5f, 180.5f, 5.0f, 1.0f, 0.0f, 1.0f));
}

TEST_CASE("Path params: animated points change the pixels and the hash per frame", "[path][expr]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 200, 100});
    REQUIRE(e.setSource("param path p;\nout = vec4(draw(p, 4.0));").empty());
    tc::graph::Knob* k = e.knob("p");
    k->insertPathPoint(0, corner(10, 50));
    k->insertPathPoint(1, corner(190, 50));
    k->setKey(1.0, 1, 20.0);   // point 0's y: 20 at frame 1, 80 at frame 11
    k->setKey(11.0, 1, 80.0);
    k->setKey(1.0, 9, 20.0);   // point 1's y
    k->setKey(11.0, 9, 80.0);
    e.notifyChanged();
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    CHECK(ev.sample(e, RenderContext{1.0}, 100, 20, "rgba.red") == 1.0f);
    CHECK(ev.sample(e, RenderContext{11.0}, 100, 80, "rgba.red") == 1.0f);
    CHECK(ev.sample(e, RenderContext{11.0}, 100, 20, "rgba.red") == 0.0f);
    tc::core::Hasher a, b;
    e.hashParams(a, RenderContext{1.0});
    e.hashParams(b, RenderContext{11.0});
    CHECK(a.value() != b.value());
    // Recompiling keeps the drawn path; an empty path draws nothing.
    REQUIRE(e.setSource("param path p;\nout = vec4(draw(p, 6.0));").empty());
    CHECK(e.knob("p")->pathPoints() == 2);
    REQUIRE(e.setSource("param path q;\nout = vec4(draw(q, 6.0));").empty());
    CHECK(ev.sample(e, RenderContext{1.0}, 100, 50, "rgba.red") == 0.0f);
}

TEST_CASE("Path params: messages", "[path][expr]") {
    CHECK(firstMessage("param path p;\nout = vec4(p);").find("'p' is a path, not a value") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(draw(p));").find("'draw' is draw(p, width)") != std::string::npos);
    CHECK(firstMessage("param float p = 1.0;\nout = vec4(draw(p, 2.0));").find("takes a path param first") != std::string::npos);
    CHECK(firstMessage("param path p = 1.0;\nout = vec4(0.0);").find("a path param has no array length, range or default") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(p@(3));").find("is a path") != std::string::npos);
    CHECK(firstMessage("param path p;\nfloat draw = 1.0;\nout = vec4(draw);").find("is a function") != std::string::npos);
    CHECK(firstMessage("float path = 1.0;\nout = vec4(path);").find("is a type") != std::string::npos);
    CHECK(firstMessage("param path p;\nout.rg = path_at(p, 0.5) + path_tangent(p, 1) * path_length(p);").empty());
}

#include <catch2/benchmark/catch_benchmark.hpp>

TEST_CASE("Paths 1080p: stroke, fill, write-on and path_at of a 50-point path", "[!benchmark][path][expr]") {
    // A closed wavy loop over most of the frame: 50 smooth points.
    std::vector<double> pts;
    for (int i = 0; i < 50; ++i) {
        const double a = 2 * 3.14159265358979 * i / 50, r = 400 + 60 * std::sin(a * 7);
        const double x = 960 + r * std::cos(a), y = 540 + 0.9 * r * std::sin(a);
        const double tx = -std::sin(a) * 25, ty = std::cos(a) * 25;
        for (double v : {x, y, -tx, -ty, tx, ty, 1.0, 0.0}) pts.push_back(v);
    }
    BENCHMARK("build the path data (flatten + grid, uncached)") { return tc::expr::buildPath(pts, true).segs.size(); };
    const Box2i hd{0, 0, 1920, 1080};
    tc::graph::Graph g;
    struct Case {
        const char* name;
        const char* src;
    };
    const Case cases[] = {
        {"stroke", "param path p;\nparam int gen;\nout = vec4(draw(p, 6.0));"},
        {"fill", "param path p;\nparam int gen;\nout = vec4(fill(p, 1.5));"},
        {"write-on", "param path p;\nparam int gen;\nout = vec4(draw(p, 6.0, 1.0, 0.2, 0.7));"},
        {"distance", "param path p;\nparam int gen;\nout = vec4(path_distance(p) * 0.01);"},
        {"path_at (a dot moving along)", "param path p;\nparam int gen;\nvec2 m = path_at(p, fract(float(frame) * 0.01));\n"
                                         "out = vec4(length(vec2(float(x), float(y)) - m) < 20.0 ? 1.0 : 0.0);"},
    };
    int gen = 0;
    for (const int threads : {1, 0}) {
        tc::render::TileCache cache(1ull << 30);
        tc::render::Evaluator ev(cache, tc::render::EvaluatorOptions{threads});
        for (const Case& c : cases) {
            auto& e = g.create<tc::nodes::Expression>();
            e.setFormat(hd);
            REQUIRE(e.setSource(c.src).empty());
            tc::graph::Knob* k = e.knob("p");
            for (int i = 0; i < 50; ++i) k->insertPathPoint(i, std::span<const double>(pts).subspan(std::size_t(i) * 8, 8));
            k->setClosed(true);
            BENCHMARK(std::string(c.name) + (threads == 1 ? ", 1 thread" : ", all threads")) {
                e.setParam("gen", {double(++gen)});
                return ev.readRegion(&e, RenderContext{1.0}, hd).at(0, 10, 10);
            };
        }
    }
}

#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"

TEST_CASE("Path params: scenes save and load the points, keys, closed and smooth flags; undo restores edits", "[path][scene]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 400, 400});
    REQUIRE(e.setSource("param path p;\nout = vec4(draw(p, 4.0), fill(p), 0.0, 1.0);").empty());
    tc::graph::Knob* k = e.knob("p");
    setShape(*k);
    k->setClosed(true);
    k->setSmooth(2, false);
    k->setKey(1.0, 0, 200.0);
    k->setKey(10.0, 0, 230.0);
    e.notifyChanged();
    const std::string text = tc::scene::save(g);
    tc::graph::Graph g2;
    const auto r = tc::scene::load(text, g2);
    CHECK(r.warnings.empty());
    auto* e2 = dynamic_cast<tc::nodes::Expression*>(g2.find(e.name()));
    REQUIRE(e2);
    const tc::graph::Knob* k2 = e2->knob("p");
    CHECK(k2->pathPoints() == 4);
    CHECK(k2->closed());
    CHECK(!k2->smooth(2));
    CHECK(k2->value(5.0, 0) == k->value(5.0, 0));
    CHECK(tc::scene::save(g2) == text);
    tc::render::TileCache c1(64ull << 20), c2(64ull << 20);
    tc::render::Evaluator ev1(c1), ev2(c2);
    CHECK(ev1.sample(e, RenderContext{4.0}, 260, 230, "rgba.green") == ev2.sample(*e2, RenderContext{4.0}, 260, 230, "rgba.green"));

    // Undo: adding and removing points and closing are steps like any edit.
    tc::scene::History h(g);
    h.begin("Add point");
    e.aboutToChange();
    const double pt[8] = {300, 350, 0, 0, 0, 0, 1, 0};
    k->insertPathPoint(4, pt);
    e.notifyChanged();
    h.end();
    h.begin("Open");
    e.aboutToChange();
    k->setClosed(false);
    e.notifyChanged();
    h.end();
    CHECK(e.knob("p")->pathPoints() == 5);
    REQUIRE(h.undo());
    CHECK(e.knob("p")->closed());
    REQUIRE(h.undo());
    CHECK(e.knob("p")->pathPoints() == 4);
    REQUIRE(h.redo());
    CHECK(e.knob("p")->pathPoints() == 5);
}

#include "tc/core/json.h"

namespace {
// A point with a width factor and a feather.
std::vector<double> styled(double x, double y, double width, double feather) { return {x, y, 0, 0, 0, 0, width, feather}; }
tc::expr::StrokeStyle hard(double width, tc::expr::StrokeCap cap = tc::expr::StrokeCap::Round, tc::expr::StrokeJoin join = tc::expr::StrokeJoin::Round) {
    tc::expr::StrokeStyle s;
    s.w0 = s.w1 = width;
    s.softness = 0.0;
    s.cap = cap;
    s.join = join;
    return s;
}
}  // namespace

TEST_CASE("Paths: caps, joins, per-point width and taper", "[path]") {
    using tc::expr::StrokeCap;
    using tc::expr::StrokeJoin;
    const PathData line = tc::expr::buildPath(points({corner(0, 10), corner(100, 10)}), false);
    auto cov = [](const PathData& p, double x, double y, const tc::expr::StrokeStyle& s) { return tc::expr::drawCoverage(&p, x, y, s); };
    // Caps (width 4: radius 2). Round: a disc at the end; butt: cut at the end; square: 2 beyond.
    CHECK(cov(line, -1.5, 10, hard(4)) == 1.0f);
    CHECK(cov(line, -1.5, 11.5, hard(4)) == 0.0f);
    CHECK(cov(line, -1.0, 10, hard(4, StrokeCap::Butt)) == 0.0f);
    CHECK(cov(line, 1.0, 11.5, hard(4, StrokeCap::Butt)) == 1.0f);
    CHECK(cov(line, -1.5, 11.5, hard(4, StrokeCap::Square)) == 1.0f);
    CHECK(cov(line, -2.5, 10, hard(4, StrokeCap::Square)) == 0.0f);
    CHECK(cov(line, 101.5, 8.5, hard(4, StrokeCap::Square)) == 1.0f);
    // Write-on ends are capped too.
    tc::expr::StrokeStyle part = hard(4, StrokeCap::Butt);
    part.t0 = 0.5;
    CHECK(cov(line, 49.0, 10, part) == 0.0f);
    CHECK(cov(line, 51.0, 10, part) == 1.0f);
    // Joins at a right-angle corner (width 10): round misses the outer corner, miter fills it,
    // bevel cuts it flat.
    const PathData bend = tc::expr::buildPath(points({corner(0, 0), corner(50, 0), corner(50, 50)}), false);
    REQUIRE(bend.corners.size() == 1);
    CHECK(cov(bend, 54, -4, hard(10)) == 0.0f);
    CHECK(cov(bend, 54, -4, hard(10, StrokeCap::Round, StrokeJoin::Miter)) == 1.0f);
    CHECK(cov(bend, 54, -4, hard(10, StrokeCap::Round, StrokeJoin::Bevel)) == 0.0f);
    CHECK(cov(bend, 51.5, -1.5, hard(10, StrokeCap::Round, StrokeJoin::Bevel)) == 1.0f);
    CHECK(cov(bend, 45, 3, hard(10, StrokeCap::Round, StrokeJoin::Bevel)) == 1.0f);  // the inner side as before
    // A sharp corner past the miter limit falls back to a bevel.
    const PathData spike = tc::expr::buildPath(points({corner(0, 0), corner(50, 0), corner(0, 2)}), false);
    CHECK(cov(spike, 58, 0.2, hard(10, StrokeCap::Round, StrokeJoin::Miter)) == 0.0f);
    // Smooth curves have no corners (their joins stay round).
    CHECK(tc::expr::buildPath(circle(100, 100, 50), true).corners.empty());
    // Per-point width factors (1 at the start, 3 at the end): at the middle twice the width.
    const PathData wide = tc::expr::buildPath(points({styled(0, 10, 1, 0), styled(100, 10, 3, 0)}), false);
    CHECK(cov(wide, 50, 13.9, hard(4)) == 1.0f);
    CHECK(cov(wide, 50, 14.1, hard(4)) == 0.0f);
    // Taper: 2 at the start to 6 at the end (4 in the middle), times the factors.
    tc::expr::StrokeStyle taper = hard(2);
    taper.w1 = 6;
    CHECK(cov(line, 50, 11.9, taper) == 1.0f);
    CHECK(cov(line, 50, 12.1, taper) == 0.0f);
    CHECK(cov(line, 95, 12.7, taper) == 1.0f);
}

TEST_CASE("Paths: feather fades fill outward (or inward when negative), interpolated between points", "[path]") {
    auto sq = [](double f0, double f1) {
        return tc::expr::buildPath(points({styled(10, 10, 1, f0), styled(50, 10, 1, f0), styled(50, 50, 1, f1), styled(10, 50, 1, f1)}), true);
    };
    const PathData out = sq(10, 10), in = sq(-10, -10), mixed = sq(0, 20);
    CHECK(tc::expr::fillCoverage(&out, 30, 30, 1) == 1.0f);
    CHECK(tc::expr::fillCoverage(&out, 55, 30, 1) == 0.5f);  // 5 of 10 outside: smoothstep(0.5)
    CHECK(tc::expr::fillCoverage(&out, 61, 30, 1) == 0.0f);
    CHECK(tc::expr::fillCoverage(&in, 55, 30, 1) == 0.0f);
    CHECK(tc::expr::fillCoverage(&in, 45, 30, 1) == 0.5f);  // 5 of 10 inside
    CHECK(tc::expr::fillCoverage(&in, 30, 30, 1) == 1.0f);
    // Feather 0 at the bottom, 20 at the top: the bottom edge stays sharp (softness only), the
    // top fades over ~20.
    CHECK(tc::expr::fillCoverage(&mixed, 30, 5, 1) == 0.0f);
    CHECK(tc::expr::fillCoverage(&mixed, 30, 60, 1) > 0.2f);
    // Falloffs: 2 of 10 outside is 0.8 linear, smoothstep(0.8) = 0.896, smootherstep(0.8) = 0.94208.
    using tc::expr::FeatherFalloff;
    CHECK(tc::expr::fillCoverage(&out, 52, 30, 1, false, FeatherFalloff::Linear) == Approx(0.8));
    CHECK(tc::expr::fillCoverage(&out, 52, 30, 1, false, FeatherFalloff::Smooth) == Approx(0.896));
    CHECK(tc::expr::fillCoverage(&out, 52, 30, 1, false, FeatherFalloff::Smoother) == Approx(0.94208));
    CHECK(tc::expr::fillCoverage(&in, 48, 30, 1, false, FeatherFalloff::Linear) == Approx(0.2));  // 2 of 10 inside
    CHECK(tc::expr::fillCoverage(&out, 55, 30, 1, false, FeatherFalloff::Smoother) == 0.5f);
}

TEST_CASE("Paths in scripts: caps, joins, taper, messages; old 6-number scenes load", "[path][expr]") {
    CHECK(firstMessage("param path p;\nout = vec4(draw(p, 4.0, 1.0, butt, miter) + draw(p, taper(1.0, 8.0), 0.5, 0.0, 1.0, square));").empty());
    CHECK(firstMessage("param path p;\nout = vec4(draw(p, 4.0, butt, square));").find("draw takes one cap") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(draw(p, 4.0, butt, 1.0));").find("come after its numbers") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(draw(p, taper(1.0)));").find("taper(start, end)") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(fill(p, 1.0, linear) + fill(p, smoother, evenodd) + fill(p, nonzero, smooth));").empty());
    CHECK(firstMessage("param path p;\nout = vec4(fill(p, linear, smooth));").find("fill takes one feather falloff") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(fill(p, linear, 1.0));").find("come after its numbers") != std::string::npos);
    // Both backends, bit for bit.
    const Box2i box{0, 0, 300, 300};
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(box);
    e.setClampAlpha(false);
    REQUIRE(e.setSource("param path p;\nout.r = draw(p, taper(2.0, 12.0), 1.0, butt, miter);\nout.g = draw(p, 6.0, 1.0, 0.1, 0.8, square, bevel);\n"
                        "out.b = fill(p, 1.5);\nout.a = fill(p, 1.0, evenodd, linear) + fill(p, smoother);").empty());
    tc::graph::Knob* k = e.knob("p");
    const auto pts = points({styled(40, 40, 1, 8), styled(260, 60, 2, -6), styled(150, 250, 0.5, 0), styled(60, 200, 1, 12)});
    for (int i = 0; i < 4; ++i) k->insertPathPoint(i, std::span<const double>(pts).subspan(std::size_t(i) * 8, 8));
    k->setClosed(true);
    e.notifyChanged();
    std::vector<tc::image::ImageBuffer> out;
    for (const auto b : tc::expr::kJitAvailable ? std::vector{tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}
                                                : std::vector{tc::expr::Backend::Interpreter}) {
        e.setBackend(b);
        tc::render::TileCache cache(64ull << 20);
        tc::render::Evaluator ev(cache);
        out.push_back(ev.readRegion(&e, RenderContext{1.0}, box));
    }
    for (std::size_t i = 1; i < out.size(); ++i)
        for (int c = 0; c < 4; ++c)
            for (int y = 0; y < 300; ++y)
                for (int x = 0; x < 300; ++x)
                    if (std::bit_cast<std::uint32_t>(out[0].at(c, x, y)) != std::bit_cast<std::uint32_t>(out[i].at(c, x, y)))
                        FAIL("JIT differs at " << x << "," << y);
    CHECK(out[0].at(0, 40, 40) == 1.0f);
    // A scene saved before width and feather (6 numbers per point): width 1, feather 0, keys kept.
    tc::graph::Graph old;
    auto& o = old.create<tc::nodes::Expression>();
    old.rename(o, "o");
    REQUIRE(o.setSource("param path p;\nout = vec4(draw(p, 4.0));").empty());
    std::string error;
    tc::core::Json scene = tc::core::Json::parse(tc::scene::save(old), error);
    REQUIRE(error.empty());
    tc::core::Json param = tc::core::Json::object();
    param.set("closed", false);
    tc::core::Json value = tc::core::Json::array(), keys = tc::core::Json::array();
    for (double v : {10.0, 20.0, 0.0, 0.0, 5.0, 0.0, 90.0, 20.0, -5.0, 0.0, 0.0, 0.0}) value.push(tc::core::Json(v));
    for (int c = 0; c < 12; ++c) {
        tc::core::Json list = tc::core::Json::array();
        if (c == 1) {  // point 0's y keyed
            list.push(tc::core::Json(tc::core::Json::Array{1.0, 20.0, std::string("linear")}));
            list.push(tc::core::Json(tc::core::Json::Array{11.0, 40.0, std::string("linear")}));
        }
        keys.push(std::move(list));
    }
    param.set("value", std::move(value));
    param.set("keys", std::move(keys));
    tc::core::Json params = tc::core::Json::object();
    params.set("p", std::move(param));
    scene.asObject();
    for (auto& [key, val] : scene.asObject())
        if (key == "nodes") val.asArray()[0].set("params", params);
    tc::graph::Graph g2;
    const auto r = tc::scene::load(scene.dump(), g2);
    CHECK(r.warnings.empty());
    auto* o2 = dynamic_cast<tc::nodes::Expression*>(g2.find("o"));
    REQUIRE(o2);
    const tc::graph::Knob* k2 = o2->knob("p");
    REQUIRE(k2->pathPoints() == 2);
    CHECK(k2->value(1.0, 6) == 1.0);   // width
    CHECK(k2->value(1.0, 7) == 0.0);   // feather
    CHECK(k2->value(6.0, 1) == 30.0);  // the key on point 0's y kept
    CHECK(k2->value(1.0, 8) == 90.0);  // point 1's x
}

TEST_CASE("Path knobs: shapes (runs of points) follow inserts and removes; closed per shape", "[path][knob]") {
    tc::graph::Knob k("p", tc::graph::KnobKind::Path, {});
    CHECK(k.shapes().empty());
    CHECK(!k.closed());
    for (int i = 0; i < 3; ++i) k.insertPathPoint(i, corner(i, 0));
    REQUIRE(k.shapes().size() == 1);
    CHECK(k.shapes()[0].points == 3);
    k.insertPathPoint(3, corner(0, 10), true);  // a new shape at the end
    k.insertPathPoint(4, corner(1, 10));        // joins it
    REQUIRE(k.shapes().size() == 2);
    CHECK(k.shapes()[1].points == 2);
    CHECK(k.shapeOf(2) == 0);
    CHECK(k.shapeOf(3) == 1);
    CHECK(k.shapeStart(1) == 3);
    k.insertPathPoint(3, corner(3, 0));  // after point 2: joins shape 0 (the point before it)
    CHECK(k.shapes()[0].points == 4);
    CHECK(k.shapeStart(1) == 4);
    k.insertPathPoint(2, corner(9, 9), true);  // in the middle: splits shape 0 into 2 + 3
    REQUIRE(k.shapes().size() == 3);
    CHECK(k.shapes()[0].points == 2);
    CHECK(k.shapes()[1].points == 3);
    CHECK(k.shapes()[2].points == 2);
    k.setClosed(1, true);
    CHECK(!k.closed(0));
    CHECK(k.closed(1));
    CHECK(!k.closed(5));
    // Removing a shape's points removes it.
    k.removePathPoint(5);
    k.removePathPoint(5);
    CHECK(k.shapes().size() == 2);
    CHECK(k.pathPoints() == 5);
    CHECK_THROWS(k.setShapes({{2, false}, {2, true}}));
    k.setShapes({{1, true}, {0, false}, {4, false}});  // empty shapes dropped
    REQUIRE(k.shapes().size() == 2);
    CHECK(k.closed(0));
    k.setClosed(false);
    CHECK(!k.closed(0));
}

namespace {
std::vector<double> square(double x1, double y1, double x2, double y2, bool reversed = false) {
    return reversed ? points({corner(x1, y1), corner(x1, y2), corner(x2, y2), corner(x2, y1)})
                    : points({corner(x1, y1), corner(x2, y1), corner(x2, y2), corner(x1, y2)});
}
std::vector<double> concat(std::vector<double> a, const std::vector<double>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}
}  // namespace

TEST_CASE("Paths with several shapes: fill rules and holes, strokes per shape, lengths end to end, shape indices", "[path]") {
    using tc::expr::ShapeSpec;
    const std::vector<ShapeSpec> twoClosed{{4, true}, {4, true}};
    // An outer square and an inner one the same way round: nonzero fills the inner one too,
    // even-odd makes it a hole; reversed, nonzero makes it a hole as well.
    const auto same = tc::expr::buildPath(concat(square(0, 0, 100, 100), square(25, 25, 75, 75)), twoClosed);
    const auto rev = tc::expr::buildPath(concat(square(0, 0, 100, 100), square(25, 25, 75, 75, true)), twoClosed);
    CHECK(same.shapes.size() == 2);
    CHECK(same.closed);
    CHECK(tc::expr::fillCoverage(&same, 50.5, 50.5, 0.0) == 1.0f);
    CHECK(tc::expr::fillCoverage(&same, 50.5, 50.5, 0.0, true) == 0.0f);
    CHECK(tc::expr::fillCoverage(&same, 10.5, 50.5, 0.0, true) == 1.0f);
    CHECK(tc::expr::fillCoverage(&rev, 50.5, 50.5, 0.0) == 0.0f);
    CHECK(tc::expr::fillCoverage(&rev, 10.5, 50.5, 0.0) == 1.0f);
    CHECK(tc::expr::signedDistance(&rev, 10.5, 50.5) < 0.0f);  // every shape closed: signed
    CHECK(tc::expr::signedDistance(&rev, 50.5, 50.5) > 0.0f);  // in the hole: outside
    // Two open lines (0, 0)-(100, 0) and (0, 50)-(100, 50).
    const std::vector<ShapeSpec> twoOpen{{2, false}, {2, false}};
    const auto lines = tc::expr::buildPath(points({corner(0, 0), corner(100, 0), corner(0, 50), corner(100, 50)}), twoOpen);
    CHECK(!lines.closed);
    CHECK(lines.length == Approx(200.0));
    CHECK(lines.closings.size() == 2);
    // No stroke joins the shapes ((100, 0) -> (0, 50) passes (50, 25)).
    CHECK(tc::expr::drawCoverage(&lines, 50.0, 25.0, hard(8.0)) == 0.0f);
    CHECK(tc::expr::drawCoverage(&lines, 50.0, 50.0, hard(8.0)) == 1.0f);
    // Each shape's ends get the cap.
    CHECK(tc::expr::drawCoverage(&lines, -2.0, 50.0, hard(8.0)) == 1.0f);
    CHECK(tc::expr::drawCoverage(&lines, -2.0, 50.0, hard(8.0, tc::expr::StrokeCap::Butt)) == 0.0f);
    CHECK(tc::expr::drawCoverage(&lines, 102.0, 0.0, hard(8.0, tc::expr::StrokeCap::Butt)) == 0.0f);
    CHECK(tc::expr::drawCoverage(&lines, 102.0, 0.0, hard(8.0, tc::expr::StrokeCap::Square)) == 1.0f);
    // Write-on runs through the shapes end to end: the first half is the first line.
    tc::expr::StrokeStyle half = hard(8.0);
    half.t1 = 0.5;
    CHECK(tc::expr::drawCoverage(&lines, 50.0, 0.0, half) == 1.0f);
    CHECK(tc::expr::drawCoverage(&lines, 50.0, 50.0, half) == 0.0f);
    // Positions: end to end, or along one shape (indices clamp).
    float pos[2];
    tc::expr::pointAt(&lines, 0.75, pos);
    CHECK(pos[0] == Approx(50.0f));
    CHECK(pos[1] == Approx(50.0f));
    tc::expr::pointAt(&lines, 0.5, pos, 0);
    CHECK(pos[0] == Approx(50.0f));
    CHECK(pos[1] == Approx(0.0f));
    tc::expr::pointAt(&lines, 0.25, pos, 7);
    CHECK(pos[0] == Approx(25.0f));
    CHECK(pos[1] == Approx(50.0f));
    tc::expr::pointAt(&lines, 1.25, pos, 1);  // an open shape clamps
    CHECK(pos[0] == Approx(100.0f));
    // A closed shape wraps.
    tc::expr::pointAt(&same, 1.125, pos, 1);
    CHECK(pos[0] == Approx(50.0f));
    CHECK(pos[1] == Approx(25.0f));
    // One shape in the list = the old single path, the same segments.
    const auto one = tc::expr::buildPath(circle(50, 50, 30), std::vector<ShapeSpec>{{4, true}});
    const auto old = tc::expr::buildPath(circle(50, 50, 30), true);
    CHECK(one.segs.size() == old.segs.size());
    CHECK(one.length == old.length);
}

TEST_CASE("Path params with several shapes in scripts: p.shapes, shape indices, evenodd, both backends; scenes and undo", "[path][expr][scene]") {
    const Box2i box{0, 0, 120, 120};
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(box);
    e.setClampAlpha(false);
    REQUIRE_FALSE(e.setSource("param path p;\n"
                              "out.r = fill(p, 0.0);\nout.g = fill(p, 0.0, evenodd);\n"
                              "out.b = float(p.shapes) + path_length(p, 1) * 0.001 + path_length(p) * 1e-6;\n"
                              "vec2 m = path_at(p, 0.5, 1);\nvec2 tg = path_tangent(p, 0.1, 0);\n"
                              "out.a = m.x + m.y * 1000.0 + tg.x * 0.25;\n").hasErrors());
    const std::vector<double> pts = concat(square(10, 10, 110, 110), square(35, 35, 85, 85));
    const std::vector<tc::graph::PathShape> shapes{{4, true}, {4, true}};
    e.setParamPath("p", pts, std::nullopt, &shapes);
    REQUIRE(e.knob("p")->shapes().size() == 2);
    std::vector<tc::image::ImageBuffer> out;
    for (const auto b : tc::expr::kJitAvailable ? std::vector{tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}
                                                : std::vector{tc::expr::Backend::Interpreter}) {
        e.setBackend(b);
        tc::render::TileCache cache(64ull << 20);
        tc::render::Evaluator ev(cache);
        out.push_back(ev.readRegion(&e, RenderContext{1.0}, box));
    }
    for (std::size_t i = 1; i < out.size(); ++i)
        for (int c = 0; c < 4; ++c)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x)
                    if (std::bit_cast<std::uint32_t>(out[0].at(c, x, y)) != std::bit_cast<std::uint32_t>(out[i].at(c, x, y)))
                        FAIL("JIT differs at " << x << "," << y << " channel " << c);
    const auto& img = out[0];
    CHECK(img.at(0, 60, 60) == 1.0f);  // nonzero: the inner square is filled
    CHECK(img.at(1, 60, 60) == 0.0f);  // even-odd: a hole
    CHECK(img.at(1, 20, 60) == 1.0f);
    CHECK(img.at(2, 5, 5) == Approx(2.0f + 0.2f + 600e-6f));
    CHECK(img.at(3, 5, 5) == Approx(85.0f + 85.0f * 1000.0f + 0.25f));  // half of the inner square: its far corner
    CHECK(firstMessage("param path p;\nout = vec4(float(p.count));").find("it has .shapes") != std::string::npos);
    CHECK(firstMessage("param path p;\nout = vec4(path_at(p, 0.5, 1.5).x);").find("argument") != std::string::npos);

    // Scenes keep the shapes; undo restores them.
    const std::string text = tc::scene::save(g);
    CHECK(text.find("\"shapes\"") != std::string::npos);
    tc::graph::Graph g2;
    const auto r = tc::scene::load(text, g2);
    CHECK(r.warnings.empty());
    auto* e2 = dynamic_cast<tc::nodes::Expression*>(g2.find(e.name()));
    REQUIRE(e2);
    CHECK(e2->knob("p")->shapes() == shapes);
    CHECK(tc::scene::save(g2) == text);
    tc::scene::History h(g);
    h.begin("Open shape 2");
    e.aboutToChange();
    e.knob("p")->setClosed(1, false);
    e.notifyChanged();
    h.end();
    h.begin("Remove shape 2");
    e.aboutToChange();
    for (int i = 0; i < 4; ++i) e.knob("p")->removePathPoint(4);
    e.notifyChanged();
    h.end();
    CHECK(e.knob("p")->shapes().size() == 1);
    REQUIRE(h.undo());
    REQUIRE(e.knob("p")->shapes().size() == 2);
    CHECK(!e.knob("p")->closed(1));
    REQUIRE(h.undo());
    CHECK(e.knob("p")->closed(1));
}
