// Output params read at other frames: `level@(f)` in a script, `stats.level@(f)` in knob expressions.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "measure_helpers.h"
#include "tc/graph/knob.h"
#if defined(TC_HAVE_IO)
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

using namespace tc::measure_tests;
using Catch::Matchers::ContainsSubstring;
using tc::expr::Backend;
using tc::graph::Graph;

namespace {

const Box2i kSmall{0, 0, 40, 24};

// Every pixel is 0.5 * frame + 1, so a level's average is too.
Pixels& ticking(Graph& g) {
    return g.create<Pixels>(kSmall, [](int, int, double f, float* v) { v[0] = float(0.5 * f + 1.0); });
}
float at(double f) { return float(0.5 * f + 1.0); }

const char* const kMax = "measure { level = max(level, in.r); }\n";

float red(Eval& e, const Script& s, double frame) { return e.ev.sample(s, RenderContext{frame}, 17, 9, "rgba.red"); }

std::string firstError(const std::string& source) {
    Graph g;
    Script& s = g.create<Script>();
    s.setSource(source);
    for (const auto& d : s.diagnostics().items())
        if (d.severity == decltype(d.severity)::Error) return d.message;
    return {};
}

}  // namespace

TEST_CASE("Output frames: exact frames measure only what they name", "[measure][frames]") {
    struct Case {
        const char* frame;
        double at20;  // the frame read at frame 20
        std::size_t runs;
    };
    // ref = 220, first = 20.
    for (const Case& c : {Case{"frame - 1", 19, 1}, Case{"1001", 1001, 1}, Case{"ref", 220, 1}, Case{"max(frame - 1, first)", 20, 1},
                          Case{"clamp(frame + 2, 1, 10)", 10, 1}, Case{"-frame", -20, 1}, Case{"frame", 20, 1},
                          Case{"min(ref, frame) - (first - 3)", 3, 1}}) {
        for (const Backend b : {Backend::Interpreter, Backend::Auto}) {
            INFO(c.frame);
            Graph g;
            Script& s = script(g, std::string("input p; param int ref = 220; param int first = 20; output float level;\n") + kMax +
                                      "out.r = level@(" + c.frame + ");", &ticking(g));
            s.setBackend(b);
            Eval e;
            CHECK(red(e, s, 20.0) == at(c.at20));
            CHECK(e.ev.measuresRun() == c.runs);
            CHECK(float(e(s, c.at20)[0]) == at(c.at20));
        }
    }
    Graph g;
    Script& both = script(g, std::string("input p; param int ref = 220; output float level; output vec2 pair;\n") +
                                 "measure { level = max(level, in.r); pair = max(pair, vec2(in.r, 2.0 * in.r)); }\n"
                                 "out.r = level@(ref) / level + pair@(ref).y;", &ticking(g));
    Eval e;
    CHECK(red(e, both, 20.0) == at(220) / at(20) + 2.0f * at(220));
    CHECK(e.ev.measuresRun() == 2);
    both.setParam("ref", {100.0});
    CHECK(red(e, both, 20.0) == at(100) / at(20) + 2.0f * at(100));
}

TEST_CASE("Output frames: a rolling average", "[measure][frames]") {
    const std::string body = std::string(kMax) + "float s = 0.0;\nfor (int f = frame - 2; f <= frame + 2; ++f) s += level@(f);\nout.r = s / 5.0;";
    for (const Backend b : {Backend::Interpreter, Backend::Auto}) {
        Graph g;
        Script& s = script(g, "input p; output float level frames 2 \"Level\";\n" + body, &ticking(g));
        s.setBackend(b);
        Eval e;
        CHECK(red(e, s, 10.0) == at(10));
        CHECK(e.ev.measuresRun() == 5);
        CHECK(red(e, s, 11.0) == at(11));
        CHECK(red(e, s, 12.0) == at(12));
        CHECK(e.ev.measuresRun() == 7);
    }
    // Past N: the nearest end. From a pixel, too.
    Graph g;
    Pixels& plate = ticking(g);
    Script& far = script(g, std::string("input p; output float level frames 2;\n") + kMax + "out.r = level@(frame + x - 20);", &plate);
    Eval e;
    CHECK(e.ev.sample(far, RenderContext{50.0}, 0, 0, "rgba.red") == at(48));
    CHECK(e.ev.sample(far, RenderContext{50.0}, 19, 0, "rgba.red") == at(49));
    CHECK(e.ev.sample(far, RenderContext{50.0}, 39, 0, "rgba.red") == at(52));

    // `frames r`, limited to 0..256.
    Script& r = script(g, std::string("input p; param int r = 1; output float level frames r;\n") + kMax + "out.r = level@(int(in.r * 1000.0));", &plate);
    CHECK(red(e, r, 50.0) == at(51));
    r.setParam("r", {-4.0});
    CHECK(red(e, r, 50.0) == at(50));
    r.setParam("r", {300.0});
    Eval big;
    CHECK(red(big, r, 50.0) == at(306));
    CHECK(big.ev.measuresRun() == 513);
}

TEST_CASE("Output frames: only the frames that read an edited one change", "[measure][frames][cache]") {
    Graph g;
    Script& up = script(g, "input p; param float gain = 1.0; out.r = in.r * gain;", &ticking(g));
    up.setParamKey("gain", 1000, {1.0}, tc::graph::Interp::Constant);
    up.setParamKey("gain", 1001, {1.0}, tc::graph::Interp::Constant);
    up.setParamKey("gain", 1002, {1.0}, tc::graph::Interp::Constant);
    // The image follows the plate; only the block reads the graded one.
    Script& s = script(g, "input plate; input graded; output float level;\n"
                          "measure { level = max(level, graded(x, y).r); }\nout.r = level@(frame - 1);");
    g.connect(s, 0, &ticking(g));
    g.connect(s, 1, &up);
    Eval e;
    std::vector<tc::core::Hash> before;
    for (int f = 999; f <= 1004; ++f) before.push_back(e.ev.nodeHash(s, RenderContext{double(f)}));
    up.setParamKey("gain", 1001, {2.0}, tc::graph::Interp::Constant);
    std::vector<int> changed;
    for (int f = 999; f <= 1004; ++f)
        if (e.ev.nodeHash(s, RenderContext{double(f)}) != before[std::size_t(f - 999)]) changed.push_back(f);
    CHECK(changed == std::vector<int>{1002});
    CHECK(red(e, s, 1002.0) == 2.0f * at(1001));
}

TEST_CASE("Output frames: errors say what to do", "[measure][frames][expr]") {
    const std::string head = "input p; param int n = 1; param float k = 1.0; output float level;\n" + std::string(kMax);
    const std::string add = "add 'frames N' to the declaration of 'level'";
    CHECK_THAT(firstError(head + "float s = 0.0; for (int i = 0; i < 3; ++i) s += level@(i); out.r = s;"), ContainsSubstring(add));
    CHECK_THAT(firstError(head + "int f = frame - 1; out.r = level@(f);"), ContainsSubstring(add));
    CHECK_THAT(firstError(head + "out.r = level@(frame * 2);"), ContainsSubstring(add));
    const std::string intOnly = "the frame in level@(...) must be an int, found float; use int(...)";
    CHECK(firstError(head + "out.r = level@(1.5);") == intOnly);
    CHECK(firstError(head + "out.r = level@(frame - k);") == intOnly);
    CHECK_THAT(firstError("input p; output float level frames 2; measure { level += level@(frame - 1); }"),
               ContainsSubstring("measure can't read 'level'"));
    CHECK_THAT(firstError("input p; output float level; output float b; float before() { return level@(frame - 1); }\n"
                          "measure { level += in.r; b += before(); }"),
               ContainsSubstring("measure can't read 'level'"));
    CHECK(firstError(head + "out.r = level@(n);").empty());
}

TEST_CASE("Output frames: a formula's params can't be measured", "[measure][frames][knobexpr]") {
    Graph g;
    Script& stats = script(g, "input p; output int n; measure { n++; }", &ticking(g));
    REQUIRE(g.rename(stats, "stats"));
    Script& s = script(g, std::string("input p; param int ref = 5; param int other = 1; output float level;\n") + kMax +
                              "out.r = level@(ref) * float(other);", &ticking(g));
    CHECK(s.setParamExpression("ref", 0, "stats.n") == "'ref' chooses which frames are read, so it can't read a measured value");
    CHECK(s.setParamExpression("other", 0, "stats.n") == "");
    Eval e;
    CHECK(red(e, s, 1.0) == at(5) * 960.0f);
}

TEST_CASE("Output frames: knob expressions read an output at a frame", "[measure][frames][knobexpr]") {
    Graph g;
    Script& up = script(g, "input p; param float gain = 1.0; out.r = in.r * gain;", &ticking(g));
    REQUIRE(g.rename(up, "up"));
    Script& stats = script(g, std::string("input p; param int n = 3; output float level;\n") + kMax, &up);
    REQUIRE(g.rename(stats, "stats"));
    Script& s = script(g, "input p; param float k = 0.0; param float j = 0.0; param float a = 1.0; out = vec4(k);", &ticking(g));
    s.setClampAlpha(false);
    REQUIRE(s.setParamExpression("k", 0, "stats.level@(1001)") == "");
    Eval e;
    CHECK(red(e, s, 20.0) == at(1001));
    CHECK(e.ev.measuresRun() == 1);
    REQUIRE(s.setParamExpression("k", 0, "stats.level@(frame - 1) / stats.level@(stats.n)") == "");
    CHECK(red(e, s, 20.0) == float(double(at(19)) / double(at(3))));
    // An edit above it shows.
    up.setParam("gain", {2.0});
    REQUIRE(s.setParamExpression("k", 0, "stats.level@(1001)") == "");
    CHECK(red(e, s, 20.0) == 2.0f * at(1001));
    // The frame can't be measured, directly or through another knob, in either order.
    const std::string refused = "'k' reads another knob at a measured frame: which frames are read must be known before rendering";
    REQUIRE(s.setParamExpression("k", 0, "") == "");
    CHECK(s.setParamExpression("k", 0, "a@(stats.level)") == refused);
    REQUIRE(s.setParamExpression("j", 0, "stats.level") == "");
    CHECK(s.setParamExpression("k", 0, "a@(j)") == refused);
    REQUIRE(s.setParamExpression("j", 0, "") == "");
    REQUIRE(s.setParamExpression("k", 0, "a@(j)") == "");
    CHECK(s.setParamExpression("j", 0, "stats.level") == refused);
    CHECK(up.setParamExpression("gain", 0, "stats.level@(1001)") == "this makes a loop: 'stats' needs 'up'");
}

TEST_CASE("Deflicker example: every frame gets the reference frame's level", "[measure][frames][examples]") {
    std::ifstream file(std::string(TC_TEST_DATA_DIR) + "/../../examples/scripts/deflicker.tcx");
    REQUIRE(file);
    const std::string source{std::istreambuf_iterator<char>(file), {}};
    Graph g;
    auto& up = g.create<Pixels>(Box2i{0, 0, 300, 200}, [](int x, int y, double f, float* v) {
        for (int c = 0; c < 3; ++c) v[c] = (0.2f + hashValue(x, y, c)) * (1.0f + 0.3f * float(std::sin(f * 1.7)));
    });
    Script& s = script(g, source, &up);
    CHECK(s.knob("ref")->hints().label == "Reference frame");
    Eval e;
    auto level = [&](const tc::graph::Node& n, double f) {
        const auto img = e.ev.readRegion(&n, RenderContext{f}, {0, 0, 300, 200});
        double sum = 0.0;
        eachPixel({0, 0, 300, 200}, [&](int x, int y) { sum += 0.2126 * img.at(0, x, y) + 0.7152 * img.at(1, x, y) + 0.0722 * img.at(2, x, y); });
        return sum / 60000.0;
    };
    const double want = level(up, 1001);
    for (int f = 1001; f <= 1005; ++f) {
        INFO(f);
        CHECK(std::fabs(level(s, f) / want - 1.0) < 1e-4);
        if (f > 1001) CHECK(std::fabs(level(up, f) / want - 1.0) > 1e-2);  // it does flicker
    }
}

#if defined(TC_HAVE_IO)
TEST_CASE("Output frames: before the first file", "[measure][frames][io]") {
    const auto dir = std::filesystem::temp_directory_path();
    for (int f : {1, 2}) {
        tc::image::ImageBuffer img(kSmall, tc::image::rgbaChannels());
        eachPixel(kSmall, [&](int x, int y) { img.at(0, x, y) = at(f); });
        REQUIRE(tc::io::writeImage((dir / ("tc_measure_seq." + std::to_string(f) + ".exr")).string(), img, {.format = kSmall}) == "");
    }
    Graph g;
    auto& read = g.create<tc::io::Read>((dir / "tc_measure_seq.#.exr").string());
    Script& plain = script(g, std::string("input p; output float level;\n") + kMax + "out.r = level@(frame - 1);", &read);
    Script& safe = script(g, std::string("input p; param int first = 1; output float level;\n") + kMax + "out.r = level@(max(frame - 1, first));", &read);
    Eval e;
    CHECK(red(e, plain, 2.0) == at(1));
    CHECK_THROWS_WITH(red(e, plain, 1.0), "file not found: " + (dir / "tc_measure_seq.0.exr").string());
    CHECK(red(e, safe, 1.0) == at(1));
    for (int f : {1, 2}) std::filesystem::remove(dir / ("tc_measure_seq." + std::to_string(f) + ".exr"));
}
#endif
