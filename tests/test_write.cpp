#include <bit>
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>

#include <OpenImageIO/imageio.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "tc/color/color.h"
#include "tc/graph/graph.h"
#include "tc/io/chan.h"
#include "tc/io/channel_names.h"
#include "tc/io/read.h"
#include "tc/io/write.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/scene/scene_file.h"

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

TEST_CASE("Paths expand environment variables and ~", "[io][write]") {
#ifdef _WIN32
    _putenv_s("TC_TEST_FOOTAGE", "/data/footage");
    const std::string home = std::getenv("USERPROFILE") ? std::getenv("USERPROFILE") : "";
#else
    setenv("TC_TEST_FOOTAGE", "/data/footage", 1);
    unsetenv("TC_TEST_UNSET");
    const std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
#endif
    using tc::io::expandPath;
    CHECK(expandPath("$TC_TEST_FOOTAGE/a.exr") == "/data/footage/a.exr");
    CHECK(expandPath("${TC_TEST_FOOTAGE}x/a.exr") == "/data/footagex/a.exr");
    CHECK(expandPath("$TC_TEST_UNSET/a.exr") == "$TC_TEST_UNSET/a.exr");  // kept: errors name it
    CHECK(expandPath("${TC_TEST_UNSET}/a.exr") == "${TC_TEST_UNSET}/a.exr");
    CHECK(expandPath("/cost$/a$.exr") == "/cost$/a$.exr");
    CHECK(expandPath("${unclosed/a.exr") == "${unclosed/a.exr");
    CHECK(expandPath("/a/~b") == "/a/~b");
    CHECK(expandPath("~user/a") == "~user/a");
    if (!home.empty()) {
        CHECK(expandPath("~/a.exr") == home + "/a.exr");
        CHECK(expandPath("~") == home);
    }
    CHECK(tc::io::resolveFramePath("$TC_TEST_FOOTAGE/plate.#####.exr", 1299) == "/data/footage/plate.01299.exr");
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

TEST_CASE("Write: multipart writes one EXR part per layer, read back as the same channels", "[io][write]") {
    TempDir dir;
    const tc::image::ChannelSet channels{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z", "motion.u", "motion.v", "write.weight"};
    const Box2i format{0, 0, 640, 360};
    const Box2i data{-20, -10, 600, 300};
    const auto img = makeImage(data, channels);
    tc::io::WriteOptions opt;
    opt.format = format;
    opt.multipart = true;
    const std::string path = dir.file("parts.exr");
    const std::string werr = tc::io::writeImage(path, img, opt);
    INFO(werr);
    REQUIRE(werr.empty());

    tc::io::Read read(path);
    const auto hdr = read.header(0);
    REQUIRE(hdr->error.empty());
    CHECK(hdr->parts.size() == 4);  // rgba, depth, motion, write
    CHECK(hdr->format == format);
    CHECK(hdr->dataWindow == data);
    CHECK(hdr->channels == channels);
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    const auto back = ev.readRegion(&read, RenderContext{0.0}, data);
    for (const std::string& name : {"rgba.red", "rgba.alpha", "depth.Z", "motion.v", "write.weight"}) {
        const int c = channels.indexOf(name);
        for (int y : {-10, 0, 299})
            for (int x : {-20, 0, 599}) REQUIRE(back.at(c, x, y) == value(c, x, y));
    }

    // The file has the parts, named by layer, and the channels of each part in their own names.
    auto in = OIIO::ImageInput::open(path);
    REQUIRE(in);
    int subimages = 1;
    std::vector<std::string> names;
    std::vector<std::string> first;
    for (int s = 0; in->seek_subimage(s, 0); ++s) {
        names.push_back(in->spec(s, 0).get_string_attribute("name"));
        if (s == 0) first = in->spec(s, 0).channelnames;
        subimages = s + 1;
    }
    in->close();
    CHECK(subimages == 4);
    CHECK(names == std::vector<std::string>{"rgba", "depth", "motion", "write"});
    CHECK(first == std::vector<std::string>{"R", "G", "B", "A"});

    // Single-part writing (the default) still writes one part with every channel.
    opt.multipart = false;
    const std::string flat = dir.file("flat.exr");
    REQUIRE(tc::io::writeImage(flat, img, opt).empty());
    CHECK(tc::io::Read(flat).header(0)->parts.size() == 1);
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

TEST_CASE("Formats propagate from Read through Expressions", "[io][write]") {
    TempDir dir;
    // A file whose data window is a part of its 64x40 format.
    tc::image::ImageBuffer img = makeImage(Box2i{5, 3, 50, 30}, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"});
    tc::io::WriteOptions opt;
    opt.format = Box2i{0, 0, 64, 40};
    const std::string path = dir.file("part.exr");
    REQUIRE(tc::io::writeImage(path, img, opt).empty());
    tc::graph::Graph g;
    auto& read = g.create<tc::io::Read>(path);
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 7, 9});  // only without a first input
    REQUIRE(e.setSource("input plate;\nout = plate(x, y) * 2.0;").empty());
    const RenderContext ctx{1};
    CHECK(e.getFormat(ctx) == Box2i{0, 0, 7, 9});  // not connected
    REQUIRE(g.connect(e, 0, &read));
    CHECK(read.getFormat(ctx) == Box2i{0, 0, 64, 40});
    CHECK(e.getFormat(ctx) == Box2i{0, 0, 64, 40});
    CHECK(e.getRegionOfDefinition(ctx) == Box2i{5, 3, 50, 30});
    auto& w = g.create<tc::io::Write>();
    REQUIRE(g.connect(w, 0, &e));
    CHECK(w.getFormat(ctx) == Box2i{0, 0, 64, 40});
    // A generator: its own format.
    auto& gen = g.create<tc::nodes::Expression>();
    gen.setFormat(Box2i{0, 0, 32, 16});
    REQUIRE(gen.setSource("out = 1.0;").empty());
    CHECK(gen.getFormat(ctx) == Box2i{0, 0, 32, 16});
    // A missing file: no format.
    tc::io::Read missing(dir.file("nope.exr"));
    CHECK(missing.getFormat(ctx).empty());
}

TEST_CASE("Write node: passes its input through and writes frames with its settings", "[io][write]") {
    TempDir dir;
    tc::image::ImageBuffer img = makeImage(Box2i{5, 3, 50, 30}, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    tc::io::WriteOptions fileOpt;
    fileOpt.format = Box2i{0, 0, 64, 40};
    const std::string src = dir.file("src.exr");
    REQUIRE(tc::io::writeImage(src, img, fileOpt).empty());

    tc::graph::Graph g;
    auto& read = g.create<tc::io::Read>(src);
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input plate;\nout.rgb = plate(x, y).rgb + vec3(float(frame));").empty());
    REQUIRE(g.connect(e, 0, &read));
    auto& w = g.create<tc::io::Write>();
    CHECK(w.name() == "Write1");
    CHECK(w.inputLabel(0) == "in");
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);

    // Errors before it is set up.
    CHECK(w.render(ev, 1).find("no file path") != std::string::npos);
    const std::string pattern = (dir.path / "out.####.exr").string();
    w.setPath(pattern);
    CHECK(w.render(ev, 1).find("nothing connected") != std::string::npos);
    REQUIRE(g.connect(w, 0, &e));
    CHECK_THROWS_AS(w.setFrameRange(3, 2), std::invalid_argument);
    w.setFrameRange(1, 2);
    w.setChannels({"rgba.red", "depth.Z"});
    w.setHalf(false);

    // Viewing the Write shows its input, from the same cached tiles.
    const RenderContext c2{2};
    CHECK(w.isIdentity(c2) == 0);
    CHECK(w.getRegionOfDefinition(c2) == e.getRegionOfDefinition(c2));
    CHECK(ev.sample(w, c2, 10, 10, "rgba.red") == value(0, 10, 10) + 2.0f);

    for (int f = w.firstFrame(); f <= w.lastFrame(); ++f) REQUIRE(w.render(ev, f).empty());
    tc::io::Read back(pattern);
    const auto h = back.header(2);
    REQUIRE(h->error.empty());
    CHECK(h->format == Box2i{0, 0, 64, 40});      // the input's format as the display window
    CHECK(h->dataWindow == Box2i{5, 3, 50, 30});  // its RoD as the data window
    CHECK(h->channels == tc::image::ChannelSet{"rgba.red", "depth.Z"});
    for (int f = 1; f <= 2; ++f) {
        CHECK(ev.sample(back, RenderContext{double(f)}, 10, 10, "rgba.red") == value(0, 10, 10) + float(f));
        CHECK(ev.sample(back, RenderContext{double(f)}, 49, 29, "depth.Z") == value(4, 49, 29));  // passed through
    }
    CHECK_FALSE(fs::exists(tc::io::resolveFramePath(pattern, 3)));

    // Settings changes notify the graph.
    struct Count : tc::graph::GraphListener {
        int changed = 0;
        void nodeChanged(tc::graph::Node&) override { ++changed; }
    } count;
    g.addListener(&count);
    w.setCompression("piz");
    w.setHalf(true);
    CHECK(count.changed == 2);
    g.removeListener(&count);
}

TEST_CASE("Scene: Write nodes save and load with their settings", "[io][write][scene]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(Box2i{0, 0, 16, 8});
    REQUIRE(e.setSource("out = 0.5;").empty());
    auto& w = g.create<tc::io::Write>();
    g.rename(w, "final");
    w.setPath("/out/comp.####.exr");
    w.setFrameRange(1001, 1100);
    w.setChannels({"rgba.red", "rgba.alpha"});
    w.setHalf(true);
    w.setCompression("dwaa");
    REQUIRE(g.connect(w, 0, &e));
    const std::string text = tc::scene::save(g);

    tc::graph::Graph g2;
    const auto r = tc::scene::load(text, g2);
    REQUIRE(r.ok);
    CHECK(r.warnings.empty());
    auto* w2 = dynamic_cast<tc::io::Write*>(g2.find("final"));
    REQUIRE(w2);
    CHECK(w2->path() == "/out/comp.####.exr");
    CHECK(w2->firstFrame() == 1001);
    CHECK(w2->lastFrame() == 1100);
    CHECK(w2->channels() == std::vector<std::string>{"rgba.red", "rgba.alpha"});
    CHECK(w2->half());
    CHECK(w2->compression() == "dwaa");
    REQUIRE(w2->input(0));
    CHECK(w2->input(0)->name() == e.name());
    CHECK(tc::scene::save(g2) == text);

    // A bad frame range is a warning; the rest loads.
    tc::graph::Graph g3;
    const auto bad = tc::scene::load(R"({"tech-comper": 1, "nodes": [{"type": "Write", "name": "w", "path": "a.exr", "frames": [5, 2]}]})", g3);
    REQUIRE(bad.ok);
    REQUIRE(bad.warnings.size() == 1);
    CHECK(bad.warnings[0].find("frame range") != std::string::npos);
    auto* w3 = dynamic_cast<tc::io::Write*>(g3.find("w"));
    REQUIRE(w3);
    CHECK(w3->path() == "a.exr");
    CHECK(w3->firstFrame() == 1);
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

// Our EXR writer (none, rle, zips, zip, piz) against OpenImageIO's: read back through OIIO, the same
// parts, windows, channel names and types, attributes that matter, and the same pixel bits.
// The decoded pixels of two files with one layout, bit for bit, except that any NaN equals any NaN:
// which payload bits a NaN keeps through float -> half differs between OpenEXR builds (software
// rounding, or the CPU's conversion on ARM), and nothing defines it. With pxr24 (lossy to 24-bit
// floats), floats that agree once rounded to 24 bits: a chunk that doesn't get smaller is stored
// raw (full floats), and whether a tiny one does depends on the deflate (libdeflate vs zlib).
// Prints the first difference.
static bool samePixels(const OIIO::ImageSpec& spec, const std::vector<char>& a, const std::vector<char>& b, bool pxr24 = false) {
    std::size_t at = 0;
    const std::size_t pixels = std::size_t(spec.width) * std::size_t(spec.height);
    for (std::size_t i = 0; i < pixels; ++i)
        for (int c = 0; c < spec.nchannels; ++c) {
            const std::size_t size = spec.channelformat(c).size();
            std::uint32_t va = 0, vb = 0;
            std::memcpy(&va, a.data() + at, size);
            std::memcpy(&vb, b.data() + at, size);
            at += size;
            if (va == vb) continue;
            const bool nanA = size == 2 ? (va & 0x7c00u) == 0x7c00u && (va & 0x3ffu) : std::isnan(std::bit_cast<float>(va));
            const bool nanB = size == 2 ? (vb & 0x7c00u) == 0x7c00u && (vb & 0x3ffu) : std::isnan(std::bit_cast<float>(vb));
            if (nanA && nanB) continue;
            if (pxr24 && size == 4 && !nanA && !nanB && (std::uint64_t(va) + 0x80u) >> 8 == (std::uint64_t(vb) + 0x80u) >> 8) continue;
            UNSCOPED_INFO("pixel " << i << " channel " << c << ": ours 0x" << std::hex << va << ", OIIO's 0x" << vb << std::dec);
            return false;
        }
    return at == a.size() && a.size() == b.size();
}

// OpenEXR's DWA transforms give other bits per build (its scalar, SSE2 and AVX code group the sums
// differently); ours are its AVX ones on every machine, which OpenEXR gives on x86-64 with GCC or
// Clang (the Linux CI checks them). Elsewhere (MSVC, ARM) a DWA comparison with OpenEXR tests its
// build, not ours: skipped there.
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
constexpr bool kDwaBitsAsOpenExr = true;
#else
constexpr bool kDwaBitsAsOpenExr = false;
#endif

TEST_CASE("Write: our EXR writer gives OpenImageIO's files (pixels, windows, channels, parts)", "[io][write][exr]") {
    TempDir dir;
    const tc::image::ChannelSet channels{"rgba.red",     "rgba.green", "rgba.blue",  "rgba.alpha", "depth.Z",
                                         "diffuse.red",  "diffuse.green", "diffuse.blue", "motion.u", "other.mask"};
    const Box2i format{0, 0, 333, 211};
    std::mt19937 rng(7);
    std::uniform_int_distribution<std::uint32_t> bits;
    auto fillImage = [&](tc::image::ImageBuffer& img, bool special) {
        for (int c = 0; c < img.channelCount(); ++c)
            for (int y = img.bounds().y1; y < img.bounds().y2; ++y)
                for (int x = img.bounds().x1; x < img.bounds().x2; ++x) {
                    float v = std::sin(float(x) * 0.05f + float(c)) * float(y % 37) * 0.1f;
                    if (special && (x + y + c) % 7 == 0) {  // any bit pattern: NaN payloads, inf, denormals, huge
                        const std::uint32_t b = bits(rng);
                        std::memcpy(&v, &b, 4);
                    }
                    if (x % 50 < 20 && c == 3) v = 1.0f;  // runs (RLE)
                    img.at(c, x, y) = v;
                }
    };
    struct Case {
        Box2i data;
        bool special;
        std::vector<std::string> channels;
    };
    const std::vector<Case> cases = {
        {{-7, -3, 340, 215}, true, {}},
        {{5, 9, 6, 10}, true, {}},                           // 1x1
        {{0, 0, 333, 1}, false, {"rgba.red", "depth.Z"}},    // one row, a subset
        {{10, 0, 11, 211}, false, {"motion.u"}},             // one column
        {{0, 0, 333, 211}, false, {"other.mask", "rgba.blue", "rgba.red"}},
        {{-3, -5, 330, 600}, true, {}},  // several DWAB chunks, the last one partial; odd sizes (mirrored blocks)
    };
    auto readBack = [](const std::string& path, std::vector<OIIO::ImageSpec>& specs, std::vector<std::vector<char>>& pixels) {
        auto in = OIIO::ImageInput::open(path);
        REQUIRE(in);
        for (int s = 0; in->seek_subimage(s, 0); ++s) {
            const OIIO::ImageSpec spec = in->spec();
            std::vector<char> px(spec.image_bytes(true));
            REQUIRE(in->read_image(s, 0, 0, spec.nchannels, OIIO::TypeUnknown, px.data()));
            specs.push_back(spec);
            pixels.push_back(std::move(px));
        }
        in->close();
    };
    int n = 0;
    for (const Case& cs : cases) {
        tc::image::ImageBuffer img(cs.data, channels);
        fillImage(img, cs.special);
        for (const char* comp : {"none", "rle", "zips", "zip", "piz", "pxr24", "b44", "b44a", "dwaa", "dwab", "dwaa:150"})
            for (const bool half : {false, true})
                for (const bool multipart : {false, true}) {
                    if (!kDwaBitsAsOpenExr && std::string(comp).rfind("dwa", 0) == 0) continue;
                    tc::io::WriteOptions opt;
                    opt.format = format;
                    opt.compression = comp;
                    opt.half = half;
                    opt.multipart = multipart;
                    opt.channels = cs.channels;
                    INFO(comp << (half ? " half" : " float") << (multipart ? " multipart" : "") << " case " << n);
                    const std::string ours = dir.file("ours.exr"), theirs = dir.file("theirs.exr");
                    tc::io::setFastExrWrite(true);
                    REQUIRE(tc::io::writeImage(ours, img, opt).empty());
                    tc::io::setFastExrWrite(false);
                    const bool dwa = std::string(comp).rfind("dwa", 0) == 0;
                    if (dwa && multipart) {
                        // OIIO writes multipart DWA files as zip: compare with its single-part file,
                        // channel by channel (a DWA channel's pixels don't depend on the other parts).
                        opt.multipart = false;
                        REQUIRE(tc::io::writeImage(theirs, img, opt).empty());
                        tc::io::setFastExrWrite(true);
                        auto in = OIIO::ImageInput::open(ours);
                        REQUIRE(in);
                        const bool lone = cs.channels.size() == 1;  // one channel: zip, as OIIO
                        CHECK(in->spec().get_string_attribute("compression") == (lone ? std::string("zip") : std::string(comp).substr(0, 4)));
                        in->close();
                        tc::io::Read ra(ours), rb(theirs);
                        REQUIRE(ra.header(0)->error.empty());
                        REQUIRE(rb.header(0)->error.empty());
                        REQUIRE(ra.header(0)->channels.size() == rb.header(0)->channels.size());
                        tc::render::TileCache cache(256ull << 20);
                        tc::render::Evaluator ev(cache);
                        const auto va = ev.readRegion(&ra, RenderContext{0.0}, cs.data);
                        const auto vb = ev.readRegion(&rb, RenderContext{0.0}, cs.data);
                        for (int c = 0; c < va.channelCount(); ++c) {
                            const int cb = vb.channels().indexOf(va.channels()[std::size_t(c)]);
                            REQUIRE(cb >= 0);
                            for (int y = cs.data.y1; y < cs.data.y2; ++y)
                                for (int x = cs.data.x1; x < cs.data.x2; ++x)
                                    if (std::bit_cast<std::uint32_t>(va.at(c, x, y)) != std::bit_cast<std::uint32_t>(vb.at(cb, x, y)))
                                        FAIL_CHECK("channel " << c << " differs at " << x << ", " << y);
                        }
                        ++n;
                        continue;
                    }
                    REQUIRE(tc::io::writeImage(theirs, img, opt).empty());
                    tc::io::setFastExrWrite(true);
                    std::vector<OIIO::ImageSpec> a, b;
                    std::vector<std::vector<char>> pa, pb;
                    readBack(ours, a, pa);
                    readBack(theirs, b, pb);
                    REQUIRE(a.size() == b.size());
                    for (std::size_t s = 0; s < a.size(); ++s) {
                        CHECK(a[s].x == b[s].x);
                        CHECK(a[s].y == b[s].y);
                        CHECK(a[s].width == b[s].width);
                        CHECK(a[s].height == b[s].height);
                        CHECK(a[s].full_x == b[s].full_x);
                        CHECK(a[s].full_y == b[s].full_y);
                        CHECK(a[s].full_width == b[s].full_width);
                        CHECK(a[s].full_height == b[s].full_height);
                        CHECK(a[s].channelnames == b[s].channelnames);
                        CHECK(a[s].channelformats == b[s].channelformats);
                        CHECK(a[s].format == b[s].format);
                        CHECK(a[s].get_string_attribute("compression") == b[s].get_string_attribute("compression"));
                        CHECK(a[s].get_string_attribute("name") == b[s].get_string_attribute("name"));
                        CHECK(a[s].get_string_attribute("Software") == b[s].get_string_attribute("Software"));
                        CHECK(a[s].get_float_attribute("PixelAspectRatio") == b[s].get_float_attribute("PixelAspectRatio"));
                        REQUIRE(pa[s].size() == pb[s].size());
                        CHECK(samePixels(a[s], pa[s], pb[s], std::string(comp) == "pxr24"));
                    }
                    ++n;
                }
    }
}

// Colour conversion and premultiplied alpha go through our writer the same way.
TEST_CASE("Write: our EXR writer converts colour as OpenImageIO's path does", "[io][write][exr]") {
    TempDir dir;
    const Box2i box{0, 0, 97, 41};
    tc::image::ImageBuffer img(box, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"});
    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < 41; ++y)
            for (int x = 0; x < 97; ++x) img.at(c, x, y) = c == 3 ? float(x % 5) * 0.25f : float(x + y * c) * 0.01f;
    const auto config = tc::color::Config::current();
    const std::string space = config->workingSpace() == "linear" ? "sRGB" : config->autoSpace(false);
    for (const bool premult : {false, true}) {
        tc::io::WriteOptions opt;
        opt.format = box;
        opt.colorspace = space;
        opt.premultiplied = premult;
        tc::io::setFastExrWrite(true);
        REQUIRE(tc::io::writeImage(dir.file("a.exr"), img, opt).empty());
        tc::io::setFastExrWrite(false);
        REQUIRE(tc::io::writeImage(dir.file("b.exr"), img, opt).empty());
        tc::io::setFastExrWrite(true);
        std::vector<float> pa(97 * 41 * 4), pb(pa.size());
        auto a = OIIO::ImageInput::open(dir.file("a.exr"));
        auto b = OIIO::ImageInput::open(dir.file("b.exr"));
        REQUIRE(a);
        REQUIRE(b);
        REQUIRE(a->read_image(0, 0, 0, 4, OIIO::TypeDesc::FLOAT, pa.data()));
        REQUIRE(b->read_image(0, 0, 0, 4, OIIO::TypeDesc::FLOAT, pb.data()));
        CHECK(std::memcmp(pa.data(), pb.data(), pa.size() * 4) == 0);
        CHECK(pa[4 * 50 + 0] != img.at(0, 50, 40));  // converted
    }
}

// Only rgb is converted, found by name whatever the channel order (depth first here).
TEST_CASE("Write: colour conversion finds rgb by name in any channel order", "[io][write][exr]") {
    TempDir dir;
    const Box2i box{0, 0, 16, 4};
    tc::image::ImageBuffer img(box, {"depth.Z", "rgba.blue", "rgba.alpha", "rgba.red", "rgba.green"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 16; ++x) img.at(c, x, y) = 0.05f * float(x + 1) + 0.01f * float(c);
    const auto config = tc::color::Config::current();
    const std::string space = config->workingSpace() == "linear" ? "sRGB" : config->autoSpace(false);
    const auto proc = config->processor(config->workingSpace(), space);
    for (const bool fast : {true, false}) {
        tc::io::WriteOptions opt;
        opt.format = box;
        opt.colorspace = space;
        tc::io::setFastExrWrite(fast);
        REQUIRE(tc::io::writeImage(dir.file("c.exr"), img, opt).empty());
        tc::io::setFastExrWrite(true);
        tc::io::Read read(dir.file("c.exr"));
        tc::render::TileCache cache(64ull << 20);
        tc::render::Evaluator ev(cache);
        const auto back = ev.readRegion(&read, RenderContext{0.0}, box);
        const int z = back.channels().indexOf("depth.Z"), r = back.channels().indexOf("rgba.red"), g = back.channels().indexOf("rgba.green"),
                  b = back.channels().indexOf("rgba.blue"), a = back.channels().indexOf("rgba.alpha");
        for (int x = 0; x < 16; ++x) {
            float rr = img.at(3, x, 2), gg = img.at(4, x, 2), bb = img.at(1, x, 2);
            proc.apply(&rr, &gg, &bb, 1);
            INFO((fast ? "ours" : "OIIO") << " x " << x);
            CHECK(back.at(z, x, 2) == img.at(0, x, 2));
            CHECK(back.at(a, x, 2) == img.at(2, x, 2));
            // Read converts back into the working space only for integer files: these come back as written.
            CHECK(back.at(r, x, 2) == rr);
            CHECK(back.at(g, x, 2) == gg);
            CHECK(back.at(b, x, 2) == bb);
        }
    }
}

// writeFrame reads the cached tiles in place: across tile seams, negative coordinates, a subset.
TEST_CASE("writeFrame writes the node's pixels across tiles (in place from the cache)", "[io][write][exr]") {
    TempDir dir;
    const tc::image::ChannelSet channels{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"};
    const Box2i format{0, 0, 640, 480};
    const Box2i data{-300, -20, 700, 530};
    const auto img = makeImage(data, channels);
    tc::io::WriteOptions opt;
    opt.format = format;
    REQUIRE(tc::io::writeImage(dir.file("src.exr"), img, opt).empty());
    tc::graph::Graph g;
    auto& src = g.create<tc::io::Read>(dir.file("src.exr"));
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    for (const bool fast : {true, false})
        for (const bool subset : {false, true}) {
            tc::io::WriteOptions w = opt;
            if (subset) w.channels = {"depth.Z", "rgba.green"};
            tc::io::setFastExrWrite(fast);
            REQUIRE(tc::io::writeFrame(ev, src, 1.0, dir.file("out.####.exr"), w).empty());
            tc::io::setFastExrWrite(true);
            tc::io::Read back(dir.file("out.0001.exr"));
            const auto hdr = back.header(0);
            REQUIRE(hdr->error.empty());
            CHECK(hdr->dataWindow == data);
            CHECK(hdr->format == format);
            tc::render::TileCache c2(256ull << 20);
            tc::render::Evaluator e2(c2);
            const auto px = e2.readRegion(&back, RenderContext{0.0}, data);
            CHECK(int(px.channelCount()) == (subset ? 2 : 5));
            for (int c = 0; c < px.channelCount(); ++c) {
                const int sc = channels.indexOf(px.channels()[std::size_t(c)]);
                bool same = true;
                for (int y = data.y1; y < data.y2 && same; ++y)
                    for (int x = data.x1; x < data.x2; ++x)
                        if (px.at(c, x, y) != value(sc, x, y)) {
                            same = false;
                            break;
                        }
                INFO((fast ? "ours " : "OIIO ") << px.channels()[std::size_t(c)]);
                CHECK(same);
            }
        }
}
