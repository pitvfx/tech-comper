// `param channel`: a knob naming a channel, read as input(x, y).name.
#include <catch2/catch_test_macros.hpp>

#include <string>

#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#include "tc/scene/scene_file.h"

using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Script;

namespace {

std::string errorsOf(const tc::expr::Diagnostics& d) {
    std::string out;
    for (const auto& i : d)
        if (i.severity == tc::expr::Diagnostic::Severity::Error) out += std::to_string(i.line) + ":" + std::to_string(i.column) + " " + i.message + "\n";
    return out;
}

// rgba and a layer, each channel its own value, varying across tile seams.
const char* kPlate = "out = vec4(0.1, 0.2, 0.3, 0.4) + float(x) * 0.001; out.depth.Z = 5.0 + float(y);";

struct Fixture {
    tc::graph::Graph g;
    Script& plate = g.create<Script>();
    Script& pick = g.create<Script>();
    tc::render::TileCache cache{256ull << 20};
    tc::render::Evaluator ev{cache};
    Fixture(const std::string& script) {
        plate.setFormat(Box2i{0, 0, 300, 280});
        REQUIRE(errorsOf(plate.setSource(kPlate)).empty());
        REQUIRE(errorsOf(pick.setSource(script)).empty());
        pick.setInput("src", &plate);
    }
    float at(int x, int y, const char* c = "rgba.red") { return ev.sample(pick, RenderContext{1.0}, x, y, c); }
    float plateAt(int x, int y, const char* c) { return ev.sample(plate, RenderContext{1.0}, x, y, c); }
};

}  // namespace

TEST_CASE("Channel params: reads the picked channel", "[expr][channelparam]") {
    for (const char* read : {"src(x, y).ch", "src(float(x) + 0.5, float(y) + 0.5).ch", "src(float(x) + 0.5, float(y) + 0.5, cubic).ch"}) {
        CAPTURE(read);
        Fixture f(std::string("input src;\nparam channel ch from src \"Channel\";\nout = vec4(") + read + ");");
        // The default: rgba.alpha.
        CHECK(f.at(260, 10) == f.plateAt(260, 10, "rgba.alpha"));
        const auto* program = f.pick.program();
        f.pick.setParamText("ch", "depth.Z");
        CHECK(f.pick.program() == program);  // not compiled again
        CHECK(f.at(260, 270) == f.plateAt(260, 270, "depth.Z"));
        f.pick.setParamText("ch", "rgba.green");
        CHECK(f.at(3, 3) == f.plateAt(3, 3, "rgba.green"));
        // A channel the input lacks reads 0.
        f.pick.setParamText("ch", "motion.u");
        CHECK(f.at(3, 3) == 0.0f);
    }
}

TEST_CASE("Channel params: the info, a default, what's read upstream", "[expr][channelparam]") {
    Fixture f("input src;\nparam channel ch = \"depth.Z\" from src \"Channel\";\nout.r = src(x, y).ch;");
    const tc::expr::Program* p = f.pick.program();
    REQUIRE(p);
    REQUIRE(p->params.size() == 1);
    CHECK(p->params[0].channel);
    CHECK(p->params[0].channelFrom == "src");
    CHECK(p->params[0].defaultText == "depth.Z");
    CHECK(f.pick.knob("ch")->hints().typeName == "channel");
    CHECK(f.pick.knob("ch")->hints().from == "src");
    CHECK(f.at(5, 7) == f.plateAt(5, 7, "depth.Z"));
    // Upstream is asked for the picked channel (and red, passed through? no: written).
    const auto needed = f.pick.getChannelsNeeded(RenderContext{1.0}, tc::image::ChannelSet{"rgba.red"});
    REQUIRE(!needed.empty());
    CHECK(needed[0].contains("depth.Z"));
    CHECK_FALSE(needed[0].contains("rgba.alpha"));
    // Without a default: rgba.alpha.
    Fixture g("input src;\nparam channel ch;\nout.r = src(x, y).ch;");
    CHECK(g.pick.program()->params[0].defaultText == "rgba.alpha");
}

TEST_CASE("Channel params: scenes keep the pick", "[expr][channelparam][scene]") {
    Fixture f("input src;\nparam channel ch from src;\nout.r = src(x, y).ch;");
    f.g.rename(f.pick, "pick");
    f.pick.setParamText("ch", "depth.Z");
    const std::string text = tc::scene::save(f.g);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    auto* e = dynamic_cast<Script*>(g2.find("pick"));
    REQUIRE(e);
    CHECK(e->channelOf("ch") == "depth.Z");
}

TEST_CASE("Channel params: errors", "[expr][channelparam]") {
    tc::graph::Graph g;
    auto& e = g.create<Script>();
    auto err = [&](const std::string& src) { return errorsOf(e.setSource(src)); };
    CHECK(err("input src;\nparam channel ch from nothere;\nout.r = src(x, y).ch;").find("isn't an input") != std::string::npos);
    CHECK(err("input src;\nparam channel ch;\nout.r = ch;").find("is a channel, not a value") != std::string::npos);
    CHECK(err("input src;\nparam channel rgb;\nout.r = src(x, y).r;").find("can't be named like channels") != std::string::npos);
    CHECK(err("input src;\nparam channel ch[2];\nout.r = 1.0;").find("no array length") != std::string::npos);
    CHECK(err("input src;\nparam channel ch = 3.0;\nout.r = 1.0;").find("channel's name in quotes") != std::string::npos);
    CHECK(!err("input src;\nfloat channel = 1.0;\nout.r = channel;").empty());  // a type word
}

TEST_CASE("Channel params: read only in the measure block", "[expr][channelparam][measure]") {
    for (const auto backend : {tc::expr::Backend::Interpreter, tc::expr::Backend::Jit}) {
        Fixture f("input src;\nparam channel ch = \"depth.Z\" from src;\noutput float m;\nmeasure { m = max(m, src(x, y).ch); }\nout = in;");
        f.pick.setBackend(backend);
        CHECK(f.ev.measure(f.pick, RenderContext{1.0})->at(0) == 284.0);
        REQUIRE(f.pick.knob("ch"));
        f.pick.setParamText("ch", "rgba.red");
        CHECK(f.ev.measure(f.pick, RenderContext{1.0})->at(0) == double(f.plateAt(299, 0, "rgba.red")));
    }
}
