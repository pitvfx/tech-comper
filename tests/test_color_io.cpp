// Colour management in Read and Write (needs file I/O).
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <OpenImageIO/imageio.h>

#include <cmath>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "tc/color/color.h"
#include "tc/graph/graph.h"
#include "tc/io/read.h"
#include "tc/io/write.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"

namespace fs = std::filesystem;
using tc::color::Config;
using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("tc_color_" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { fs::remove_all(path); }
    std::string file(const char* name) const { return (path / name).string(); }
};

// The config for one test; the default lookup again afterwards.
struct UseConfig {
    explicit UseConfig(std::shared_ptr<const Config> c) { Config::setCurrent(std::move(c)); }
    ~UseConfig() { Config::setCurrent(nullptr); }
};

// An 8-bit RGBA PNG of w x 1 with red = i, green = 255 - i, blue = 128, alpha = i (file values),
// or 255 when opaque: OIIO's PNG reader associates alpha (rgb changes where alpha < 1 and rgb != alpha).
void writePng(const std::string& path, int w, bool opaque = false) {
    std::vector<unsigned char> px(std::size_t(w) * 4);
    for (int i = 0; i < w; ++i) {
        px[std::size_t(i) * 4 + 0] = (unsigned char)i;
        px[std::size_t(i) * 4 + 1] = (unsigned char)(255 - i);
        px[std::size_t(i) * 4 + 2] = 128;
        px[std::size_t(i) * 4 + 3] = (unsigned char)(opaque ? 255 : i);
    }
    OIIO::ImageSpec spec(w, 1, 4, OIIO::TypeDesc::UINT8);
    auto out = OIIO::ImageOutput::create(path);
    REQUIRE(out);
    REQUIRE(out->open(path, spec));
    REQUIRE(out->write_image(OIIO::TypeDesc::UINT8, px.data()));
    REQUIRE(out->close());
}

}  // namespace

TEST_CASE("Read: 8-bit files are linearised from sRGB automatically; alpha isn't; a colorspace can be chosen", "[io][color]") {
    UseConfig use(Config::builtinSrgb());
    TempDir dir;
    const std::string png = dir.file("ramp.png");
    writePng(png, 256);
    tc::graph::Graph g;
    auto& r = g.create<tc::io::Read>(png);
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx{1.0};
    CHECK_FALSE(r.header(1.0)->floatData);
    CHECK(r.resolvedColorspace(1.0) == "sRGB");
    for (int i : {0, 1, 10, 64, 128, 200, 255}) {
        INFO("i = " << i);
        CHECK(std::fabs(ev.sample(r, ctx, i, 0, "rgba.red") - float(tc::color::srgbToLinear(i / 255.0))) < 1e-6f);
        CHECK(std::fabs(ev.sample(r, ctx, i, 0, "rgba.alpha") - float(i / 255.0)) < 1e-6f);  // never converted
    }
    const auto before = ev.nodeHash(r, ctx);
    r.setColorspace("linear");  // as it is in the file
    CHECK(ev.nodeHash(r, ctx) != before);
    CHECK(std::fabs(ev.sample(r, ctx, 128, 0, "rgba.red") - 128.0f / 255.0f) < 1e-6f);
    r.setColorspace("nope");
    CHECK_THROWS_WITH(ev.sample(r, ctx, 1, 0, "rgba.red"), "tc::io::Read: " + png + ": no colorspace 'nope' in the built-in sRGB config (it has linear and sRGB)");
}

TEST_CASE("Write: EXR as it is, PNG in sRGB; a round trip comes back within an 8-bit step", "[io][color][write]") {
    UseConfig use(Config::builtinSrgb());
    TempDir dir;
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 64, 4});
    e.setClampAlpha(false);
    // Alpha 1: OIIO's PNG writer takes rgb as premultiplied and divides by alpha (not colour).
    REQUIRE(e.setSource("out = vec4(float(x) / 63.0, 0.5, 0.0, 1.0);").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    auto& w = g.create<tc::io::Write>();
    REQUIRE(g.connect(w, 0, &e));
    CHECK(tc::io::autoWriteColorspace("a.exr").empty());
    CHECK(tc::io::autoWriteColorspace("a.png") == "sRGB");
    CHECK(tc::io::autoWriteColorspace("a.tif").empty());
    // PNG: the file holds sRGB-encoded values.
    w.setPath(dir.file("out.####.png"));
    REQUIRE(w.render(ev, 1.0).empty());
    auto in = OIIO::ImageInput::open(dir.file("out.0001.png"));
    REQUIRE(in);
    std::vector<unsigned char> px(64 * 4 * 4);
    REQUIRE(in->read_image(0, 0, 0, 4, OIIO::TypeDesc::UINT8, px.data()));  // the form OIIO 2 and 3 both have
    in->close();
    const int x = 32;
    CHECK(int(px[std::size_t(x) * 4 + 0]) == int(std::lround(tc::color::linearToSrgb(x / 63.0) * 255.0)));
    CHECK(int(px[std::size_t(x) * 4 + 1]) == int(std::lround(tc::color::linearToSrgb(0.5) * 255.0)));
    CHECK(int(px[std::size_t(x) * 4 + 3]) == 255);
    // Read back (automatic sRGB): within an 8-bit step of the linear value.
    auto& r = g.create<tc::io::Read>(dir.file("out.####.png"));
    for (int i = 0; i < 64; i += 7) {
        const double want = i / 63.0, got = ev.sample(r, RenderContext{1.0}, i, 0, "rgba.red");
        const double step = tc::color::srgbToLinear(std::min(1.0, tc::color::linearToSrgb(want) + 1.0 / 255.0)) - want;
        CHECK(std::fabs(got - want) <= step + 1e-6);
    }
    // EXR: bit for bit.
    w.setPath(dir.file("out.####.exr"));
    REQUIRE(w.render(ev, 1.0).empty());
    auto& rx = g.create<tc::io::Read>(dir.file("out.####.exr"));
    CHECK(rx.resolvedColorspace(1.0) == "linear");
    CHECK(ev.sample(rx, RenderContext{1.0}, 17, 2, "rgba.red") == ev.sample(e, RenderContext{1.0}, 17, 2, "rgba.red"));
    // A chosen colorspace on an EXR.
    w.setColorspace("sRGB");
    REQUIRE(w.render(ev, 1.0).empty());
    rx.reload();
    CHECK(std::fabs(ev.sample(rx, RenderContext{1.0}, 17, 2, "rgba.red") - float(tc::color::linearToSrgb(17 / 63.0))) < 1e-6f);
    // Saved, loaded and undone.
    tc::scene::History h(g);
    auto& rp = static_cast<tc::io::Read&>(*g.findById(r.id()));
    rp.setColorspace("linear");
    h.commit();
    const std::string text = tc::scene::save(g);
    CHECK(text.find("\"colorspace\": \"linear\"") != std::string::npos);
    CHECK(text.find("\"colorspace\": \"sRGB\"") != std::string::npos);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    CHECK(tc::scene::save(g2) == text);
    REQUIRE(h.undo());
    CHECK(rp.colorspace().empty());
}

TEST_CASE("Read with OCIO's built-in config: an sRGB PNG goes to ACEScg", "[io][color]") {
    if (!tc::color::kOcioAvailable) return;
    std::string error;
    const auto cg = Config::load("ocio://default", error);
    REQUIRE(cg);
    UseConfig use(cg);
    TempDir dir;
    const std::string png = dir.file("ramp.png");
    writePng(png, 256, true);
    tc::graph::Graph g;
    auto& r = g.create<tc::io::Read>(png);
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    CHECK(r.resolvedColorspace(1.0) == "sRGB Encoded Rec.709 (sRGB)");
    float rr = 200 / 255.0f, gg = 55 / 255.0f, bb = 128 / 255.0f;
    cg->processor("sRGB Encoded Rec.709 (sRGB)", "ACEScg").apply(&rr, &gg, &bb, 1);
    const RenderContext ctx{1.0};
    // OCIO's vector code (whole rows) and its scalar code (one pixel) differ in the last bits.
    CHECK(std::fabs(ev.sample(r, ctx, 200, 0, "rgba.red") - rr) < 1e-6f);
    CHECK(std::fabs(ev.sample(r, ctx, 200, 0, "rgba.green") - gg) < 1e-6f);
    CHECK(std::fabs(ev.sample(r, ctx, 200, 0, "rgba.blue") - bb) < 1e-6f);
}

TEST_CASE("Premultiplied Read and Write: rgb divided by alpha around the colour conversion", "[io][color][write]") {
    UseConfig use(Config::builtinSrgb());
    TempDir dir;
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 64, 2});
    // Premultiplied: rgb = colour * alpha; alpha 0 at x = 0 with rgb kept (an additive glow).
    REQUIRE(e.setSource("float a = float(x) / 63.0;\nout = vec4(vec3(0.25, 0.5, 0.75) * a, a);\nif (x == 0) out.rgb = vec3(0.1);").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    auto& w = g.create<tc::io::Write>();
    REQUIRE(g.connect(w, 0, &e));
    w.setPath(dir.file("p.####.exr"));
    w.setColorspace("sRGB");
    w.setPremultiplied(true);
    w.setChannels({"rgba.red", "rgba.green", "rgba.blue"});  // alpha not written, still used
    REQUIRE(w.render(ev, 1.0).empty());
    auto& r = g.create<tc::io::Read>(dir.file("p.####.exr"));
    r.setColorspace("linear");  // the file's values
    const RenderContext ctx{1.0};
    for (int x : {1, 20, 63}) {
        INFO("x = " << x);
        const double a = x / 63.0;
        CHECK(std::fabs(ev.sample(r, ctx, x, 0, "rgba.red") - float(tc::color::linearToSrgb(0.25) * a)) < 1e-6f);
        CHECK(std::fabs(ev.sample(r, ctx, x, 0, "rgba.green") - float(tc::color::linearToSrgb(0.5) * a)) < 1e-6f);
    }
    CHECK(std::fabs(ev.sample(r, ctx, 0, 0, "rgba.red") - float(tc::color::linearToSrgb(0.1))) < 1e-6f);  // alpha 0: converted as it is
    // All channels, read back premultiplied from sRGB: the linear values again.
    w.setChannels({});
    REQUIRE(w.render(ev, 1.0).empty());
    r.reload();
    const auto before = ev.nodeHash(r, ctx);
    r.setColorspace("sRGB");
    r.setPremultiplied(true);
    CHECK(ev.nodeHash(r, ctx) != before);
    for (int x : {0, 1, 20, 63}) {
        INFO("x = " << x);
        CHECK(std::fabs(ev.sample(r, ctx, x, 1, "rgba.blue") - ev.sample(e, ctx, x, 1, "rgba.blue")) < 1e-6f);
        CHECK(ev.sample(r, ctx, x, 1, "rgba.alpha") == ev.sample(e, ctx, x, 1, "rgba.alpha"));
    }
    // Saved and loaded; omitted when off.
    const std::string text = tc::scene::save(g);
    std::size_t n = 0;
    for (std::size_t p = text.find("\"premultiplied\": true"); p != std::string::npos; p = text.find("\"premultiplied\": true", p + 1)) ++n;
    CHECK(n == 2);
    tc::graph::Graph g2;
    REQUIRE(tc::scene::load(text, g2).ok);
    CHECK(tc::scene::save(g2) == text);
    r.setPremultiplied(false);
    w.setPremultiplied(false);
    CHECK(tc::scene::save(g).find("premultiplied") == std::string::npos);
}
