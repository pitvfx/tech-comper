// Output params read by other nodes' knobs (`stats.whites`): evaluation, hashing, dependencies.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include <atomic>
#include <filesystem>
#include <stdexcept>

#include "measure_helpers.h"
#include "tc/graph/dependencies.h"
#include "tc/graph/hash_memo.h"
#include "tc/graph/knob.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"
#if defined(TC_HAVE_IO)
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

using namespace tc::measure_tests;
using tc::graph::Dependency;
using tc::graph::Graph;

namespace {

const char* const kCount = "input p; param float threshold = 0.5; param float gain = 1.0; output int whites; output vec2 pair;\n"
                           "measure { if (in.r >= threshold) whites += 1; pair += vec2(1.0, 2.0); }";
const char* const kGrade = "input p; param float gain = 3.0; out.rgb = in.rgb * gain;";

Script& named(Graph& g, const char* name, const std::string& source, tc::graph::Node* input = nullptr) {
    Script& s = script(g, source, input);
    REQUIRE(g.rename(s, name));
    return s;
}

// 100 x 80, red 1 in the columns below `whites`.
Pixels& bars(Graph& g, int columns = 30) {
    return g.create<Pixels>(Box2i{0, 0, 100, 80}, [columns](int x, int, double, float* v) { v[0] = x < columns ? 1.0f : 0.25f; });
}

float red(Eval& e, Script& n, int x = 50, double frame = 1.0) { return e.ev.sample(n, RenderContext{frame}, x, 7, "rgba.red"); }

}  // namespace

TEST_CASE("Measured references: what reaches an output", "[measure][knobexpr]") {
    Graph g;
    Script& stats = named(g, "stats", kCount, &bars(g));
    Script& b = named(g, "b", kGrade, &stats);
    Script& c = named(g, "c", kGrade, &b);
    b.knob("gain")->setExpression(0, "stats.whites * 2");
    c.knob("gain")->setExpression(0, "b.gain + 1");
    CHECK(b.knob("gain")->reachesOutput(0));
    CHECK(c.knob("gain")->reachesOutput(0));
    c.knob("gain")->setExpression(0, "stats.threshold");
    CHECK_FALSE(c.knob("gain")->reachesOutput(0));
    CHECK_FALSE(stats.knob("gain")->reachesOutput(0));
}

TEST_CASE("Measured references are dependencies of the graph", "[measure][graph]") {
    Graph g;
    Script& up = named(g, "up", kGrade, &bars(g));
    Script& stats = named(g, "stats", kCount, &up);
    Script& reader = named(g, "reader", kGrade, &bars(g));
    CHECK_FALSE(Graph::dependsOn(reader, stats));
    reader.knob("gain")->setExpression(0, "stats.whites");
    CHECK(Graph::dependsOn(reader, stats));
    CHECK(Graph::dependsOn(reader, up));
    CHECK_FALSE(g.connect(up, 0, &reader));
    const auto needed = tc::graph::upstreamOf(reader);
    CHECK(std::find(needed.begin(), needed.end(), &up) != needed.end());
    // A knob on its own doesn't need its node's image.
    reader.knob("gain")->setExpression(0, "stats.threshold");
    CHECK_FALSE(Graph::dependsOn(reader, stats));
    CHECK(g.connect(up, 0, &reader));
}

TEST_CASE("Measured references: loops are per knob, not per node", "[measure][graph]") {
    Graph g;
    Script& stats = named(g, "stats", kCount, &bars(g));
    Script& a = named(g, "a", kGrade, &bars(g));
    Script& b = named(g, "b", kGrade, &a);
    b.knob("gain")->setExpression(0, "stats.whites");
    a.knob("gain")->setExpression(0, "b.gain");
    CHECK(tc::graph::outputResolves(b, *b.knob("gain"), 0, stats));
    CHECK(tc::graph::outputResolves(a, *a.knob("gain"), 0, stats));
    Eval e;
    CHECK(red(e, b) == 0.25f * 2400.0f * 2400.0f);

    // A real loop, made behind the graph's back: the knob keeps its own value.
    stats.setInput(0, &b);
    CHECK_FALSE(tc::graph::outputResolves(b, *b.knob("gain"), 0, stats));
    CHECK(b.knob("gain")->value(1.0) == 3.0);
    Eval f;
    CHECK(f.ev.nodeHash(b, RenderContext{1.0}) != 0);
    CHECK(red(f, b) == 0.25f * 3.0f * 3.0f);  // a's gain follows b's own 3

    // Its own output.
    stats.setInput(0, &a);
    stats.knob("gain")->setExpression(0, "stats.whites");
    CHECK_FALSE(tc::graph::outputResolves(stats, *stats.knob("gain"), 0, stats));
    CHECK(stats.knob("gain")->value(1.0) == 1.0);
}

TEST_CASE("Measured references: hashes and known values", "[measure][knobexpr]") {
    Graph g;
    Script& stats = named(g, "stats", kCount, &bars(g));
    Script& r = named(g, "r", kGrade, &bars(g));
    tc::graph::Knob& k = *r.knob("gain");
    k.setExpression(0, "stats.whites / 100 + stats.pair.y");
    Eval e;
    tc::graph::HashMemo memo;
    RenderContext known{1.0};
    known.hashes = &memo;
    known.measures = &e.ev.knownMeasures();
    auto hash = [&](const tc::graph::Knob& knob) {
        tc::graph::HashMemo m;
        RenderContext c = known;
        c.hashes = &m;
        tc::core::Hasher h;
        knob.hashValue(h, 1.0, 0, c);
        return h.value();
    };
    const auto h0 = hash(k);
    CHECK(e.ev.measuresRun() == 0);
    CHECK_FALSE(k.knownValue(1.0, 0, known).has_value());
    CHECK(k.value(1.0, 0, &known) == 3.0);
    e(stats);
    CHECK(k.knownValue(1.0, 0, known) == 24.0 + 16000.0);
    CHECK(k.value(1.0, 0, &known) == 24.0 + 16000.0);
    CHECK(k.value(1.0) == 3.0);  // without a context: its own
    CHECK(hash(k) == h0);
    stats.knob("threshold")->setValue(0, 0.1);
    CHECK(hash(k) != h0);
    // Without outputs: exactly the value.
    tc::graph::Knob& t = *stats.knob("threshold");
    tc::core::Hasher plain;
    plain.add(t.value(1.0));
    CHECK(hash(t) == plain.value());
}

// ---- through Script (setParamExpression and renders) ------------------------------------------

TEST_CASE("Measured references: a knob renders with a measured value", "[measure][knobexpr][node]") {
    Graph g;
    Pixels& plate = bars(g);
    Script& up = named(g, "up", kGrade, &plate);
    up.setParam("gain", {1.0});
    Script& stats = named(g, "stats", kCount, &up);
    Script& grade = named(g, "grade", kGrade, &plate);
    REQUIRE(grade.setParamExpression("gain", 0, "stats.whites / 1000") == "");
    Eval e;
    CHECK(red(e, grade) == 0.25f * 2.4f);
    up.setParam("gain", {4.0});  // the 0.25s reach the threshold too
    CHECK(red(e, grade) == 0.25f * 8.0f);
    REQUIRE(g.rename(stats, "numbers"));
    CHECK(grade.knob("gain")->expression(0) == "numbers.whites / 1000");
    CHECK(red(e, grade) == 0.25f * 8.0f);
    const auto runs = e.ev.measuresRun();
    for (int f = 1; f <= 1000; ++f) e.ev.nodeHash(grade, RenderContext{double(f)});
    CHECK(e.ev.measuresRun() == runs);
}

TEST_CASE("Measured references: scenes and copies, whatever the order", "[measure][knobexpr][scene]") {
    Graph g;
    Script& grade = named(g, "grade", "param float gain = 1.0; out = vec4(gain);");
    Script& stats = named(g, "stats", "param float t = 0.5; output int n; measure { if (float(x) >= t) n++; }");
    grade.setFormat({0, 0, 64, 8});
    stats.setFormat({0, 0, 64, 8});
    grade.setClampAlpha(false);
    REQUIRE(grade.setParamExpression("gain", 0, "stats.n * 0.5") == "");
    Eval e;
    REQUIRE(red(e, grade) == 252.0f);
    const std::string text = tc::scene::save(g);
    Graph h;
    const auto loaded = tc::scene::load(text, h);
    INFO(text);
    CHECK(loaded.error.empty());
    CHECK(loaded.warnings.empty());
    CHECK(red(e, static_cast<Script&>(*h.find("grade"))) == 252.0f);
    CHECK(tc::scene::save(h) == text);
    const auto pasted = tc::scene::pasteNodes(tc::scene::copyNodes(g, {&grade, &stats}), g);
    CHECK(pasted.warnings.empty());
    REQUIRE(pasted.nodes.size() == 2);
    CHECK(red(e, static_cast<Script&>(*pasted.nodes[0])) == 252.0f);
}

TEST_CASE("Measured references: the source goes and comes back", "[measure][knobexpr][undo]") {
    Graph g;
    tc::scene::History history(g);
    Script& grade = named(g, "grade", "param float gain = 3.0; out = vec4(gain);");
    grade.setFormat({0, 0, 64, 8});
    Script& stats = named(g, "stats", "output int n; measure { n++; }");
    stats.setFormat({0, 0, 64, 8});
    grade.setClampAlpha(false);
    REQUIRE(grade.setParamExpression("gain", 0, "stats.n") == "");
    history.commit();
    Eval e;
    CHECK(red(e, grade) == 512.0f);
    stats.setSource("output int other; measure { other++; }");
    history.commit();
    CHECK(red(e, grade) == 3.0f);
    history.undo();
    CHECK(red(e, grade) == 512.0f);
    g.remove(stats);
    history.commit();
    CHECK(red(e, grade) == 3.0f);
    history.undo();
    CHECK(red(e, grade) == 512.0f);
}

TEST_CASE("Measured references: messages", "[measure][knobexpr]") {
    Graph g;
    Script& grade = named(g, "grade", kGrade, &bars(g));
    Script& stats = named(g, "stats", kCount, &grade);
    Script& off = named(g, "off", "input p; param int offset = 1; param int r = 1; param int i = 0; output float level frames r;\n"
                                  "measure { level += in.r; }\nout = p(x, y, frame - offset);", &bars(g));
    Script& other = named(g, "other", kGrade, &bars(g));
    CHECK(other.setParamExpression("gain", 0, "stats.white") == "'stats' has no param or output 'white'");
    CHECK(other.setParamExpression("gain", 0, "stats.pair.z") == "'stats.pair' has no component 2");
    CHECK(stats.setParamExpression("gain", 0, "whites") == "a param can't read its own node's output 'whites'; read it in the script");
    CHECK(stats.setParamExpression("gain", 0, "stats.whites") == "a param can't read its own node's output 'whites'; read it in the script");
    CHECK(grade.setParamExpression("gain", 0, "stats.whites") == "this makes a loop: 'stats' needs 'grade'");
    CHECK_FALSE(grade.knob("gain")->hasExpression());
    const std::string frames = "'offset' chooses which frames are read, so it can't read a measured value";
    CHECK(off.setParamExpression("offset", 0, "stats.whites") == frames);
    CHECK(off.setParamExpression("r", 0, "stats.whites") == "'r' chooses which frames are read, so it can't read a measured value");
    CHECK(off.setParamExpression("i", 0, "stats.whites") == "");
    REQUIRE(other.setParamExpression("gain", 0, "stats.whites") == "");
    CHECK(off.setParamExpression("offset", 0, "other.gain") == frames);
    REQUIRE(other.setParamExpression("gain", 0, "") == "");
    REQUIRE(off.setParamExpression("offset", 0, "other.gain") == "");
    CHECK(other.setParamExpression("gain", 0, "stats.whites") == frames);
    CHECK(off.referenceErrors().empty());
    // An edit of the script makes `i` choose frames: its own value, and an error to show.
    off.setSource("input p; param int offset = 1; param int i = 0; out = p(x, y, frame - i);");
    REQUIRE(off.ok());
    CHECK(off.referenceErrors() == std::vector<std::string>{"'i' chooses which frames are read, so it can't read a measured value"});
    Eval e;
    CHECK(red(e, off, 10) == 1.0f);
}

TEST_CASE("Measured references: measured nodes that read measured nodes", "[measure][knobexpr][threads]") {
    for (int threads : {1, 12}) {
        Graph g;
        Pixels& plate = bars(g);
        Script& a = named(g, "a", kCount, &plate);
        (void)a;
        Script& b = named(g, "b", "input p; param float k = 1.0; output float top; measure { top = max(top, in.r * k); } out.rgb = in.rgb * k;", &plate);
        Script& c = named(g, "c", kGrade, &b);
        REQUIRE(b.setParamExpression("k", 0, "a.whites / 100") == "");
        REQUIRE(c.setParamExpression("gain", 0, "b.top + 1") == "");
        Eval e(threads);
        CHECK(red(e, c) == 0.25f * 24.0f * 25.0f);
    }
}

TEST_CASE("Measured references: a measured knob in a chain of grades", "[measure][interleave]") {
    Graph g;
    const Box2i rod{0, 0, 600, 300};
    Pixels& plate = g.create<Pixels>(rod, ramp);
    named(g, "stats", kCount, &plate);
    Script& a = named(g, "a", kGrade, &plate);
    Script& b = named(g, "b", kGrade, &a);
    Script& c = named(g, "c", kGrade, &b);
    REQUIRE(b.setParamExpression("gain", 0, "stats.whites / 100000") == "");
    tc::render::TileCache c1{256ull << 20}, c2{256ull << 20};
    tc::render::Evaluator on(c1, {.interleave = true}), off(c2, {.interleave = false});
    const auto ref = off.readRegion(&c, RenderContext{1.0}, rod);
    CHECK(ref.at(0, 100, 0) == 1.0f * 3.0f * 1.65f * 3.0f);
    CHECK(differing(on.readRegion(&c, RenderContext{1.0}, rod), ref, rod) == 0);
    const auto s = on.sampled(&c, RenderContext{1.0}, rod, 2);
    CHECK(differing(s, ref, s.bounds(), 2) == 0);
}

TEST_CASE("Measured references: a measured radius", "[measure][knobexpr]") {
    Graph g;
    const Box2i rod{0, 0, 600, 300};
    Pixels& plate = g.create<Pixels>(rod, hashed);
    Script& stats = named(g, "stats", "input p; output int r; measure { r = max(r, 4); }", &plate);
    (void)stats;
    const char* const blur = "input p; param int r = 1; vec4 c = vec4(0.0);\n"
                             "for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) c += p(x + i, y + j); out = c / 81.0;";
    Script& a = named(g, "a", blur, &plate);
    Script& b = named(g, "b", blur, &plate);
    REQUIRE(a.setParamExpression("r", 0, "stats.r") == "");
    b.setParam("r", {4.0});
    Eval e, f;
    CHECK(differing(e.ev.readRegion(&a, RenderContext{1.0}, rod), f.ev.readRegion(&b, RenderContext{1.0}, rod), rod) == 0);
}

#if defined(TC_HAVE_IO)
TEST_CASE("Measured references: files under the source", "[measure][knobexpr][io]") {
    const auto path = (std::filesystem::temp_directory_path() / "tc_measure_refs.exr").string();
    auto write = [&](float v) {
        tc::image::ImageBuffer img(Box2i{0, 0, 20, 10}, tc::image::rgbaChannels());
        eachPixel(img.bounds(), [&](int x, int y) { img.at(0, x, y) = v; });
        REQUIRE(tc::io::writeImage(path, img, {.format = Box2i{0, 0, 20, 10}}) == "");
    };
    write(0.25f);
    Graph g;
    auto& read = g.create<tc::io::Read>(path);
    Script& stats = named(g, "stats", "input p; output float s; measure { s += in.r; }", &read);
    (void)stats;
    Script& trail = named(g, "trail", "feedback prev start 1; param float k = 0.0; out = prev(x, y, frame - 1) + vec4(k);");
    trail.setFormat({0, 0, 64, 8});
    trail.setClampAlpha(false);
    REQUIRE(trail.setParamExpression("k", 0, "stats.s") == "");
    Eval e;
    CHECK(red(e, trail, 5, 3.0) == 150.0f);
    const auto key = e.ev.nodeHash(trail, RenderContext{3.0});
    write(0.5f);  // no edit of the graph: the keys must follow the file
    CHECK(e.ev.nodeHash(trail, RenderContext{3.0}) != key);
    CHECK(red(e, trail, 5, 3.0) == 300.0f);

    std::filesystem::remove(path);
    read.reload();
    CHECK_THROWS_WITH(red(e, trail, 5, 3.0), "file not found: " + path);
    RenderContext known{1.0};
    known.measures = &e.ev.knownMeasures();
    CHECK_FALSE(trail.knob("k")->knownValue(1.0, 0, known).has_value());  // not 0
    // The same with a node between, and as a second input.
    Script& between = named(g, "between", kGrade, &read);
    REQUIRE(g.connect(stats, 0, &between));
    CHECK_THROWS_WITH(e(stats), "file not found: " + path);
    Script& two = named(g, "two", "input p; input m; output float s; measure { s += in.r * m(x, y).r; }", &bars(g));
    REQUIRE(g.connect(two, 1, &read));
    CHECK_THROWS_WITH(e(two), "file not found: " + path);
    // Merged with an image that is there, the file is still part of what is measured.
    Script& over = named(g, "over", "input p; optional input q; out = in + q(x, y);", &bars(g));
    REQUIRE(g.connect(over, 1, &read));
    REQUIRE(g.connect(stats, 0, &over));
    CHECK_THROWS_WITH(e(stats), "file not found: " + path);
    // Disabled, it passes its first input: the file isn't part of it.
    over.setDisabled(true);
    CHECK(e(stats) == std::vector<double>{30 * 80 * 1.0 + 70 * 80 * 0.25});
}
#endif

TEST_CASE("Measured references: a removed node is forgotten at once", "[measure][refs]") {
    // Asks while the node goes, as the app's node items do.
    struct Asks final : tc::graph::GraphListener {
        const Script* reader = nullptr;
        void connectionChanged(tc::graph::Node&, int) override { REQUIRE(tc::graph::reachesOutput(*reader, *reader->knob("gain"), 0)); }
    } asks;
    Graph g;
    Script& stats = named(g, "stats", kCount, &bars(g));
    Script& other = named(g, "other", kGrade, &stats);
    Script& grade = named(g, "grade", kGrade);
    (void)other;
    REQUIRE(grade.setParamExpression("gain", 0, "stats.whites") == "");
    asks.reader = &grade;
    g.addListener(&asks);
    g.remove(stats);
    g.removeListener(&asks);
    CHECK_FALSE(tc::graph::reachesOutput(grade, *grade.knob("gain"), 0));
}

TEST_CASE("Measured references: a rename that gives a broken reference its node stops renders", "[measure][refs]") {
    Graph g;
    Script& grade = named(g, "grade", kGrade, &bars(g));
    Script& stats = named(g, "stats", kCount, &bars(g));
    REQUIRE(grade.setParamExpression("gain", 0, "stats.whites") == "");
    g.remove(stats);
    Script& next = named(g, "next", kCount, &bars(g));
    int stops = 0;
    g.setEditGuard([&] { ++stops; });
    REQUIRE(g.rename(next, "stats"));  // grade's gain changes
    CHECK(stops > 0);
    g.setEditGuard({});
}

TEST_CASE("Measured references: a single value drives every component of a vector", "[measure][refs]") {
    Graph g;
    auto& up = g.create<Pixels>(Box2i{0, 0, 40, 24}, [](int, int, double, float* v) { v[0] = 1.0f; });
    Script& stats = script(g, "input p; output int whites; output vec2 pair; measure { if (in.r >= 1.0) { whites++; pair += vec2(1.0, 2.0); } } out = in;", &up);
    REQUIRE(g.rename(stats, "stats"));
    Script& s = script(g, "input p; param vec3 k = vec3(7.0); out = vec4(k, 1.0);", &up);
    REQUIRE(s.setParamExpression("k", -1, "stats.whites") == "");
    Eval e;
    const auto img = e.ev.readRegion(&s, RenderContext{1.0}, {0, 0, 1, 1});
    for (int c = 0; c < 3; ++c) CHECK(img.at(c, 0, 0) == 960.0f);
    // A vector gives its own components, and none for the third.
    REQUIRE(s.setParamExpression("k", -1, "stats.pair") == "");
    const auto pair = e.ev.readRegion(&s, RenderContext{1.0}, {0, 0, 1, 1});
    CHECK(pair.at(0, 0, 0) == 960.0f);
    CHECK(pair.at(1, 0, 0) == 1920.0f);
    CHECK(pair.at(2, 0, 0) == 7.0f);
}

TEST_CASE("Measured references: a loop a script edit made keeps its connections through save, load and undo", "[measure][undo]") {
    Graph g;
    const auto generator = [&](const char* name, const std::string& source) -> Script& {
        Script& s = named(g, name, source);
        s.setFormat({0, 0, 64, 8});
        s.setClampAlpha(false);
        return s;
    };
    Script& src = generator("src", "out = vec4(1.0);");
    Script& grade = generator("grade", "input p; param float gain = 3.0; out = in * gain;");
    Script& stats = generator("stats", "input p; param float k = 2.0; out = in;");
    REQUIRE(g.connect(grade, 0, &src));
    REQUIRE(g.connect(stats, 0, &grade));
    REQUIRE(grade.setParamExpression("gain", 0, "stats.k") == "");
    stats.setSource("input p; output float k; measure { k = max(k, in.r); } out = in;");
    REQUIRE(stats.ok());
    REQUIRE_FALSE(grade.referenceErrors().empty());
    Eval e;
    REQUIRE(e(stats) == std::vector<double>{3.0});  // the knob's own value

    Graph h;
    const std::string text = tc::scene::save(g);
    const auto loaded = tc::scene::load(text, h);
    CHECK(loaded.warnings.empty());
    CHECK(tc::scene::save(h) == text);
    CHECK(h.find("stats")->input(0) == h.find("grade"));
    CHECK(e(*h.find("stats")) == std::vector<double>{3.0});

    tc::scene::History history(g);
    g.disconnect(stats, 0);
    history.commit();
    history.undo();
    CHECK(stats.input(0) == &grade);
    CHECK(e(stats) == std::vector<double>{3.0});
    // By hand it is still refused, and so is a cycle of images from a file.
    g.disconnect(stats, 0);
    CHECK_FALSE(g.connect(stats, 0, &grade));
    CHECK_FALSE(g.restoreConnection(src, 0, &grade));
    REQUIRE(g.restoreConnection(stats, 0, &grade));
    CHECK_FALSE(g.restoreConnection(grade, 0, &stats));
}
