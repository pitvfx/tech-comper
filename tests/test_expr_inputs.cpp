#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <string>
#include <vector>

#include "fixtures/constant.h"
#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/scene_file.h"

using namespace tc::expr;
using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

std::string firstError(const std::string& src, int arrayLength = 0) {
    HostInterface h;
    if (arrayLength) h.inputArrayLengths["plates"] = arrayLength;
    const CompileResult r = compile(src, h, {.jit = false});
    for (const Diagnostic& d : r.diagnostics.items())
        if (d.severity == Diagnostic::Severity::Error) return d.message;
    return {};
}

constexpr Box2i kBox{0, 0, 40, 20};

// Constants 1, 2, 3, ... in red (alpha 1), each `k` reading k.
struct Plates {
    tc::graph::Graph g;
    std::vector<tc::fixtures::Constant*> c;
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    Plates() {
        for (int k = 1; k <= 4; ++k) c.push_back(&g.create<tc::fixtures::Constant>(kBox, std::array<float, 4>{float(k), 0.0f, 0.0f, 1.0f}));
    }
    Expression& script(const std::string& src) {
        auto& e = g.create<Expression>();
        e.setFormat(kBox);
        e.setClampAlpha(false);
        const auto& d = e.setSource(src);
        INFO(formatDiagnostics(src, d));
        REQUIRE_FALSE(d.hasErrors());
        if (kJitAvailable) e.setBackend(GENERATE(Backend::Interpreter, Backend::Jit));
        return e;
    }
    float at(const Expression& e, int x, int y, const char* ch = "rgba.red") { return ev.sample(e, RenderContext{1.0}, x, y, ch); }
};

}  // namespace

TEST_CASE("Optional inputs: unconnected ones read 0, connected() tells; required ones stop the node", "[expr][inputs]") {
    Plates p;
    Expression& e = p.script(R"(
input plate;
optional input matte;
float m = connected(matte) ? matte(x, y).r : 1.0;
out = vec4(plate(x, y).r * m, connected(matte) ? 1.0 : 0.0, connected(in) ? 1.0 : 0.0, 1.0);
)");
    CHECK(e.missingInputs() == std::vector<std::string>{"plate"});
    CHECK(e.getRegionOfDefinition({}).empty());
    REQUIRE(p.g.connect(e, 0, p.c[2]));  // plate = 3
    CHECK(e.missingInputs().empty());
    CHECK(p.at(e, 5, 5) == 3.0f);
    CHECK(p.at(e, 5, 5, "rgba.green") == 0.0f);
    CHECK(p.at(e, 5, 5, "rgba.blue") == 1.0f);
    REQUIRE(p.g.connect(e, 1, p.c[1]));  // matte = 2
    CHECK(p.at(e, 5, 5) == 6.0f);
    CHECK(p.at(e, 5, 5, "rgba.green") == 1.0f);
}

TEST_CASE("Input arrays grow as inputs are connected; reads by constant and computed index", "[expr][inputs]") {
    Plates p;
    Expression& e = p.script(R"(
input plates[];
vec4 sum = vec4(0.0);
for (int i = 0; i < plates.length; i++) sum += plates[i](x, y);
int k = x % 4;                                      // a computed index: 0..3
out = vec4(sum.r, plates[k](x, y).r, float(plates.length), connected(plates[k]) ? 1.0 : 0.0);
)");
    // Nothing connected: one free slot, and the (required) array is missing.
    CHECK(e.inputNames() == std::vector<std::string>{"plates[0]"});
    CHECK(e.missingInputs() == std::vector<std::string>{"plates[]"});
    REQUIRE(p.g.connect(e, 0, p.c[0]));
    CHECK(e.inputNames() == std::vector<std::string>{"plates[0]", "plates[1]"});
    REQUIRE(p.g.connect(e, 1, p.c[1]));
    REQUIRE(p.g.connect(e, 2, p.c[3]));  // plates = 1, 2, 4
    CHECK(e.inputCount() == 4);
    CHECK(e.missingInputs().empty());
    CHECK(p.at(e, 0, 0) == 7.0f);
    CHECK(p.at(e, 0, 0, "rgba.blue") == 3.0f);
    for (int x = 0; x < 8; ++x) {  // plates[x % 4]: 1, 2, 4, then index 3 is past the end: 0
        INFO("x = " << x);
        const float want[] = {1, 2, 4, 0};
        CHECK(p.at(e, x, 3, "rgba.green") == want[x % 4]);
        CHECK(p.at(e, x, 3, "rgba.alpha") == (x % 4 < 3 ? 1.0f : 0.0f));
    }
    // A hole: disconnecting a middle element keeps the length; it reads 0 and isn't connected.
    REQUIRE(p.g.connect(e, 1, nullptr));
    CHECK(e.inputNames() == std::vector<std::string>{"plates[0]", "plates[1]", "plates[2]", "plates[3]"});
    CHECK(p.at(e, 0, 0) == 5.0f);
    CHECK(p.at(e, 1, 0, "rgba.alpha") == 0.0f);
    // Disconnecting the last one shrinks the array to the last connected element.
    REQUIRE(p.g.connect(e, 2, nullptr));
    CHECK(e.inputNames() == std::vector<std::string>{"plates[0]", "plates[1]"});
    CHECK(p.at(e, 0, 0, "rgba.blue") == 1.0f);
    // Script edits keep the connections by name.
    REQUIRE_FALSE(e.setSource("input plates[];\nout = plates[0](x, y) * 10.0;").hasErrors());
    CHECK(e.input(0) == p.c[0]);
    CHECK(p.at(e, 0, 0) == 10.0f);
}

TEST_CASE("Several input arrays, one declared before a named input: each grows on its own", "[expr][inputs]") {
    Plates p;
    Expression& e = p.script(R"(
input fg[];
input bg;
optional input mattes[];
vec4 f = vec4(0.0);
for (int i = 0; i < fg.length; i++) f += fg[i](x, y);
float m = 0.0;
for (int i = 0; i < mattes.length; i++) m += mattes[i](x, y).r;
out = vec4(f.r, bg(x, y).r, float(fg.length * 10 + mattes.length), m);
)");
    auto slot = [&](const std::string& name) {
        const auto names = e.inputNames();
        const auto it = std::find(names.begin(), names.end(), name);
        REQUIRE(it != names.end());
        return static_cast<int>(it - names.begin());
    };
    // The program's inputs (just bg), then each array's free slot, in declaration order.
    CHECK(e.inputNames() == std::vector<std::string>{"bg", "fg[0]", "mattes[0]"});
    CHECK(e.missingInputs() == std::vector<std::string>{"bg", "fg[]"});  // mattes is optional
    REQUIRE(p.g.connect(e, slot("bg"), p.c[3]));      // 4
    REQUIRE(p.g.connect(e, slot("fg[0]"), p.c[0]));   // 1
    CHECK(e.inputNames() == std::vector<std::string>{"fg[0]", "bg", "fg[1]", "mattes[0]"});
    REQUIRE(p.g.connect(e, slot("fg[1]"), p.c[1]));   // 2
    REQUIRE(p.g.connect(e, slot("mattes[0]"), p.c[2]));  // 3
    CHECK(e.inputNames() == std::vector<std::string>{"fg[0]", "fg[1]", "bg", "mattes[0]", "fg[2]", "mattes[1]"});
    CHECK(e.missingInputs().empty());
    CHECK(p.at(e, 3, 3) == 3.0f);
    CHECK(p.at(e, 3, 3, "rgba.green") == 4.0f);
    CHECK(p.at(e, 3, 3, "rgba.blue") == 21.0f);
    CHECK(p.at(e, 3, 3, "rgba.alpha") == 3.0f);
    // Disconnecting fg's last element shrinks fg only; bg and the mattes keep their connections.
    REQUIRE(p.g.connect(e, slot("fg[1]"), nullptr));
    CHECK(e.inputNames() == std::vector<std::string>{"fg[0]", "bg", "mattes[0]", "fg[1]", "mattes[1]"});
    CHECK(p.at(e, 3, 3) == 1.0f);
    CHECK(p.at(e, 3, 3, "rgba.green") == 4.0f);
    CHECK(p.at(e, 3, 3, "rgba.blue") == 11.0f);
    CHECK(p.at(e, 3, 3, "rgba.alpha") == 3.0f);
}

TEST_CASE("Several input arrays: scene files keep each array's elements and holes", "[expr][inputs][scene]") {
    tc::graph::Graph g;
    auto& a = g.create<Expression>();
    a.setFormat(kBox);
    REQUIRE(a.setSource("out = vec4(2.0);").empty());
    auto& e = g.create<Expression>();
    REQUIRE(e.setSource("input fg[];\ninput bg;\noptional input mattes[];\nout = bg(x, y);").empty());
    e.setInput("fg[1]", &a);  // fg[0] stays a hole
    e.setInput("bg", &a);
    e.setInput("mattes[0]", &a);
    CHECK(e.inputNames() == std::vector<std::string>{"fg[0]", "fg[1]", "bg", "mattes[0]", "fg[2]", "mattes[1]"});
    const std::string text = tc::scene::save(g);
    tc::graph::Graph h;
    const auto r = tc::scene::load(text, h);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    auto* f = dynamic_cast<Expression*>(h.find(e.name()));
    REQUIRE(f);
    CHECK(f->inputNames() == e.inputNames());
    CHECK_FALSE(f->input(0));
    for (int i : {1, 2, 3}) {
        REQUIRE(f->input(i));
        CHECK(f->input(i)->name() == a.name());
    }
    CHECK(tc::scene::save(h) == text);
}

TEST_CASE("Input arrays: each element keeps its own read site and region of interest", "[expr][inputs]") {
    Plates p;
    Expression& e = p.script("input plates[];\nint i = y % 2;\nout = plates[i](x + 3, y);");
    REQUIRE(p.g.connect(e, 0, p.c[0]));
    REQUIRE(p.g.connect(e, 1, p.c[1]));
    const auto rois = e.getRegionsOfInterest({}, Box2i{0, 0, 10, 10});
    REQUIRE(rois.size() == 3);  // two elements and the free slot
    CHECK(rois[0] == (Box2i{3, 0, 13, 10}));
    CHECK(rois[1] == (Box2i{3, 0, 13, 10}));
    CHECK(rois[2].empty());
    CHECK(p.at(e, 2, 0) == 1.0f);
    CHECK(p.at(e, 2, 1) == 2.0f);
}

TEST_CASE("Input arrays and optional inputs: scene files and the empty optional array", "[expr][inputs][scene]") {
    tc::graph::Graph g;
    auto& a = g.create<Expression>();
    a.setFormat(kBox);
    REQUIRE(a.setSource("out = vec4(2.0);").empty());
    auto& e = g.create<Expression>();
    REQUIRE(e.setSource("optional input plates[];\nout = vec4(float(plates.length));").empty());
    CHECK(e.missingInputs().empty());  // optional: may be empty
    e.setInput("plates[2]", &a);       // by name past the end: grows to it
    CHECK(e.inputNames() == std::vector<std::string>{"plates[0]", "plates[1]", "plates[2]", "plates[3]"});
    const std::string text = tc::scene::save(g);
    tc::graph::Graph h;
    const auto r = tc::scene::load(text, h);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    auto* f = dynamic_cast<Expression*>(h.find(e.name()));
    REQUIRE(f);
    CHECK(f->inputNames() == e.inputNames());
    REQUIRE(f->input(2));
    CHECK(f->input(2)->name() == a.name());
    CHECK(tc::scene::save(h) == text);
}

TEST_CASE("Optional inputs and input arrays: messages", "[expr][inputs]") {
    CHECK(firstError("input plates[4];").find("an input array grows as inputs are connected, so it has no length") == 0);
    // Several arrays, anywhere among the inputs.
    CHECK(firstError("input a[];\ninput b;").empty());
    CHECK(firstError("input a[];\ninput b[];").empty());
    CHECK(firstError("input a[], b[];").empty());
    CHECK(firstError("input a[], a[];") == "'a' is already an input");
    CHECK(firstError("input a[];\ninput a;") == "'a' is already an input");
    CHECK(firstError("input plates[];\nvec4 v = plates(x, y);").find("'plates' is an array of inputs: read one as plates[i](x, y)") == 0);
    CHECK(firstError("input plates[];\nint n = plates.size;").find("an input array has '.length'") == 0);
    CHECK(firstError("input plates[];\nfloat plates = 1.0;") == "'plates' is an input; pick another name");
    CHECK(firstError("input plates[];\nvec4 v = plates[0.5](x, y);").find("an input array's index must be an int") == 0);
    CHECK(firstError("vec4 v = foo[1](x, y);").find("'foo' isn't an input array") == 0);
    CHECK(firstError("bool c = connected(1);").find("'connected' takes an input") == 0);
    CHECK(firstError("input plates[];\nbool c = connected(plates[1.0]);").find("an input array's index must be an int") == 0);
    // Fine: optional inputs, an empty array's reads (0), constant indices past the end.
    CHECK(firstError("optional input m;\ninput plates[];\nout = m(x, y) + plates[3](x, y) + plates[0](x, y);", 0).empty());
    CHECK(firstError("input plates[];\nout = plates[1](x, y);", 2).empty());
    CHECK(firstError("optional input matte, holdout;\nout = vec4(connected(holdout) ? 1.0 : 0.0);").empty());
}

TEST_CASE("Input array loop vs named inputs, 1080p, 4 plates", "[!benchmark][expr][inputs]") {
    constexpr Box2i hd{0, 0, 1920, 1080};
    tc::graph::Graph g;
    std::vector<tc::fixtures::Constant*> c;
    for (int k = 1; k <= 4; ++k) c.push_back(&g.create<tc::fixtures::Constant>(hd, std::array<float, 4>{float(k), 0.5f, 0.25f, 1.0f}));
    auto& arr = g.create<Expression>();
    REQUIRE(arr.setSource("input plates[];\nparam float k = 1.0;\nvec4 s = vec4(0.0);\n"
                          "for (int i = 0; i < plates.length; i++) s += plates[i](x, y);\nout = s * k;").empty());
    for (int i = 0; i < 4; ++i) REQUIRE(g.connect(arr, i, c[std::size_t(i)]));
    auto& named = g.create<Expression>();
    REQUIRE(named.setSource("input a, b, c, d;\nparam float k = 1.0;\nout = (((vec4(0.0) + a(x, y)) + b(x, y)) + c(x, y) + d(x, y)) * k;").empty());
    for (int i = 0; i < 4; ++i) REQUIRE(g.connect(named, i, c[std::size_t(i)]));
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{1.0};
    CHECK(ev.sample(arr, ctx, 5, 5, "rgba.red") == ev.sample(named, ctx, 5, 5, "rgba.red"));
    double v = 1.0;
    BENCHMARK("array: for (i < plates.length) plates[i](x, y)") {
        arr.setParam("k", {v += 1e-6});
        return ev.readRegion(&arr, ctx, hd).at(0, 10, 10);
    };
    BENCHMARK("named inputs: a(x, y) + b(x, y) + ...") {
        named.setParam("k", {v += 1e-6});
        return ev.readRegion(&named, ctx, hd).at(0, 10, 10);
    };
}

TEST_CASE("Input parameters: functions read the input their call passes (ROIs per input)", "[expr][inputs][functions]") {
    Plates p;
    Expression& e = p.script(R"(
input a;
optional input b;
vec4 tap(input src, int dx) { return src(x + dx, y); }
float twice(input s) { return connected(s) ? tap(s, 0).r * 2.0 : -1.0; }   // passed on to another function
out = vec4(tap(a, 0).r, tap(b, 1).r, tap(in, 0).r, twice(b));
)");
    REQUIRE(p.g.connect(e, 0, p.c[0]));  // a = 1
    REQUIRE(p.g.connect(e, 1, p.c[1]));  // b = 2
    CHECK(p.at(e, 3, 3) == 1.0f);
    CHECK(p.at(e, 3, 3, "rgba.green") == 2.0f);
    CHECK(p.at(e, 3, 3, "rgba.blue") == 1.0f);
    CHECK(p.at(e, 3, 3, "rgba.alpha") == 4.0f);
    // Each input gets the reads made through it: a at (x, y), b at (x + 1, y) and (x, y).
    const auto rois = e.getRegionsOfInterest({}, Box2i{0, 0, 10, 10});
    REQUIRE(rois.size() == 2);
    CHECK(rois[0] == (Box2i{0, 0, 10, 10}));
    CHECK(rois[1] == (Box2i{0, 0, 11, 10}));
    REQUIRE(p.g.connect(e, 1, nullptr));
    CHECK(p.at(e, 3, 3, "rgba.alpha") == -1.0f);
}

TEST_CASE("Input array parameters: a whole array or one element (any index), .length and connected()", "[expr][inputs][functions]") {
    Plates p;
    Expression& e = p.script(R"(
input plates[];
float total(input p[]) {
    float s = 0.0;
    for (int i = 0; i < p.length; i++) s += p[i](x, y).r;
    return s;
}
float one(input src) { return connected(src) ? src(x, y).r : -1.0; }
float pick(input p[], int i) { return connected(p[i]) ? one(p[i]) * 10.0 : -10.0; }
int k = x % 4;
out = vec4(total(plates), one(plates[k]), pick(plates, k), one(plates[1]) + one(plates[7]) * 100.0);
)");
    REQUIRE(p.g.connect(e, 0, p.c[0]));
    REQUIRE(p.g.connect(e, 1, p.c[1]));
    REQUIRE(p.g.connect(e, 2, p.c[3]));  // plates = 1, 2, 4
    CHECK(p.at(e, 0, 0) == 7.0f);
    CHECK(p.at(e, 0, 0, "rgba.alpha") == 2.0f - 100.0f);  // plates[7] isn't connected
    for (int x = 0; x < 8; ++x) {
        INFO("x = " << x);
        const float want[] = {1, 2, 4, -1};
        CHECK(p.at(e, x, 2, "rgba.green") == want[x % 4]);
        CHECK(p.at(e, x, 2, "rgba.blue") == (x % 4 < 3 ? want[x % 4] * 10.0f : -10.0f));
    }
}

TEST_CASE("Input parameters: messages and signatures", "[expr][inputs][functions]") {
    CHECK(firstError("input a;\nvec4 f(input s) { return s; }").find("input 's' is read with a position and channel") == 0);
    CHECK(firstError("input a;\nfloat f(input s) { return s(x, y).r; }\nout = vec4(f(2.0));").find("an input parameter takes an input") == 0);
    CHECK(firstError("input a;\nfloat f(input s) { return s(x, y).r; }\nfloat v = 1.0;\nout = vec4(f(v));").find("an input parameter takes an input") == 0);
    CHECK(firstError("input a;\nfloat f(input p[]) { return p[0](x, y).r; }\nout = vec4(f(a));").find("an input array parameter takes an input array") == 0);
    CHECK(firstError("input plates[];\nfloat f(input s) { return s(x, y).r; }\nout = vec4(f(plates));").find("an input parameter takes an input") == 0);
    CHECK(firstError("float f(input p[]) { return p(x, y).r; }").find("'p' is an array of inputs") == 0);
    CHECK(firstError("float f(input s) { return s[0](x, y).r; }").find("'s' is one input, not an array") == 0);
    CHECK(firstError("float f(input p[]) { return p.size; }").find("an input array has '.length'") == 0);
    CHECK(firstError("float f(input p[]) { return connected(p) ? 1.0 : 0.0; }").find("'p' is an array of inputs: ask about one") == 0);
    CHECK(firstError("float f(input p[4]) { return 1.0; }").find("an input array parameter has no length") == 0);
    CHECK(firstError("float f(input s, float s) { return 1.0; }").find("'s' is already a parameter") == 0);
    CHECK(firstError("input plates[];\nfloat f(input s) { return s(x, y).r; }\nout = vec4(f(plates[0.5]));").find("an input array's index must be an int") == 0);
    // Fine: a function nobody calls, and connected() asked only through a parameter.
    CHECK(firstError("float f(input s) { return connected(s) ? s(x, y).r : 0.0; }").empty());
    const CompileResult r = compile("input plates[];\nfloat total(input p[], input one, float w) { return p[0](x, y).r + one(x, y).r * w; }", HostInterface{}, {.jit = false});
    REQUIRE(r.program);
    REQUIRE(r.program->functions.size() == 1);
    CHECK(r.program->functions[0].second == "float total(input p[], input one, float w)");
}

TEST_CASE("Input hints: a label and a tooltip on input declarations, with the radii in any order", "[expr][inputs]") {
    Plates p;
    Expression& e = p.script(R"(
input plate "Background" tooltip "The plate under it all" max 4;
optional input matte frames 1 tooltip "Where the grade goes";
input plates[] "Layer";
input raw;
out = plate(x, y) + matte(x, y);
)");
    REQUIRE(e.inputNames() == std::vector<std::string>{"plate", "matte", "raw", "plates[0]"});
    CHECK(e.inputLabel(0) == "plate");  // connections and scenes use the names
    CHECK(e.inputTitle(0) == "Background");
    CHECK(e.inputTooltip(0) == "The plate under it all");
    CHECK(e.inputTitle(1) == "matte");
    CHECK(e.inputTooltip(1) == "Where the grade goes");
    CHECK(e.inputTitle(2) == "raw");
    CHECK(e.inputTooltip(2).empty());
    CHECK(e.inputTitle(3) == "Layer 0");  // an array's elements: its label and the index
    REQUIRE(p.g.connect(e, 3, p.c[0]));
    CHECK(e.inputTitle(4) == "Layer 1");
    CHECK(firstError("input plate \"A\" \"B\";\nout = in;") == "this input already has a label; a tooltip goes after `tooltip`: tooltip \"...\"");
    CHECK(firstError("input plate tooltip 3;\nout = in;").rfind("`tooltip` takes its text in quotes", 0) == 0);
    CHECK(firstError("input plate \"A\" max 2 \"B\";\nout = in;").rfind("this input already has a label", 0) == 0);
}
