// Disabled Expression nodes: the first input passes through unchanged; without one, black rgba.
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

Expression& script(tc::graph::Graph& g, const std::string& src, const char* name = nullptr) {
    auto& e = g.create<Expression>();
    if (name) g.rename(e, name);
    e.setFormat(Box2i{0, 0, 300, 280});
    const auto& d = e.setSource(src);
    for (const auto& i : d) REQUIRE(i.severity != tc::expr::Diagnostic::Severity::Error);
    return e;
}

// Every channel of `node` over `box` as one flat list (channel by channel).
std::vector<float> pixels(tc::render::Evaluator& ev, const tc::graph::Node& node, const Box2i& box, int step = 1) {
    std::vector<float> out;
    const RenderContext ctx{1.0};
    const auto img = step == 1 ? ev.readRegion(&node, ctx, box) : ev.sampled(&node, ctx, box, step);
    const Box2i b = img.bounds();
    for (int c = 0; c < static_cast<int>(img.channels().size()); ++c)
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) out.push_back(img.at(c, x, y));
    return out;
}

// A plate with rgba and a layer, varying per pixel, across tile seams.
const char* kPlate = "out = vec4(float(x) * 0.01, float(y) * 0.02, 0.3, 0.5); out.depth.Z = float(x + y);";

}  // namespace

TEST_CASE("Disabled Expression: the first input passes through", "[disable][expr][node]") {
    tc::graph::Graph g;
    auto& plate = script(g, kPlate);
    auto& grade = script(g, "input src;\nparam float gain = 2.0;\nout.rgb = src(x, y).rgb * gain;\nout.extra.v = 1.0;");
    grade.setInput("src", &plate);
    tc::render::TileCache cache{256ull << 20};
    tc::render::Evaluator ev{cache};
    const RenderContext ctx{1.0};
    const Box2i all{0, 0, 300, 280};
    const auto on = pixels(ev, grade, all);
    CHECK_FALSE(grade.disabled());

    grade.setDisabled(true);
    CHECK(grade.disabled());
    CHECK(grade.getChannels(ctx) == plate.getChannels(ctx));  // no extra.v
    CHECK(grade.getRegionOfDefinition(ctx) == plate.getRegionOfDefinition(ctx));
    CHECK(pixels(ev, grade, all) == pixels(ev, plate, all));
    CHECK(pixels(ev, grade, all, 2) == pixels(ev, plate, all, 2));

    // A reader of the disabled node sees the plate (fused, interleaved or not).
    auto& reader = script(g, "input src;\nout.rgb = src(x, y).rgb + 0.25;");
    reader.setInput("src", &grade);
    auto& direct = script(g, "input src;\nout.rgb = src(x, y).rgb + 0.25;");
    direct.setInput("src", &plate);
    CHECK(pixels(ev, reader, all) == pixels(ev, direct, all));
    CHECK(pixels(ev, reader, all, 4) == pixels(ev, direct, all, 4));

    grade.setDisabled(false);
    CHECK(pixels(ev, grade, all) == on);
}

TEST_CASE("Disabled Expression: no first input gives black rgba", "[disable][expr][node]") {
    tc::graph::Graph g;
    tc::render::TileCache cache{256ull << 20};
    tc::render::Evaluator ev{cache};
    const RenderContext ctx{1.0};
    const Box2i all{0, 0, 300, 280};

    SECTION("a generator") {
        auto& gen = script(g, "out = vec4(1.0, 0.5, 0.25, 1.0); out.depth.Z = 3.0;");
        gen.setDisabled(true);
        CHECK(gen.getChannels(ctx) == tc::image::rgbaChannels());
        CHECK(gen.getRegionOfDefinition(ctx) == all);
        for (float v : pixels(ev, gen, all)) REQUIRE(v == 0.0f);
        for (float v : pixels(ev, gen, all, 2)) REQUIRE(v == 0.0f);
    }
    SECTION("a required input left unconnected") {
        auto& grade = script(g, "input src;\nout = src(x, y) * 2.0;");
        CHECK(grade.missingInputs().size() == 1);
        grade.setDisabled(true);
        CHECK(grade.missingInputs().empty());
        CHECK(grade.getRegionOfDefinition(ctx) == all);
        for (float v : pixels(ev, grade, all)) REQUIRE(v == 0.0f);
    }
    SECTION("a scatter and a feedback script") {
        auto& plate = script(g, kPlate);
        auto& scatter = script(g, "input src;\nwrite(x + 3, y, src(x, y));");
        scatter.setInput("src", &plate);
        auto& fb = script(g, "input src;\nfeedback prev start 1;\nout = src(x, y) + prev(x, y, frame - 1);");
        fb.setInput("src", &plate);
        scatter.setDisabled(true);
        fb.setDisabled(true);
        CHECK(pixels(ev, scatter, all) == pixels(ev, plate, all));
        CHECK(pixels(ev, fb, all) == pixels(ev, plate, all));
    }
}

TEST_CASE("Disabled Expression: scenes and undo", "[disable][scene][undo]") {
    tc::graph::Graph g;
    auto& e = script(g, "out = vec4(1.0);", "e");
    e.setDisabled(true);
    const std::string text = tc::scene::save(g);
    CHECK(text.find("\"disabled\": true") != std::string::npos);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    auto* e2 = dynamic_cast<Expression*>(g2.find("e"));
    REQUIRE(e2);
    CHECK(e2->disabled());
    // Not written when off.
    e.setDisabled(false);
    CHECK(tc::scene::save(g).find("disabled") == std::string::npos);

    tc::scene::History h(g);
    e.setDisabled(true);
    h.commit();
    REQUIRE(h.undo());
    CHECK_FALSE(e.disabled());
    REQUIRE(h.redo());
    CHECK(e.disabled());
}
