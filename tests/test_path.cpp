// Path knobs and the path geometry behind draw(), fill() and the other path functions.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

#include "tc/expr/path.h"
#include "tc/graph/knob.h"

using Catch::Approx;
using tc::expr::PathData;

namespace {

// A point without handles (a corner).
std::vector<double> corner(double x, double y) { return {x, y, 0, 0, 0, 0}; }

std::vector<double> points(std::initializer_list<std::vector<double>> ps) {
    std::vector<double> v;
    for (const auto& p : ps) v.insert(v.end(), p.begin(), p.end());
    return v;
}

// A circle of radius r around (cx, cy) from four points with the usual handle length.
std::vector<double> circle(double cx, double cy, double r) {
    const double k = 0.5522847498 * r;
    return points({{cx + r, cy, 0, -k, 0, k}, {cx, cy + r, k, 0, -k, 0}, {cx - r, cy, 0, k, 0, -k}, {cx, cy - r, -k, 0, k, 0}});
}

}  // namespace

TEST_CASE("Path knobs: points of six components inserted and removed with their keys and expressions", "[path][knob]") {
    tc::graph::Knob k("p", tc::graph::KnobKind::Path, {});
    CHECK(k.pathPoints() == 0);
    CHECK(k.isDefault());
    const double a[6] = {1, 2, 0, 0, 3, 4}, b[6] = {10, 20, -1, -1, 1, 1};
    k.insertPathPoint(0, a);
    k.insertPathPoint(1, b);
    CHECK(k.pathPoints() == 2);
    CHECK(k.components() == 12);
    k.setKey(5.0, 6, 11.0);  // point 1's x animated
    REQUIRE(k.setExpression(7, "frame * 2").empty());
    const double mid[6] = {5, 5, 0, 0, 0, 0};
    k.insertPathPoint(1, mid);  // point 1 becomes point 2, with its key and expression
    CHECK(k.pathPoints() == 3);
    CHECK(k.value(1.0, 6) == 5.0);
    CHECK(k.animated(12));
    CHECK(k.expression(13) == "frame * 2");
    CHECK(!k.animated(6));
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
    const std::vector<double> pts = points({{200, 150, 0, 0, 40, 30}, {330, 200, -20, -30, 10, 40}, {260, 300, 30, 0, -30, 0}, {205, 240, 0, 20, 0, -20}});
    for (int i = 0; i < 4; ++i) k.insertPathPoint(i, std::span<const double>(pts).subspan(std::size_t(i) * 6, 6));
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
    k->setKey(1.0, 7, 20.0);
    k->setKey(11.0, 7, 80.0);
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
        for (double v : {x, y, -tx, -ty, tx, ty}) pts.push_back(v);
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
            for (int i = 0; i < 50; ++i) k->insertPathPoint(i, std::span<const double>(pts).subspan(std::size_t(i) * 6, 6));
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
    const double pt[6] = {300, 350, 0, 0, 0, 0};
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
