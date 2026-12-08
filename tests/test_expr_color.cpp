#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "tc/color/color.h"
#include "tc/expr/color_math.h"
#include "tc/expr/compile.h"
#include "tc/expr/jit.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"

using namespace tc::expr;
using tc::color::Config;
using tc::core::Box2i;
using tc::graph::RenderContext;
using tc::nodes::Expression;

namespace {

struct UseConfig {
    explicit UseConfig(std::shared_ptr<const Config> c) { Config::setCurrent(std::move(c)); }
    ~UseConfig() { Config::setCurrent(nullptr); }
};

std::shared_ptr<const Config> cgConfig() {
    std::string error;
    return Config::load("ocio://default", error);
}

std::string firstError(const std::string& src) {
    const CompileResult r = compile(src, {}, {.jit = false});
    for (const Diagnostic& d : r.diagnostics.items())
        if (d.severity == Diagnostic::Severity::Error) return d.message;
    return {};
}

// The script on both backends over `box`; the interpreter's pixels (REQUIREs the JIT's are the same bits).
tc::image::ImageBuffer render(const std::string& src, Box2i box) {
    tc::graph::Graph g;
    auto& e = g.create<Expression>();
    e.setFormat(box);
    e.setClampAlpha(false);
    const auto& d = e.setSource(src);
    INFO(formatDiagnostics(src, d));
    REQUIRE_FALSE(d.hasErrors());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    e.setBackend(Backend::Interpreter);
    auto a = ev.readRegion(&e, RenderContext{1.0}, box);
    if (kJitAvailable) {
        tc::render::TileCache cache2(64ull << 20);
        tc::render::Evaluator ev2(cache2);
        e.setBackend(Backend::Jit);
        const auto b = ev2.readRegion(&e, RenderContext{1.0}, box);
        for (int c = 0; c < a.channelCount(); ++c)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x) {
                    const float u = a.at(c, x, y), v = b.at(c, x, y);
                    if (std::memcmp(&u, &v, sizeof u) != 0) FAIL("JIT differs at " << x << "," << y << " channel " << c << ": " << u << " vs " << v);
                }
    }
    return a;
}

// colour (x, y): a spread of colours in 0..1 with some saturated ones.
const char* kColours = "vec3 c = vec3(float(x) / 31.0, float(y) / 15.0, fract(float(x * 7 + y * 3) / 13.0));\n";

}  // namespace

TEST_CASE("Colour shorthands: every pair round-trips", "[expr][color]") {
    UseConfig use(Config::builtinSrgb());
    constexpr Box2i box{0, 0, 32, 16};
    const std::vector<std::pair<std::string, double>> pairs = {
        {"hsv", 1e-5}, {"hsl", 1e-5}, {"hsi", 1e-4}, {"cmy", 1e-6}, {"xyz", 1e-5}, {"yxy", 1e-5}, {"lab", 1e-4}, {"lch", 1e-4},
        {"luv", 1e-4}, {"lchuv", 1e-4}, {"oklab", 1e-4}, {"oklch", 1e-4}, {"ycbcr", 1e-5}, {"ypbpr", 1e-5}, {"yiq", 1e-5}, {"yuv", 1e-5},
        {"ictcp", 1e-4}, {"uvprime", 1e-5}};
    for (const auto& [space, tol] : pairs) {
        INFO(space);
        const auto img = render(std::string(kColours) + "out.rgb = " + space + "_to_rgb(rgb_to_" + space + "(c));\nout.a = 1.0;", box);
        double worst = 0.0;
        for (int y = 1; y < box.y2; ++y)  // row 0: blacks (HSI / Luv of black lose hue, which is fine)
            for (int x = 1; x < box.x2; ++x) {
                const double c[3] = {x / 31.0, y / 15.0, std::fmod((x * 7 + y * 3) / 13.0, 1.0)};
                for (int k = 0; k < 3; ++k) worst = std::max(worst, std::fabs(img.at(k, x, y) - c[k]));
            }
        CHECK(worst < tol);
    }
    // The double kinds and vec4 (alpha untouched) work too.
    const auto img = render("dvec4 c = dvec4(0.2, 0.4, 0.6, 0.5);\nout = vec4(lab_to_rgb(rgb_to_lab(c)));", Box2i{0, 0, 4, 4});
    CHECK(std::fabs(img.at(1, 1, 1) - 0.4f) < 1e-6f);
    CHECK(img.at(3, 1, 1) == 0.5f);
}

TEST_CASE("Colour shorthands: reference values", "[expr][color]") {
    const auto& m = Config::builtinSrgb()->xyz();
    double M[18];
    std::copy(m.toXyz.begin(), m.toXyz.end(), M);
    std::copy(m.fromXyz.begin(), m.fromXyz.end(), M + 9);
    auto at = [&](ColorOp op, std::array<double, 3> v, int standard = 1) {
        colorMath(op, standard, M, v.data());
        return v;
    };
    auto near = [](std::array<double, 3> a, std::array<double, 3> b, double tol) {
        for (int k = 0; k < 3; ++k)
            if (std::fabs(a[k] - b[k]) > tol) return false;
        return true;
    };
    // Linear Rec.709 red, the standard references (D65).
    CHECK(near(at(ColorOp::RgbToXyz, {1, 0, 0}), {0.4124, 0.2126, 0.0193}, 1e-3));
    CHECK(near(at(ColorOp::RgbToLab, {1, 1, 1}), {100, 0, 0}, 1e-3));
    CHECK(near(at(ColorOp::RgbToLab, {1, 0, 0}), {53.24, 80.09, 67.20}, 0.05));
    CHECK(near(at(ColorOp::RgbToLuv, {1, 0, 0}), {53.24, 175.01, 37.76}, 0.1));
    CHECK(near(at(ColorOp::RgbToOklab, {1, 0, 0}), {0.62796, 0.22486, 0.12585}, 2e-4));
    CHECK(near(at(ColorOp::RgbToOklab, {1, 1, 1}), {1, 0, 0}, 2e-4));
    CHECK(near(at(ColorOp::RgbToYxy, {1, 1, 1}), {1, 0.3127, 0.3290}, 1e-4));
    CHECK(near(at(ColorOp::RgbToHsv, {1, 0, 0}), {0, 1, 1}, 1e-12));
    CHECK(near(at(ColorOp::RgbToHsv, {0, 0, 1}), {2.0 / 3.0, 1, 1}, 1e-12));
    CHECK(near(at(ColorOp::RgbToHsl, {1, 0, 0}), {0, 1, 0.5}, 1e-12));
    CHECK(near(at(ColorOp::RgbToYpbpr, {1, 0, 0}), {0.2126, -0.114572, 0.5}, 1e-5));
    CHECK(near(at(ColorOp::RgbToYpbpr, {1, 0, 0}, 0), {0.299, -0.168736, 0.5}, 1e-5));
    CHECK(near(at(ColorOp::RgbToYcbcr, {1, 1, 1}), {235.0 / 255.0, 128.0 / 255.0, 128.0 / 255.0}, 1e-9));
    CHECK(near(at(ColorOp::RgbToYiq, {1, 0, 0}), {0.299, 0.595716, 0.211456}, 1e-6));
    CHECK(near(at(ColorOp::RgbToCmy, {0.25, 0.5, 1}), {0.75, 0.5, 0}, 1e-12));
    // BT.2100: white at 100 nits is PQ 0.508; no chroma. Rec.709 white's chromaticity is D65's.
    CHECK(near(at(ColorOp::RgbToIctcp, {1, 1, 1}), {0.50808, 0, 0}, 2e-4));
    CHECK(near(at(ColorOp::RgbToUvprime, {1, 1, 1}), {1, 0.19783, 0.46832}, 2e-5));  // from x 0.3127, y 0.3290
    const auto lch = at(ColorOp::RgbToLch, {1, 0, 0});
    CHECK(std::fabs(lch[1] - std::hypot(80.09, 67.20)) < 0.1);
    CHECK(std::fabs(lch[2] - 39.999) < 0.05);  // degrees
}

TEST_CASE("Colour: the working space's XYZ matrix comes from the config", "[expr][color]") {
    if (!tc::color::kOcioAvailable) return;
    const auto cg = cgConfig();
    REQUIRE(cg);
    const auto& m = cg->xyz();
    CHECK_THAT(m.note, Catch::Matchers::ContainsSubstring("aces_interchange"));
    // ACEScg white (D60) lands on D65 white (Bradford-adapted).
    const double w[3] = {m.toXyz[0] + m.toXyz[1] + m.toXyz[2], m.toXyz[3] + m.toXyz[4] + m.toXyz[5], m.toXyz[6] + m.toXyz[7] + m.toXyz[8]};
    CHECK(std::fabs(w[0] - 0.3127 / 0.3290) < 1e-3);
    CHECK(std::fabs(w[1] - 1.0) < 1e-4);
    CHECK(std::fabs(w[2] - (1 - 0.3127 - 0.3290) / 0.3290) < 1e-3);
    // Lab of Rec.709 red is the same whatever space it arrives in.
    UseConfig use(cg);
    const auto img = render("vec3 c = color_transform(vec3(1.0, 0.0, 0.0), \"Linear Rec.709 (sRGB)\", \"ACEScg\");\nout.rgb = rgb_to_lab(c);", Box2i{0, 0, 2, 2});
    CHECK(std::fabs(img.at(0, 0, 0) - 53.24f) < 0.1f);
    CHECK(std::fabs(img.at(1, 0, 0) - 80.09f) < 0.2f);
    CHECK(std::fabs(img.at(2, 0, 0) - 67.20f) < 0.2f);
}

TEST_CASE("color_transform and color_display: OCIO's processors, colorspace params", "[expr][color]") {
    {  // The built-in config: sRGB <-> linear.
        UseConfig use(Config::builtinSrgb());
        const auto img = render("out.rgb = color_transform(vec3(0.5, 0.25, 1.0), \"sRGB\", \"linear\");", Box2i{0, 0, 2, 2});
        CHECK(std::fabs(img.at(0, 0, 0) - float(tc::color::srgbToLinear(0.5))) < 1e-6f);
        CHECK(std::fabs(img.at(1, 0, 0) - float(tc::color::srgbToLinear(0.25))) < 1e-6f);
    }
    if (!tc::color::kOcioAvailable) return;
    const auto cg = cgConfig();
    REQUIRE(cg);
    UseConfig use(cg);
    float r = 0.18f, g = 0.5f, b = 0.9f;
    cg->processor("ACEScg", "sRGB Encoded Rec.709 (sRGB)").apply(&r, &g, &b, 1);
    const auto img = render("out.rgb = color_transform(vec3(0.18, 0.5, 0.9), \"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\");", Box2i{0, 0, 2, 2});
    CHECK(std::fabs(img.at(0, 1, 1) - r) < 1e-6f);
    CHECK(std::fabs(img.at(2, 1, 1) - b) < 1e-6f);
    // A display and back (Un-tone-mapped inverts).
    const auto round = render(std::string(kColours) + "vec3 d = color_display(c * 0.8, \"sRGB - Display\", \"Un-tone-mapped\", forward);\n"
                                                      "out.rgb = color_display(d, \"sRGB - Display\", \"Un-tone-mapped\", inverse);",
                              Box2i{0, 0, 32, 16});
    double worst = 0.0;
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 32; ++x) worst = std::max(worst, std::fabs(round.at(1, x, y) - 0.8 * y / 15.0));
    CHECK(worst < 1e-4);
    float dr = 0.18f, dg = 0.18f, db = 0.18f;
    cg->displayProcessor("sRGB - Display", "ACES 1.0 - SDR Video").apply(&dr, &dg, &db, 1);
    const auto disp = render("out.rgb = color_display(vec3(0.18), \"sRGB - Display\", \"ACES 1.0 - SDR Video\", forward);", Box2i{0, 0, 2, 2});
    CHECK(std::fabs(disp.at(0, 0, 0) - dr) < 1e-6f);

    // A colorspace param: the knob, its default, edits (re-render), scenes and undo.
    tc::graph::Graph gr;
    auto& e = gr.create<Expression>();
    e.setFormat(Box2i{0, 0, 4, 4});
    REQUIRE(e.setSource("param colorspace src = \"sRGB Encoded Rec.709 (sRGB)\" \"Source\";\nout.rgb = color_transform(vec3(0.5), src, \"Linear Rec.709 (sRGB)\");").empty());
    tc::graph::Knob* k = e.knob("src");
    REQUIRE(k);
    CHECK(k->kind() == tc::graph::KnobKind::Text);
    CHECK(k->text() == "sRGB Encoded Rec.709 (sRGB)");
    CHECK(k->hints().typeName == "colorspace");
    CHECK(k->hints().label == "Source");
    tc::render::TileCache cache(16ull << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{1.0};
    CHECK(std::fabs(ev.sample(e, ctx, 1, 1, "rgba.red") - 0.214041f) < 1e-5f);
    const auto key = ev.nodeHash(e, ctx);
    tc::scene::History h(gr);
    e.setParamText("src", "Linear Rec.709 (sRGB)");
    h.commit();
    CHECK(ev.nodeHash(e, ctx) != key);
    CHECK(std::fabs(ev.sample(e, ctx, 1, 1, "rgba.red") - 0.5f) < 1e-6f);
    const std::string text = tc::scene::save(gr);
    CHECK(text.find("\"text\": \"Linear Rec.709 (sRGB)\"") != std::string::npos);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    CHECK(static_cast<Expression*>(g2.nodes()[0])->knob("src")->text() == "Linear Rec.709 (sRGB)");
    REQUIRE(h.undo());
    CHECK(e.knob("src")->text() == "sRGB Encoded Rec.709 (sRGB)");
    CHECK_THROWS(e.setParamText("nope", "x"));
    e.setParamText("src", "Nope");
    CHECK_THROWS_WITH(ev.sample(e, ctx, 1, 1, "rgba.red"), Catch::Matchers::ContainsSubstring("no colorspace 'Nope'"));
}

TEST_CASE("color_cdl: the ASC CDL in the colour's precision, both backends", "[expr][color]") {
    UseConfig use(Config::builtinSrgb());
    constexpr Box2i box{0, 0, 32, 16};
    const auto img = render(std::string(kColours) + "c = c * 1.4 - 0.2;\n"  // some negatives
                                                      "out = color_cdl(vec4(c, 0.25), vec3(1.2, 0.9, 1.0), vec3(0.01, -0.02, 0.0), vec3(1.1, 0.8, 1.0), 0.7);",
                            box);
    for (int y = 0; y < 16; y += 3)
        for (int x = 0; x < 32; x += 5) {
            const float c[3] = {float(x) / 31.0f * 1.4f - 0.2f, float(y) / 15.0f * 1.4f - 0.2f,
                                (float(x * 7 + y * 3) / 13.0f - std::floor(float(x * 7 + y * 3) / 13.0f)) * 1.4f - 0.2f};
            const float slope[3] = {1.2f, 0.9f, 1.0f}, offset[3] = {0.01f, -0.02f, 0.0f}, power[3] = {1.1f, 0.8f, 1.0f};
            float v[3];
            for (int i = 0; i < 3; ++i) {
                const float t = c[i] * slope[i] + offset[i];
                v[i] = t > 0.0f ? std::pow(t, power[i]) : t;
            }
            const float l = 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
            for (int i = 0; i < 3; ++i) CHECK(std::fabs(img.at(i, x, y) - (l + 0.7f * (v[i] - l))) < 1e-5f);
            CHECK(img.at(3, x, y) == 0.25f);  // alpha passes
        }
    // Scalars splat; doubles stay double; identity values change nothing.
    const auto id = render(std::string(kColours) + "out.rgb = vec3(color_cdl(dvec3(c), 1.0, 0.0, 1.0, 1.0));", box);
    CHECK(id.at(0, 10, 5) == float(10) / 31.0f);
    CHECK_THAT(firstError("out.rgb = color_cdl(vec2(1.0), 1.0, 0.0, 1.0, 1.0);"), Catch::Matchers::StartsWith("'color_cdl' takes a colour"));
    CHECK_THAT(firstError("out.rgb = color_cdl(vec3(1.0), vec2(1.0), 0.0, 1.0, 1.0);"), Catch::Matchers::StartsWith("the slope of 'color_cdl' is a vec3"));
    CHECK_THAT(firstError("out.rgb = color_cdl(vec3(1.0), 1.0, 0.0, 1.0, vec3(1.0));"), Catch::Matchers::StartsWith("the saturation of 'color_cdl' is a number"));
}

TEST_CASE("Display params and color_look: knobs with a display and view, OCIO looks", "[expr][color]") {
    if (!tc::color::kOcioAvailable) return;
    const auto cg = cgConfig();
    REQUIRE(cg);
    {
        UseConfig use(cg);
        tc::graph::Graph gr;
        auto& e = gr.create<Expression>();
        e.setFormat(Box2i{0, 0, 4, 4});
        REQUIRE(e.setSource("param display dv \"Show\";\nout.rgb = color_display(vec3(0.18, 0.4, 0.9), dv, forward);").empty());
        tc::graph::Knob* k = e.knob("dv");
        REQUIRE(k);
        CHECK(k->kind() == tc::graph::KnobKind::Text);
        CHECK(k->hints().typeName == "display");
        CHECK(k->text().empty());
        tc::render::TileCache cache(16ull << 20);
        tc::render::Evaluator ev(cache);
        const RenderContext ctx{1.0};
        auto expect = [&](const std::string& d, const std::string& v) {
            float r = 0.18f, g = 0.4f, b = 0.9f;
            cg->displayProcessor(d, v).apply(&r, &g, &b, 1);
            CHECK(std::fabs(ev.sample(e, ctx, 1, 1, "rgba.red") - r) < 1e-6f);
            CHECK(std::fabs(ev.sample(e, ctx, 1, 1, "rgba.blue") - b) < 1e-6f);
        };
        expect(cg->defaultDisplay(), cg->defaultView(cg->defaultDisplay()));  // empty: the config's defaults
        e.setParamText("dv", "sRGB - Display\nUn-tone-mapped");
        expect("sRGB - Display", "Un-tone-mapped");
        // Saved as text; a bad view is a render error naming the line.
        tc::graph::Graph g2;
        REQUIRE(tc::scene::load(tc::scene::save(gr), g2).ok);
        CHECK(static_cast<Expression*>(g2.nodes()[0])->knob("dv")->text() == "sRGB - Display\nUn-tone-mapped");
        e.setParamText("dv", "sRGB - Display\nNope");
        CHECK_THROWS_WITH(ev.sample(e, ctx, 1, 1, "rgba.red"), Catch::Matchers::ContainsSubstring("line 2"));
        CHECK_THAT(firstError("param display dv;\nout.rgb = vec3(dv);"), Catch::Matchers::StartsWith("'dv' is a display and view, not a value"));
        CHECK_THAT(firstError("param display dv = \"x\";\nout = in;"), Catch::Matchers::StartsWith("a display param has no"));
        CHECK_THAT(firstError("out.rgb = color_look(vec3(1.0), \"nope\", forward);"), Catch::Matchers::StartsWith("no look 'nope'"));
    }
    // A config with a look: a CDL doubling slope, in its scene-linear space.
    const auto dir = std::filesystem::temp_directory_path() / ("tc_look_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    const auto path = dir / "config.ocio";
    {
        std::ofstream f(path);
        f << "ocio_profile_version: 2\n"
             "roles:\n  default: linear\n  scene_linear: linear\n"
             "file_rules:\n  - !<Rule> {name: Default, colorspace: linear}\n"
             "displays:\n  Screen:\n    - !<View> {name: Raw, colorspace: linear}\n"
             "active_displays: [Screen]\nactive_views: [Raw]\n"
             "looks:\n  - !<Look>\n    name: brighter\n    process_space: linear\n    transform: !<CDLTransform> {slope: [2, 2, 2]}\n"
             "colorspaces:\n  - !<ColorSpace>\n    name: linear\n    isdata: false\n";
    }
    std::string error;
    const auto lc = Config::load(path.string(), error);
    INFO(error);
    REQUIRE(lc);
    CHECK(lc->looks() == std::vector<std::string>{"brighter"});
    UseConfig use(lc);
    const auto img = render("out.rgb = color_look(vec3(0.1, 0.2, 0.3), \"brighter\", forward);\n"
                            "out.a = color_look(vec3(0.4), \"brighter\", inverse).r;",
                            Box2i{0, 0, 2, 2});
    CHECK(std::fabs(img.at(0, 0, 0) - 0.2f) < 1e-6f);
    CHECK(std::fabs(img.at(2, 0, 0) - 0.6f) < 1e-6f);
    CHECK(std::fabs(img.at(3, 0, 0) - 0.2f) < 1e-6f);
    std::filesystem::remove_all(dir);
}

TEST_CASE("Colour functions: messages", "[expr][color]") {
    if (!tc::color::kOcioAvailable) return;
    UseConfig use(cgConfig());
    CHECK_THAT(firstError("out.rgb = color_transform(vec3(1.0), \"sRGB Encoded Rec.709\", \"ACEScg\");"),
               Catch::Matchers::Equals("the colorspace to convert from: no colorspace 'sRGB Encoded Rec.709' in the OCIO config (ocio://default); "
                                       "did you mean 'sRGB Encoded Rec.709 (sRGB)'?"));
    CHECK_THAT(firstError("float t = 1.0;\nout.rgb = color_transform(vec3(1.0), t, \"ACEScg\");"),
               Catch::Matchers::StartsWith("the colorspace to convert from is a colorspace: its name in quotes"));
    CHECK_THAT(firstError("out.rgb = \"ACEScg\";"), Catch::Matchers::StartsWith("text in quotes only names a colorspace"));
    CHECK_THAT(firstError("out.rgb = color_display(vec3(1.0), \"sRGB - Display\", \"ACES\", forward);"),
               Catch::Matchers::StartsWith("the display 'sRGB - Display' has no view 'ACES'; did you mean 'ACES 1.0 - SDR Video'?"));
    CHECK_THAT(firstError("out.rgb = color_display(vec3(1.0), \"sRGB\", \"Raw\", forward);"), Catch::Matchers::StartsWith("no display 'sRGB'"));
    CHECK_THAT(firstError("out.rgb = color_display(vec3(1.0), \"sRGB - Display\", \"Raw\", backwards);"),
               Catch::Matchers::StartsWith("the direction of 'color_display' is forward"));
    CHECK_THAT(firstError("param colorspace src;\nout.rgb = vec3(src);"), Catch::Matchers::StartsWith("'src' is a colorspace, not a value"));
    CHECK_THAT(firstError("param colorspace src;\nout.rgb = color_transform(vec3(src@(1)), src, src);"), Catch::Matchers::ContainsSubstring("no @(...)"));
    CHECK_THAT(firstError("param colorspace src = \"nope\";\nout = in;"), Catch::Matchers::StartsWith("the default of 'src': no colorspace 'nope'"));
    CHECK_THAT(firstError("param colorspace src = 1.0;\nout = in;"), Catch::Matchers::StartsWith("a colorspace param's default is a colorspace's name in quotes"));
    CHECK_THAT(firstError("out.rgb = rgb_to_hsv(vec2(1.0)).xyy;"), Catch::Matchers::StartsWith("'rgb_to_hsv' takes a colour: a vec3 or vec4"));
    CHECK_THAT(firstError("out.rgb = rgb_to_ycbcr(vec3(1.0), rec999);"), Catch::Matchers::StartsWith("the standard of 'rgb_to_ycbcr' is rec601"));
    CHECK_THAT(firstError("out.rgb = rgb_to_hsv(vec3(1.0), rec601);"), Catch::Matchers::StartsWith("'rgb_to_hsv' takes one colour"));
    CHECK_THAT(firstError("float inverse = 1.0;\nout = vec4(inverse);"), Catch::Matchers::StartsWith("'inverse' is a colour keyword"));
    CHECK(firstError("input A;\nparam colorspace src;\nparam colorspace dst = \"ACEScct\";\nvec4 c = in;\n"
                     "out = color_transform(c, src, dst);\nout.rgb = rgb_to_oklch(color_display(c.rgb, \"sRGB - Display\", \"Raw\", inverse, dst));")
              .empty());
}

TEST_CASE("Colour calls batched per chunk of a row (JIT) give the interpreter's bits", "[expr][color]") {
    UseConfig use(cgConfig());
    // Which scripts the JIT splits (its IR has a segment after each batched call).
    auto splits = [](const std::string& src) {
        int n = 0;
#if defined(TC_HAS_JIT)
        const CompileResult r = compile(src, {}, {.jit = false});
        REQUIRE(r.ok());
        const std::string ll = jitDumpIR(r.program->function);
        for (std::size_t at = ll.find(".resume:"); at != std::string::npos; at = ll.find(".resume:", at + 1)) ++n;
#else
        (void)src;
#endif
        return n;
    };
    const std::string colours = std::string(kColours);
    const std::string disp = "\"sRGB - Display\", \"ACES 1.0 - SDR Video\", forward";
    struct Case {
        std::string src;
        int splits;
    };
    const std::vector<Case> cases{
        // One call, float.
        {colours + "out.rgb = color_display(c, " + disp + ");", 1},
        // Two calls; ints, bools, doubles, vectors and a loop's and a branch's results carried across.
        {colours + "int k = x % 7;\nbool odd = y % 2 == 1;\ndouble d = double(x) * 0.1;\nvec4 q = vec4(c, 0.5);\n"
                   "float s = 0.0;\nfor (int i = 0; i < k; ++i) s += 0.01;\nfloat t = 0.0;\nif (odd) t = 0.3; else t = 0.6;\n"
                   "vec3 a = color_transform(c * 2.0, \"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\");\n"
                   "vec3 e = color_display(a * 0.5 + vec3(float(k) * 0.01, s, t), " + disp + ");\n"
                   "out.rgb = odd ? e : a + vec3(float(d));\nout.a = float(k) + q.a + float(d) * 0.001;", 2},
        // Doubles, a vec4 with alpha, a processor that does nothing (the colour stays double).
        {colours + "dvec4 dc = dvec4(dvec3(c) * 1.1d, double(y) * 0.25d);\ndvec4 r = color_transform(dc, \"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\");\n"
                   "dvec3 same = color_transform(dvec3(c) / 3.0d, \"ACEScg\", \"ACEScg\");\n"
                   "out.rgb = vec3(r.rgb * 0.5d + same);\nout.a = float(r.a);", 2},
        // In a branch, after an early return (2026-12-08: batched; pixels around the call carry on).
        {colours + "if (x % 3 == 0) c = color_display(c, " + disp + ");\nout.rgb = c;", 1},
        {colours + "if (x == 5) return vec4(1.0);\nout.rgb = color_display(c, " + disp + ");", 1},
        // A branch with values only on one side, an early return in the other, then a call every
        // remaining pixel makes; and calls in both arms of an if (only the first batches).
        {colours + "float w = 0.5;\nif (x % 4 == 1) {\n  float h = float(y) * 0.1;\n  c = color_transform(c * h, \"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\");\n"
                   "  w = h;\n} else if (x % 4 == 2) {\n  return vec4(c, 7.0);\n}\nout.rgb = color_display(c * w, " + disp + ");\nout.a = w;", 2},
        {colours + "if (y % 2 == 0) c = color_display(c, " + disp + ");\nelse c = color_transform(c, \"ACEScg\", \"ACEScct\");\nout.rgb = c;", 1},
        // Not batched: in a loop (per pixel, the same bits).
        {colours + "for (int i = 0; i < 2; ++i) c = color_transform(c, \"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\");\nout.rgb = c;", 0},
    };
    for (const Case& k : cases) {
        INFO(k.src);
        if (kJitAvailable) CHECK(splits(k.src) == k.splits);
        // Chunks of 64 pixels: rows of 337 (5 full chunks and a part), from x = -37, two tile columns.
        (void)render(k.src, Box2i{-37, -3, 300, 9});
    }
    // Sampled (step 3): chunks of 64 samples; a conditional split too.
    if (kJitAvailable) for (const std::size_t which : {std::size_t{1}, std::size_t{5}}) {
        INFO(cases[which].src);
        tc::graph::Graph g;
        auto& e = g.create<Expression>();
        const Box2i box{-37, -3, 400, 20};
        e.setFormat(box);
        REQUIRE(e.setSource(cases[which].src).empty());
        tc::render::TileCache c1(64ull << 20), c2(64ull << 20);
        tc::render::Evaluator ev1(c1), ev2(c2);
        e.setBackend(Backend::Interpreter);
        const auto a = ev1.sampled(&e, RenderContext{1.0}, box, 3);
        e.setBackend(Backend::Jit);
        const auto b = ev2.sampled(&e, RenderContext{1.0}, box, 3);
        REQUIRE(a.bounds() == b.bounds());
        for (int ch = 0; ch < a.channelCount(); ++ch)
            for (int y = a.bounds().y1; y < a.bounds().y2; ++y)
                for (int x = a.bounds().x1; x < a.bounds().x2; ++x) {
                    const float u = a.at(ch, x, y), v = b.at(ch, x, y);
                    if (std::memcmp(&u, &v, sizeof u) != 0) FAIL("sampled: JIT differs at " << x << "," << y);
                }
    }
}

TEST_CASE("Colour functions cost at 1080p", "[!benchmark][expr][color]") {
    const auto cg = cgConfig();
    if (!cg) return;
    UseConfig use(cg);
    constexpr Box2i hd{0, 0, 1920, 1080};
    tc::graph::Graph g;
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator ev(cache);
    const char* scripts[][2] = {
        {"plain", "param float k = 1.0;\nout = vec4(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25, 1.0);"},
        {"rgb_to_hsv", "param float k = 1.0;\nout.rgb = rgb_to_hsv(vec3(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25));"},
        {"rgb_to_lab", "param float k = 1.0;\nout.rgb = rgb_to_lab(vec3(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25));"},
        {"rgb_to_oklch", "param float k = 1.0;\nout.rgb = rgb_to_oklch(vec3(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25));"},
        {"color_transform ACEScg->sRGB tex", "param float k = 1.0;\nout.rgb = color_transform(vec3(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25), "
                                              "\"ACEScg\", \"sRGB Encoded Rec.709 (sRGB)\");"},
        {"color_display ACES SDR", "param float k = 1.0;\nout.rgb = color_display(vec3(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25), "
                                    "\"sRGB - Display\", \"ACES 1.0 - SDR Video\", forward);"},
        {"color_display ACES SDR, half the pixels in a branch",
         "param float k = 1.0;\nvec3 c = vec3(float(x) / 1920.0 * k, float(y) / 1080.0, 0.25);\n"
         "if ((x / 16 + y) % 2 == 0) c = color_display(c, \"sRGB - Display\", \"ACES 1.0 - SDR Video\", forward);\nout.rgb = c;"},
    };
    double v = 1.0;
    for (const auto& [name, src] : scripts) {
        auto& e = g.create<Expression>();
        e.setFormat(hd);
        REQUIRE(e.setSource(src).empty());
        BENCHMARK(name) {
            e.setParam("k", {v += 1e-6});
            return ev.readRegion(&e, RenderContext{1.0}, hd).at(0, 10, 10);
        };
    }
}
