#include <catch2/catch_test_macros.hpp>
#include "tc/io/write.h"
#include <thread>

#include <OpenImageIO/imageio.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/io/channel_names.h"
#include "tc/io/read.h"
#include "fixtures/translate.h"
#include "tc/render/evaluator.h"

namespace fs = std::filesystem;
using tc::core::Box2i;
using tc::graph::RenderContext;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("tc_test_" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { fs::remove_all(path); }
    std::string file(const char* name) const { return (path / name).string(); }
};

// Pixel value encodes (file channel, file x, file y) so flips and offsets are visible.
float encode(int c, int xf, int yf) { return float(c * 1000000 + yf * 1000 + xf); }

// Writes an EXR whose data window is `spec`'s x/y/width/height, filled with encode().
void writeExr(const std::string& path, const OIIO::ImageSpec& spec, float bias = 0.0f) {
    std::vector<float> px(std::size_t(spec.width) * std::size_t(spec.height) * std::size_t(spec.nchannels));
    std::size_t i = 0;
    for (int y = spec.y; y < spec.y + spec.height; ++y)
        for (int x = spec.x; x < spec.x + spec.width; ++x)
            for (int c = 0; c < spec.nchannels; ++c) px[i++] = encode(c, x, y) + bias;
    auto out = OIIO::ImageOutput::create(path);
    REQUIRE(out);
    REQUIRE(out->open(path, spec));
    REQUIRE(out->write_image(OIIO::TypeDesc::FLOAT, px.data()));
    REQUIRE(out->close());
}

OIIO::ImageSpec rgbaSpec(int w, int h) {
    OIIO::ImageSpec spec(w, h, 4, OIIO::TypeDesc::FLOAT);
    spec.channelnames = {"R", "G", "B", "A"};
    return spec;
}

}  // namespace

TEST_CASE("File channel names map to Nuke-style names", "[io]") {
    using tc::io::tcChannelName;
    CHECK(tcChannelName("R") == "rgba.red");
    CHECK(tcChannelName("A") == "rgba.alpha");
    CHECK(tcChannelName("Z") == "depth.Z");
    CHECK(tcChannelName("diffuse.R") == "diffuse.red");
    CHECK(tcChannelName("N.x") == "N.x");
    CHECK(tcChannelName("Y") == "other.Y");
}

TEST_CASE("Read resolves frame patterns", "[io]") {
    CHECK(tc::io::Read("/p/plate.####.exr").resolvePath(7) == "/p/plate.0007.exr");
    CHECK(tc::io::Read("/p/plate.#.exr").resolvePath(1001) == "/p/plate.1001.exr");
    CHECK(tc::io::Read("/p/plate.%04d.exr").resolvePath(12) == "/p/plate.0012.exr");
    CHECK(tc::io::Read("/p/plate.%d.exr").resolvePath(-3) == "/p/plate.-3.exr");
    CHECK(tc::io::Read("/p/still.exr").resolvePath(5) == "/p/still.exr");
}

TEST_CASE("Read flips to y-up and crosses tile boundaries", "[io][render]") {
    TempDir dir;
    const std::string path = dir.file("ramp.exr");
    writeExr(path, rgbaSpec(300, 260));  // > 1 tile in x and y

    tc::io::Read read(path);
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    const auto hdr = read.header(0);
    REQUIRE(hdr->error.empty());
    CHECK(hdr->format == Box2i{0, 0, 300, 260});
    CHECK(read.getRegionOfDefinition(ctx) == Box2i{0, 0, 300, 260});
    CHECK(read.getChannels(ctx) == tc::image::rgbaChannels());

    // Nuke (x, y) = file (x, 259 - y).
    CHECK(ev.sample(read, ctx, 0, 0, "rgba.red") == encode(0, 0, 259));
    CHECK(ev.sample(read, ctx, 0, 259, "rgba.red") == encode(0, 0, 0));
    CHECK(ev.sample(read, ctx, 299, 3, "rgba.blue") == encode(2, 299, 256));
    CHECK(ev.sample(read, ctx, 257, 255, "rgba.alpha") == encode(3, 257, 4));

    const auto region = ev.readRegion(&read, ctx, Box2i{200, 200, 300, 260});
    for (int y = 200; y < 260; y += 7)
        for (int x = 200; x < 300; x += 11) CHECK(region.at(1, x, y) == encode(1, x, 259 - y));
}

TEST_CASE("Read maps an offset data window and extra layers", "[io]") {
    TempDir dir;
    const std::string path = dir.file("layers.exr");
    OIIO::ImageSpec spec(4, 3, 6, OIIO::TypeDesc::FLOAT);
    spec.channelnames = {"R", "G", "B", "A", "Z", "diffuse.R"};
    spec.x = 2;
    spec.y = 1;
    spec.full_x = 0;
    spec.full_y = 0;
    spec.full_width = 8;
    spec.full_height = 6;
    writeExr(path, spec);

    tc::io::Read read(path);
    tc::render::TileCache cache(64 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    const auto hdr = read.header(0);
    REQUIRE(hdr->error.empty());
    CHECK(hdr->format == Box2i{0, 0, 8, 6});
    CHECK(read.getRegionOfDefinition(ctx) == Box2i{2, 2, 6, 5});  // file rows 1..3 -> y 2..4

    const auto channels = read.getChannels(ctx);
    REQUIRE(channels.contains("depth.Z"));
    REQUIRE(channels.contains("diffuse.red"));

    // Nuke (2, 4) = file (2, 1); Nuke (5, 2) = file (5, 3). Channel index is the written one.
    CHECK(ev.sample(read, ctx, 2, 4, "rgba.red") == encode(0, 2, 1));
    CHECK(ev.sample(read, ctx, 5, 2, "depth.Z") == encode(4, 5, 3));
    CHECK(ev.sample(read, ctx, 5, 2, "diffuse.red") == encode(5, 5, 3));
    CHECK(ev.sample(read, ctx, 1, 4, "rgba.red") == 0.0f);  // outside data window
}

TEST_CASE("Read feeds downstream nodes and reads frame sequences", "[io][render]") {
    TempDir dir;
    writeExr(dir.file("seq.0001.exr"), rgbaSpec(16, 16), 0.0f);
    writeExr(dir.file("seq.0002.exr"), rgbaSpec(16, 16), 0.5f);

    tc::graph::Graph g;
    auto& read = g.create<tc::io::Read>(dir.file("seq.####.exr"));
    auto& move = g.create<tc::fixtures::Translate>(10, 0);
    move.setInput(0, &read);

    tc::render::TileCache cache(64 << 20);
    tc::render::Evaluator ev(cache);
    CHECK(ev.sample(move, RenderContext{1}, 10, 15, "rgba.red") == encode(0, 0, 0));
    CHECK(ev.sample(move, RenderContext{2}, 10, 15, "rgba.red") == encode(0, 0, 0) + 0.5f);
}

TEST_CASE("Read reports missing files and picks up files changed on disk", "[io][cache]") {
    TempDir dir;
    const std::string path = dir.file("live.exr");
    tc::io::Read read(path);
    tc::render::TileCache cache(64 << 20);
    tc::render::Evaluator ev(cache);
    const RenderContext ctx;

    CHECK_FALSE(read.header(0)->error.empty());
    CHECK(read.getRegionOfDefinition(ctx).empty());
    CHECK(ev.sample(read, ctx, 0, 0, "rgba.red") == 0.0f);

    // Written by "another program" (OIIO directly, not writeImage): seen after Read's recheck
    // interval, or at once after reload().
    writeExr(path, rgbaSpec(8, 8), 0.0f);
    CHECK_FALSE(read.header(0)->error.empty());  // still the remembered answer
    read.reload();
    CHECK(ev.sample(read, ctx, 1, 7, "rgba.red") == encode(0, 1, 0));

    writeExr(path, rgbaSpec(8, 8), 0.25f);
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));  // guarantee a new mtime
    read.reload();
    CHECK(ev.sample(read, ctx, 1, 7, "rgba.red") == encode(0, 1, 0) + 0.25f);

    // Files this process writes (writeImage) are seen at once.
    tc::image::ImageBuffer img(tc::core::Box2i{0, 0, 8, 8}, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"});
    img.fill(0, 0.75f);
    REQUIRE(tc::io::writeImage(path, img).empty());
    CHECK(ev.sample(read, ctx, 1, 7, "rgba.red") == 0.75f);

    // An outside change without reload() shows within the recheck interval.
    writeExr(path, rgbaSpec(8, 8), 0.5f);
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(4));
    std::this_thread::sleep_for(tc::io::Read::kRecheck + std::chrono::milliseconds(50));
    CHECK(ev.sample(read, ctx, 1, 7, "rgba.red") == encode(0, 1, 0) + 0.5f);
}

namespace {

struct PartDesc {
    std::string name;
    std::vector<std::string> channels;
    int x, y, w, h;  // data window, file coordinates
    float bias;
    bool half = false;
};

// A multi-part EXR with a 300x260 display window; part p's pixels are encode(c, x, y) + bias.
void writeMultiPart(const std::string& path, const std::vector<PartDesc>& parts) {
    std::vector<OIIO::ImageSpec> specs;
    for (const PartDesc& p : parts) {
        OIIO::ImageSpec spec(p.w, p.h, int(p.channels.size()), p.half ? OIIO::TypeDesc::HALF : OIIO::TypeDesc::FLOAT);
        spec.x = p.x;
        spec.y = p.y;
        spec.full_x = spec.full_y = 0;
        spec.full_width = 300;
        spec.full_height = 260;
        spec.channelnames = p.channels;
        spec.attribute("oiio:subimagename", p.name);
        spec.attribute("compression", "zip");
        specs.push_back(spec);
    }
    auto out = OIIO::ImageOutput::create(path);
    REQUIRE(out);
    REQUIRE(out->supports("multiimage"));
    REQUIRE(out->open(path, int(specs.size()), specs.data()));
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const PartDesc& p = parts[i];
        if (i > 0) REQUIRE(out->open(path, specs[i], OIIO::ImageOutput::AppendSubimage));
        std::vector<float> px;
        for (int y = p.y; y < p.y + p.h; ++y)
            for (int x = p.x; x < p.x + p.w; ++x)
                for (std::size_t c = 0; c < p.channels.size(); ++c) px.push_back(encode(int(c), x, y) + p.bias);
        REQUIRE(out->write_image(OIIO::TypeDesc::FLOAT, px.data()));
    }
    REQUIRE(out->close());
}

}  // namespace

TEST_CASE("Read: multi-part EXR reads every part, named by part", "[io][render]") {
    TempDir dir;
    const std::string path = dir.file("aovs.exr");
    // Values stay exact in float (and in half for small ones); the file y of a pixel is 259 - y.
    writeMultiPart(path, {
                             {"rgba", {"R", "G", "B", "A"}, 0, 0, 300, 260, 0.0f},
                             {"diffuse", {"R", "G", "B"}, 20, 10, 150, 240, 0.5f},          // plain names: diffuse.*
                             {"depth", {"Z"}, -8, -4, 316, 268, 0.25f},                      // overscan: grows the RoD
                             {"extra", {"diffuse.R", "motion.u", "motion.v"}, 0, 0, 300, 260, 0.75f},  // diffuse.R taken
                         });

    tc::io::Read read(path);
    const RenderContext ctx;
    const auto hdr = read.header(0);
    REQUIRE(hdr->error.empty());
    CHECK(hdr->parts.size() == 4);
    CHECK(hdr->format == Box2i{0, 0, 300, 260});
    // depth's data window, flipped: y1 = 260 - (-4 + 268), y2 = 260 + 4.
    CHECK(read.getRegionOfDefinition(ctx) == Box2i{-8, -4, 308, 264});
    const tc::image::ChannelSet want{"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "diffuse.red", "diffuse.green",
                                     "diffuse.blue", "depth.Z", "motion.u", "motion.v"};
    CHECK(read.getChannels(ctx) == want);

    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);
    auto at = [&](int x, int y, const char* ch) { return ev.sample(read, ctx, x, y, ch); };
    CHECK(at(0, 0, "rgba.red") == encode(0, 0, 259));
    CHECK(at(299, 259, "rgba.alpha") == encode(3, 299, 0));
    // diffuse: inside its window (file x 20..169, y 10..249), 0 outside.
    CHECK(at(20, 259 - 10, "diffuse.red") == encode(0, 20, 10) + 0.5f);
    CHECK(at(169, 259 - 249, "diffuse.blue") == encode(2, 169, 249) + 0.5f);
    CHECK(at(100, 258, "diffuse.green") == 0.0f);  // file y 1: above the part's window
    CHECK(at(170, 100, "diffuse.red") == 0.0f);
    CHECK(at(19, 100, "rgba.red") == encode(0, 19, 159));  // the first part is complete there
    // depth, across a tile seam and in the overscan.
    CHECK(at(-8, -4, "depth.Z") == encode(0, -8, 263) + 0.25f);
    CHECK(at(256, 255, "depth.Z") == encode(0, 256, 4) + 0.25f);
    CHECK(at(-8, -4, "rgba.red") == 0.0f);  // outside the rgba part
    CHECK(at(255, 3, "motion.v") == encode(2, 255, 256) + 0.75f);

    // The same through a whole-region read (tile seams of every part).
    const auto img = ev.readRegion(&read, ctx, read.getRegionOfDefinition(ctx));
    for (int y : {-4, 0, 9, 10, 255, 256, 263})
        for (int x : {-8, 0, 19, 20, 169, 170, 255, 256, 307}) {
            const int fy = 259 - y;
            const bool inDiffuse = x >= 20 && x < 170 && fy >= 10 && fy < 250, inRgba = x >= 0 && x < 300 && fy >= 0 && fy < 260;
            CHECK(img.at(img.channels().indexOf("diffuse.green"), x, y) == (inDiffuse ? encode(1, x, fy) + 0.5f : 0.0f));
            CHECK(img.at(img.channels().indexOf("rgba.blue"), x, y) == (inRgba ? encode(2, x, fy) : 0.0f));
            CHECK(img.at(img.channels().indexOf("depth.Z"), x, y) == encode(0, x, fy) + 0.25f);
        }
}

TEST_CASE("Read: a single part named by a renderer keeps plain names", "[io]") {
    TempDir dir;
    const std::string path = dir.file("beauty.exr");
    writeMultiPart(path, {{"beauty", {"R", "G", "B", "A"}, 0, 0, 300, 260, 0.0f}});
    tc::io::Read read(path);
    CHECK(read.getChannels(RenderContext{}) == tc::image::rgbaChannels());
}

TEST_CASE("Read: a request reads only its channels and its row of tiles", "[io][render][channels]") {
    TempDir dir;
    const std::string path = dir.file("tall.exr");
    OIIO::ImageSpec spec(300, 700, 5, OIIO::TypeDesc::FLOAT);  // 2 x 3 tiles
    spec.channelnames = {"R", "G", "B", "A", "Z"};
    spec.attribute("compression", "zip");
    writeExr(path, spec);
    tc::io::Read read(path);
    const RenderContext ctx;
    tc::render::TileCache cache(256 << 20);
    tc::render::Evaluator ev(cache);

    // A few pixels of the middle row of tiles, depth only: that row across the width, one channel.
    const tc::image::TileView z = ev.view(&read, ctx, Box2i{100, 300, 110, 310}, {"depth.Z"});
    CHECK(z.channels() == tc::image::ChannelSet{"depth.Z"});
    CHECK(cache.size() == 2);
    CHECK(z.at(0, 105, 305) == encode(4, 105, 699 - 305));
    // The rest of the depth channel: the two other rows, read once each.
    const tc::image::ImageBuffer depth = ev.readRegion(&read, ctx, Box2i{0, 0, 300, 700}, {"depth.Z"});
    CHECK(cache.size() == 6);
    for (int y = 0; y < 700; y += 13)
        for (int x = 0; x < 300; x += 11) REQUIRE(depth.at(0, x, y) == encode(4, x, 699 - y));
    // Then everything: the other channels only.
    const tc::image::ImageBuffer all = ev.readRegion(&read, ctx, Box2i{0, 0, 300, 700});
    CHECK(cache.size() == 6 * 5);
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 700; y += 17) REQUIRE(all.at(c, 299, y) == encode(c, 299, 699 - y));
}

TEST_CASE("Read: multi-part files read only the parts asked for, same pixels", "[io][render][channels]") {
    TempDir dir;
    const std::string path = dir.file("aovs.exr");
    writeMultiPart(path, {
                             {"rgba", {"R", "G", "B", "A"}, 0, 0, 300, 260, 0.0f},
                             {"diffuse", {"R", "G", "B"}, 20, 10, 150, 240, 0.5f},
                             {"depth", {"Z"}, -8, -4, 316, 268, 0.25f},
                         });
    tc::io::Read read(path);
    const RenderContext ctx;
    tc::render::TileCache cache(256 << 20), fresh(256 << 20);
    tc::render::Evaluator ev(cache), evAll(fresh);
    const tc::image::ImageBuffer full = evAll.readRegion(&read, ctx, read.getRegionOfDefinition(ctx));
    for (const char* ch : {"diffuse.green", "depth.Z", "rgba.alpha"}) {
        const tc::image::ImageBuffer one = ev.readRegion(&read, ctx, full.bounds(), {ch});
        REQUIRE(one.channelCount() == 1);
        const int fc = full.channels().indexOf(ch);
        for (int y = full.bounds().y1; y < full.bounds().y2; y += 3)
            for (int x = full.bounds().x1; x < full.bounds().x2; x += 3) REQUIRE(one.at(0, x, y) == full.at(fc, x, y));
    }
}

TEST_CASE("Read: asking for one of r, g, b converts them together", "[io][render][channels]") {
    TempDir dir;
    const std::string path = dir.file("plate.tif");
    {
        OIIO::ImageSpec spec(64, 40, 3, OIIO::TypeDesc::UINT8);
        std::vector<unsigned char> px(std::size_t(64 * 40 * 3));
        for (std::size_t i = 0; i < px.size(); ++i) px[i] = static_cast<unsigned char>((i * 37) % 256);
        auto out = OIIO::ImageOutput::create(path);
        REQUIRE(out);
        REQUIRE(out->open(path, spec));
        REQUIRE(out->write_image(OIIO::TypeDesc::UINT8, px.data()));
        REQUIRE(out->close());
    }
    tc::io::Read read(path);
    const RenderContext ctx;
    tc::render::TileCache cache(64 << 20), fresh(64 << 20);
    tc::render::Evaluator ev(cache), evAll(fresh);
    const tc::image::ImageBuffer full = evAll.readRegion(&read, ctx, Box2i{0, 0, 64, 40});
    for (const char* ch : {"rgba.green", "rgba.red", "rgba.blue"}) {
        const tc::image::ImageBuffer one = ev.readRegion(&read, ctx, Box2i{0, 0, 64, 40}, {ch});
        const int fc = full.channels().indexOf(ch);
        for (int y = 0; y < 40; ++y)
            for (int x = 0; x < 64; ++x) REQUIRE(one.at(0, x, y) == full.at(fc, x, y));
    }
    CHECK(cache.size() == 3);  // the first request converted (and cached) all three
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

TEST_CASE("Read: our EXR decoder gives OpenImageIO's bits (compressions, half and float, windows, parts, channels)", "[io][render][exr]") {
    TempDir dir;
    struct Restore {
        bool on = tc::io::Read::fastExr();
        ~Restore() { tc::io::Read::setFastExr(on); }
    } restore;
    std::mt19937 rng(7);
    // Values: random bit patterns (NaNs with payloads, infinities, denormals, both signs) and
    // ordinary numbers, so every half and float pattern class is there.
    auto value = [&](int i) {
        if (i % 3 == 0) {
            const std::uint32_t bits = rng();
            float f;
            std::memcpy(&f, &bits, 4);
            return f;
        }
        return float(int(rng() % 20001) - 10000) * 0.01f;
    };
    struct Part {
        std::string name, compression;
        std::vector<std::string> channels;
        std::vector<OIIO::TypeDesc> formats;
        int x, y, w, h;
        int values = 0;  // 0 mixed, 1 smooth (few values, runs: PIZ's 14-bit wavelet and run codes),
                         // 2 a ramp (more than 2^14 distinct words, compressible: PIZ's 16-bit wavelet;
                         // random bits don't compress, so PIZ stores those chunks as they are)
    };
    auto write = [&](const std::string& path, const std::vector<Part>& parts) {
        std::vector<OIIO::ImageSpec> specs;
        for (const Part& p : parts) {
            OIIO::ImageSpec spec(p.w, p.h, int(p.channels.size()), OIIO::TypeDesc::FLOAT);
            spec.channelformats = p.formats;
            spec.x = p.x, spec.y = p.y, spec.full_x = 0, spec.full_y = 0, spec.full_width = 300, spec.full_height = 260;
            spec.channelnames = p.channels;
            if (parts.size() > 1) spec.attribute("oiio:subimagename", p.name);
            spec.attribute("compression", p.compression);
            specs.push_back(spec);
        }
        auto out = OIIO::ImageOutput::create(path);
        REQUIRE(out);
        REQUIRE(out->open(path, int(specs.size()), specs.data()));
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i > 0) REQUIRE(out->open(path, specs[i], OIIO::ImageOutput::AppendSubimage));
            std::vector<float> px(std::size_t(parts[i].w) * std::size_t(parts[i].h) * parts[i].channels.size());
            for (std::size_t k = 0; k < px.size(); ++k)
                px[k] = parts[i].values == 1 ? float((k / 40) % 37) * 0.25f
                        : parts[i].values == 2 ? float(k % 60000) * 0.731f
                                               : value(int(k));
            REQUIRE(out->write_image(OIIO::TypeDesc::FLOAT, px.data()));
        }
        REQUIRE(out->close());
    };
    const OIIO::TypeDesc H = OIIO::TypeDesc::HALF, F = OIIO::TypeDesc::FLOAT;
    struct File {
        std::string name;
        std::vector<Part> parts;
        std::vector<bool> ours;  // per part: our decoder reads it
    };
    std::vector<File> files;
    for (const char* comp : {"none", "rle", "zips", "zip", "piz", "pxr24"}) {
        // Mixed half and float channels, an odd data window off the origin, 3 rows of tiles.
        files.push_back({comp, {{"", comp, {"A", "B", "G", "R", "Z"}, {H, F, H, H, F}, -7, 5, 277, 531}}, {true}});
    }
    files.push_back({"piz-smooth", {{"", "piz", {"B", "G", "R", "Z"}, {H, H, H, F}, 3, -2, 300, 263, 1}}, {true}});
    files.push_back({"piz-ramp", {{"", "piz", {"G", "R", "Z"}, {F, F, H}, -3, 0, 700, 70, 2}}, {true}});
    files.push_back({"piz-column", {{"", "piz", {"R", "Z"}, {H, F}, 5, 0, 1, 77, 1}}, {true}});
    files.push_back({"piz-row", {{"", "piz", {"R", "Z"}, {H, F}, 0, 9, 131, 1, 1}}, {true}});
    files.push_back({"piz-pixel", {{"", "piz", {"R"}, {F}, 2, 2, 1, 1}}, {true}});
    files.push_back({"parts",
                     {{"rgba", "zip", {"R", "G", "B", "A"}, {H, H, H, H}, 0, 0, 300, 260},
                      {"diffuse", "piz", {"R", "G", "B"}, {H, H, H}, 20, 10, 150, 240},
                      {"depth", "zips", {"Z"}, {F}, -8, -4, 316, 268},
                      {"extra", "rle", {"motion.u", "motion.v"}, {F, H}, 3, 1, 297, 258}},
                     {true, true, true, true}});
    // DWA: a colour set of mixed types (lossy, coded as Y'CbCr), A (RLE), Z (stored), lossy channels
    // on their own (Y), layers with their own colour sets, constant blocks (smooth values), values
    // above 1 (the curve's log part), partial blocks, DWAB's 256-line chunks, a part of each.
    for (const char* comp : {"dwaa", "dwab"}) {
        files.push_back({comp, {{"", comp, {"A", "B", "G", "R", "Z"}, {H, F, H, H, F}, -7, 5, 277, 531}}, {true}});
        files.push_back({std::string(comp) + "-layers",
                         {{"", comp,
                           {"A", "B", "G", "R", "Y", "diffuse.B", "diffuse.G", "diffuse.R", "spec.R", "spec.G"},
                           {H, H, H, H, H, H, H, H, H, F}, 0, 0, 300, 260, 1}},
                         {true}});
        files.push_back({std::string(comp) + "-ramp", {{"", comp, {"B", "G", "R"}, {H, H, H}, -3, 0, 700, 70, 2}}, {true}});
        files.push_back({std::string(comp) + "-column", {{"", comp, {"B", "G", "R"}, {H, H, H}, 5, 0, 1, 77}}, {true}});
        files.push_back({std::string(comp) + "-row", {{"", comp, {"R", "Y"}, {H, F}, 0, 9, 131, 1}}, {true}});
        files.push_back({std::string(comp) + "-pixel", {{"", comp, {"B", "G", "R"}, {F, F, F}, 2, 2, 1, 1}}, {true}});
        files.push_back({std::string(comp) + "-odd", {{"", comp, {"B", "G", "R", "Y"}, {H, H, H, H}, 1, 1, 9, 300, 1}}, {true}});
    }
    // B44: mixed half and float channels (floats stored as they are), flat blocks (B44A's 3-byte
    // ones: smooth values), partial blocks at the right and at a chunk's bottom, tiny windows.
    for (const char* comp : {"b44", "b44a"}) {
        files.push_back({comp, {{"", comp, {"A", "B", "G", "R", "Z"}, {H, F, H, H, F}, -7, 5, 277, 531}}, {true}});
        files.push_back({std::string(comp) + "-smooth", {{"", comp, {"B", "G", "R", "Z"}, {H, H, H, F}, 3, -2, 300, 263, 1}}, {true}});
        files.push_back({std::string(comp) + "-ramp", {{"", comp, {"G", "R"}, {H, H}, -3, 0, 701, 70, 2}}, {true}});
        files.push_back({std::string(comp) + "-column", {{"", comp, {"R", "Z"}, {H, F}, 5, 0, 1, 77, 1}}, {true}});
        files.push_back({std::string(comp) + "-row", {{"", comp, {"R", "Z"}, {H, F}, 0, 9, 131, 1}}, {true}});
        files.push_back({std::string(comp) + "-pixel", {{"", comp, {"R"}, {H}, 2, 2, 1, 1}}, {true}});
        files.push_back({std::string(comp) + "-odd", {{"", comp, {"B", "G", "R", "Y"}, {H, H, H, H}, 1, 1, 9, 301, 1}}, {true}});
    }
    files.push_back({"b44-parts",
                     {{"rgba", "b44a", {"R", "G", "B", "A"}, {H, H, H, H}, 0, 0, 300, 260, 1},
                      {"diffuse", "b44", {"R", "G", "B"}, {H, H, H}, 20, 10, 150, 240}},
                     {true, true}});
    files.push_back({"pxr24-smooth", {{"", "pxr24", {"R", "Z"}, {H, F}, 3, 1, 33, 40, 1}}, {true}});
    files.push_back({"pxr24-pixel", {{"", "pxr24", {"Z"}, {F}, 0, 0, 1, 1}}, {true}});
    files.push_back({"dwa-parts",
                     {{"rgba", "dwaa", {"R", "G", "B", "A"}, {H, H, H, H}, 0, 0, 300, 260},
                      {"diffuse", "dwab", {"R", "G", "B"}, {H, H, H}, 20, 10, 150, 240}},
                     {true, true}});
    for (const File& file : files) {
        if (!kDwaBitsAsOpenExr && file.name.rfind("dwa", 0) == 0) continue;
        INFO(file.name);
        const std::string path = dir.file((file.name + ".exr").c_str());
        write(path, file.parts);
        tc::io::Read read(path);
        const RenderContext ctx;
        const auto hdr = read.header(0);
        REQUIRE(hdr->error.empty());
        REQUIRE(hdr->parts.size() == file.ours.size());
        for (std::size_t p = 0; p < file.ours.size(); ++p) CHECK((hdr->parts[p].exr != nullptr) == file.ours[p]);
        const Box2i rod = read.getRegionOfDefinition(ctx);
        auto readAll = [&](bool fast, const Box2i& box, const tc::image::ChannelSet* channels) {
            tc::io::Read::setFastExr(fast);
            tc::render::TileCache cache(256 << 20);
            tc::render::Evaluator ev(cache);
            return channels ? ev.readRegion(&read, ctx, box, *channels) : ev.readRegion(&read, ctx, box);
        };
        auto same = [](const tc::image::ImageBuffer& a, const tc::image::ImageBuffer& b) {
            REQUIRE(a.channels() == b.channels());
            REQUIRE(a.bounds() == b.bounds());
            for (int c = 0; c < a.channelCount(); ++c)
                for (int y = a.bounds().y1; y < a.bounds().y2; ++y)
                    REQUIRE(std::memcmp(a.row(c, y), b.row(c, y), sizeof(float) * std::size_t(a.bounds().width())) == 0);
        };
        same(readAll(true, rod, nullptr), readAll(false, rod, nullptr));
        // A row of tiles and a few channels (not every part, a subset of one part's channels).
        const Box2i box{rod.x1 + 30, rod.y1 + 260, rod.x1 + 90, rod.y1 + 270};
        const tc::image::ChannelSet some{"rgba.green", "depth.Z", "motion.v"};
        same(readAll(true, box, &some), readAll(false, box, &some));
        // Channels before the last (PIZ stops decoding after them), the whole data window.
        const tc::image::ChannelSet first{"rgba.blue", "rgba.green"};
        same(readAll(true, rod, &first), readAll(false, rod, &first));
    }
}
