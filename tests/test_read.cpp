#include <catch2/catch_test_macros.hpp>
#include "tc/io/write.h"
#include <thread>

#include <OpenImageIO/imageio.h>

#include <chrono>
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
