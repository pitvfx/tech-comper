#include <catch2/catch_test_macros.hpp>

#include <OpenImageIO/imageio.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "tc/graph/graph.h"
#include "tc/io/chan.h"
#include "tc/io/channel_names.h"
#include "tc/io/read.h"
#include "tc/io/write.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

namespace fs = std::filesystem;
using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("tc_write_" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { fs::remove_all(path); }
    std::string file(const char* name) const { return (path / name).string(); }
};

// Distinct per channel and pixel, negative coordinates included.
float value(int c, int x, int y) { return float(c) * 100000.0f + float(y) * 300.0f + float(x) + 0.25f; }

tc::image::ImageBuffer makeImage(Box2i box, const tc::image::ChannelSet& channels) {
    tc::image::ImageBuffer img(box, channels);
    for (int c = 0; c < img.channelCount(); ++c)
        for (int y = box.y1; y < box.y2; ++y)
            for (int x = box.x1; x < box.x2; ++x) img.at(c, x, y) = value(c, x, y);
    return img;
}

}  // namespace

TEST_CASE("Channel names round-trip between tech-comper and files", "[io][write]") {
    using tc::io::fileChannelName;
    using tc::io::tcChannelName;
    CHECK(fileChannelName("rgba.red") == "R");
    CHECK(fileChannelName("rgba.alpha") == "A");
    CHECK(fileChannelName("depth.Z") == "Z");
    CHECK(fileChannelName("diffuse.green") == "diffuse.G");
    CHECK(fileChannelName("motion.u") == "motion.u");
    CHECK(fileChannelName("other.Y") == "Y");
    for (const char* n : {"rgba.red", "rgba.blue", "depth.Z", "diffuse.red", "motion.u", "N.x", "other.Y", "write.weight"})
        CHECK(tcChannelName(fileChannelName(n)) == n);
    CHECK(tc::io::resolveFramePath("/o/out.####.exr", 12) == "/o/out.0012.exr");
}

TEST_CASE("Write then Read gives back the pixels, windows and channels", "[io][write]") {
    TempDir dir;
    const tc::image::ChannelSet channels{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z", "motion.u", "write.weight"};
    const Box2i format{0, 0, 640, 360};
    const Box2i data{-20, -10, 600, 300};  // beyond the format on two sides, inside on the others: several tiles
    const auto img = makeImage(data, channels);
    tc::io::WriteOptions opt;
    opt.format = format;
    const std::string path = dir.file("out.exr");
    REQUIRE(tc::io::writeImage(path, img, opt).empty());
    CHECK_FALSE(fs::exists(dir.path / ".out.tmp.exr"));

    tc::io::Read read(path);
    const auto hdr = read.header(0);
    REQUIRE(hdr->error.empty());
    CHECK(hdr->format == format);
    CHECK(hdr->dataWindow == data);
    CHECK(hdr->channels == channels);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const auto back = ev.readRegion(&read, RenderContext{0.0}, data);
    for (int c = 0; c < int(channels.size()); ++c)
        for (int y : {-10, -1, 0, 255, 256, 299})
            for (int x : {-20, -1, 0, 255, 256, 599}) REQUIRE(back.at(c, x, y) == value(c, x, y));

    // The file itself is y-down: the first scanline is the top row (y = 299 here).
    auto in = OIIO::ImageInput::open(path);
    REQUIRE(in);
    const OIIO::ImageSpec& spec = in->spec();
    CHECK(spec.channelnames[0] == "R");
    CHECK(spec.channelnames[4] == "Z");
    CHECK(spec.full_height == 360);
    float top[7 * 620];
    REQUIRE(in->read_scanline(spec.y, 0, OIIO::TypeDesc::FLOAT, top));
    CHECK(top[0] == value(0, -20, 299));
    in->close();

    // Some channels, as half floats.
    opt.channels = {"rgba.red", "depth.Z"};
    opt.half = true;
    const std::string halfPath = dir.file("half.exr");
    REQUIRE(tc::io::writeImage(halfPath, img, opt).empty());
    tc::io::Read half(halfPath);
    CHECK(half.header(0)->channels == tc::image::ChannelSet{"rgba.red", "depth.Z"});
    const float v = ev.sample(half, RenderContext{0.0}, 10, 5, "rgba.red");
    CHECK(std::abs(v - value(0, 10, 5)) <= value(0, 10, 5) * 1e-3f);  // half precision

    // Errors come back as messages.
    opt.channels = {"nope.x"};
    CHECK(tc::io::writeImage(dir.file("bad.exr"), img, opt).find("doesn't have it") != std::string::npos);
    CHECK_FALSE(tc::io::writeImage(dir.file("missing/dir/x.exr"), img).empty());
}

TEST_CASE("writeFrame renders a script per frame into a pattern", "[io][write]") {
    TempDir dir;
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 300, 200});
    REQUIRE(e.setSource("param float gain = 1.0;\nout = vec4(float(x), float(y), float(frame), 1.0) * gain;").empty());
    e.setParamKey("gain", 1, {1.0}, tc::graph::Interp::Linear);
    e.setParamKey("gain", 3, {3.0}, tc::graph::Interp::Linear);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    tc::io::WriteOptions opt;
    opt.format = e.format();
    const std::string pattern = (dir.path / "gen.####.exr").string();
    for (int f = 1; f <= 3; ++f) REQUIRE(tc::io::writeFrame(ev, e, f, pattern, opt).empty());
    tc::io::Read read(pattern);
    for (int f = 1; f <= 3; ++f) {
        CHECK(read.header(f)->path == (dir.path / ("gen.000" + std::to_string(f) + ".exr")).string());
        CHECK(ev.sample(read, RenderContext{double(f)}, 7, 150, "rgba.green") == 150.0f * float(f));  // gain = frame here
        CHECK(ev.sample(read, RenderContext{double(f)}, 7, 150, "rgba.blue") == float(f) * float(f));
    }
}

TEST_CASE("Column (.chan) files of keys", "[io][write]") {
    TempDir dir;
    const std::string path = dir.file("cam.chan");
    {
        std::ofstream f(path);
        f << "# frame tx ty tz rx ry rz\n1001 1.5 2 3 0 90 0\n\n1002\t1.75 2 3.5 0 91 0\n";
    }
    tc::io::ChanTable t;
    REQUIRE(tc::io::readChanFile(path, t).empty());
    CHECK(t.frames == std::vector<double>{1001, 1002});
    CHECK(t.values[1] == std::vector<double>{1.75, 2, 3.5, 0, 91, 0});
    {
        std::ofstream f(path);
        f << "1 2 3\n4 5\n";
    }
    CHECK(tc::io::readChanFile(path, t) == path + ":2: 2 columns, but the first row has 3");
    {
        std::ofstream f(path);
        f << "1 2 x\n";
    }
    CHECK(tc::io::readChanFile(path, t).find(":1: expected a number") != std::string::npos);
    CHECK(tc::io::readChanFile(dir.file("none.chan"), t).find("can't read") == 0);
}
