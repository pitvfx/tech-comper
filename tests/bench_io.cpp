// Benchmarks are hidden ([!benchmark]); run in release-native: tc_tests "[!benchmark][io]"
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <random>
#include <string>

#include "tc/graph/graph.h"
#include "tc/io/read.h"
#include "tc/io/write.h"
#include "tc/render/evaluator.h"

#include <OpenImageIO/imageio.h>
#include <vector>

namespace fs = std::filesystem;
using tc::core::Box2i;

// Reading a 1080p, 5-channel, zip-compressed EXR cold (nothing cached), through the evaluator as
// a script's input would be: whole frame, all channels.
TEST_CASE("Read 1080p zip EXR (5 channels), cold", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_io_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i format{0, 0, 1920, 1080};
    tc::image::ImageBuffer img(format, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    const std::string path = (dir / "plate.exr").string();
    tc::io::WriteOptions opt;
    opt.format = format;
    REQUIRE(tc::io::writeImage(path, img, opt).empty());

    tc::graph::Graph g;
    auto& read = g.create<tc::io::Read>(path);
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator all(cache), one(cache, {1});
    BENCHMARK("whole frame, all threads") {
        cache.clear();
        return all.readRegion(&read, tc::graph::RenderContext{1.0}, format).byteSize();
    };
    BENCHMARK("whole frame as a view (no copy out), all threads") {
        cache.clear();
        return all.view(&read, tc::graph::RenderContext{1.0}, format).tileCount();
    };
    BENCHMARK("whole frame, 1 thread") {
        cache.clear();
        return one.readRegion(&read, tc::graph::RenderContext{1.0}, format).byteSize();
    };
    fs::remove_all(dir);
}

// A render's AOVs: 4K, 24 half channels (rgba, six rgb layers, motion u/v), zip; once as one part
// and once with a part per layer. Read cold (nothing cached): every channel (what a request got
// before channel requests), rgba only (a comp using the beauty), and one row of tiles of rgba (a
// viewer at 1:1 on part of the frame).
namespace {

const std::vector<std::pair<std::string, std::vector<std::string>>> kAovLayers = {
    {"", {"R", "G", "B", "A"}},
    {"diffuse", {"R", "G", "B"}},
    {"specular", {"R", "G", "B"}},
    {"emission", {"R", "G", "B"}},
    {"indirect", {"R", "G", "B"}},
    {"normal", {"R", "G", "B"}},
    {"position", {"R", "G", "B"}},
    {"motion", {"u", "v"}},
};

void writeAovs(const std::string& path, int w, int h, bool multiPart, const char* compression = "zip") {
    std::vector<OIIO::ImageSpec> specs;
    auto spec = [&](const std::vector<std::string>& names, const std::string& part) {
        OIIO::ImageSpec s(w, h, int(names.size()), OIIO::TypeDesc::HALF);
        s.channelnames = names;
        s.attribute("compression", compression);
        if (!part.empty()) s.attribute("oiio:subimagename", part);
        return s;
    };
    if (multiPart) {
        for (const auto& [layer, chans] : kAovLayers) specs.push_back(spec(chans, layer.empty() ? "rgba" : layer));
    } else {
        std::vector<std::string> all;
        for (const auto& [layer, chans] : kAovLayers)
            for (const std::string& c : chans) all.push_back(layer.empty() ? c : layer + "." + c);
        specs.push_back(spec(all, ""));
    }
    auto out = OIIO::ImageOutput::create(path);
    REQUIRE(out);
    REQUIRE(out->open(path, int(specs.size()), specs.data()));
    for (std::size_t i = 0; i < specs.size(); ++i) {
        if (i > 0) REQUIRE(out->open(path, specs[i], OIIO::ImageOutput::AppendSubimage));
        const int n = specs[i].nchannels;
        std::vector<float> px(std::size_t(w) * std::size_t(h) * std::size_t(n));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int c = 0; c < n; ++c)
                    px[(std::size_t(y) * std::size_t(w) + std::size_t(x)) * std::size_t(n) + std::size_t(c)] =
                        std::sin(float(x * (c + 1 + int(i))) * 0.003f) * 0.5f + float(y) / float(h);
        REQUIRE(out->write_image(OIIO::TypeDesc::FLOAT, px.data()));
    }
    REQUIRE(out->close());
}

}  // namespace

TEST_CASE("Read 4K EXR with 24 AOV channels, cold", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_aov_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const int W = 3840, H = 2160;
    const Box2i format{0, 0, W, H};
    const std::string single = (dir / "single.exr").string(), multi = (dir / "multi.exr").string();
    writeAovs(single, W, H, false);
    writeAovs(multi, W, H, true);

    tc::graph::Graph g;
    auto& a = g.create<tc::io::Read>(single);
    auto& b = g.create<tc::io::Read>(multi);
    REQUIRE(a.getChannels(tc::graph::RenderContext{1.0}).size() == 24);
    REQUIRE(b.getChannels(tc::graph::RenderContext{1.0}).size() == 24);
    tc::render::TileCache cache(8ull << 30);
    tc::render::Evaluator ev(cache);
    const tc::graph::RenderContext ctx{1.0};
    const tc::image::ChannelSet rgba = tc::image::rgbaChannels();
    const Box2i row{0, 1024, W, 1280};  // one row of tiles

    // What each request keeps in the cache.
    auto cached = [&](auto&& fetch) {
        cache.clear();
        fetch();
        return cache.bytesUsed() >> 20;
    };
    WARN("cache after a request, MB: all channels " << cached([&] { ev.view(&a, ctx, format); }) << ", rgba "
                                                     << cached([&] { ev.view(&a, ctx, format, rgba); }) << ", rgba of one tile row "
                                                     << cached([&] { ev.view(&a, ctx, row, rgba); }));

    BENCHMARK("one part: all 24 channels") {
        cache.clear();
        return ev.view(&a, ctx, format).tileCount();
    };
    BENCHMARK("one part: rgba") {
        cache.clear();
        return ev.view(&a, ctx, format, rgba).tileCount();
    };
    BENCHMARK("one part: rgba, one row of tiles") {
        cache.clear();
        return ev.view(&a, ctx, row, rgba).tileCount();
    };
    BENCHMARK("part per layer: all 24 channels") {
        cache.clear();
        return ev.view(&b, ctx, format).tileCount();
    };
    BENCHMARK("part per layer: rgba") {
        cache.clear();
        return ev.view(&b, ctx, format, rgba).tileCount();
    };
    BENCHMARK("part per layer: rgba, one row of tiles") {
        cache.clear();
        return ev.view(&b, ctx, row, rgba).tileCount();
    };
    fs::remove_all(dir);
}

// PIZ files (lossless wavelet + Huffman; common for grain plates and older pipelines), read by our
// decoder and by OpenImageIO (Read::setFastExr(false)): a 1080p 5-channel float plate and the 4K
// 24 half AOVs in one part.
TEST_CASE("Read PIZ EXR, cold", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_piz_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i hd{0, 0, 1920, 1080};
    tc::image::ImageBuffer img(hd, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    const std::string plate = (dir / "plate.exr").string(), aovs = (dir / "aovs.exr").string();
    tc::io::WriteOptions opt;
    opt.format = hd;
    opt.compression = "piz";
    REQUIRE(tc::io::writeImage(plate, img, opt).empty());
    const int W = 3840, H = 2160;
    writeAovs(aovs, W, H, false, "piz");

    tc::graph::Graph g;
    auto& a = g.create<tc::io::Read>(plate);
    auto& b = g.create<tc::io::Read>(aovs);
    REQUIRE(a.header(1.0)->parts[0].exr);
    REQUIRE(b.header(1.0)->parts[0].exr);
    tc::render::TileCache cache(8ull << 30);
    tc::render::Evaluator ev(cache), one(cache, {1});
    const tc::graph::RenderContext ctx{1.0};
    const tc::image::ChannelSet rgba = tc::image::rgbaChannels();
    const bool was = tc::io::Read::fastExr();
    for (const bool fast : {true, false}) {
        tc::io::Read::setFastExr(fast);
        const std::string who = fast ? "ours: " : "OIIO: ";
        BENCHMARK(who + "1080p 5 float channels") {
            cache.clear();
            return ev.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "1080p 5 float channels, 1 thread") {
            cache.clear();
            return one.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "4K 24 half AOVs: all") {
            cache.clear();
            return ev.view(&b, ctx, Box2i{0, 0, W, H}).tileCount();
        };
        BENCHMARK(who + "4K 24 half AOVs: rgba") {
            cache.clear();
            return ev.view(&b, ctx, Box2i{0, 0, W, H}, rgba).tileCount();
        };
    }
    tc::io::Read::setFastExr(was);
    fs::remove_all(dir);
}

TEST_CASE("Read DWA EXR, cold", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_dwa_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i hd{0, 0, 1920, 1080};
    tc::image::ImageBuffer img(hd, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    const std::string dwaa = (dir / "plate_dwaa.exr").string(), dwab = (dir / "plate_dwab.exr").string(),
                      aovs = (dir / "aovs.exr").string();
    tc::io::WriteOptions opt;
    opt.format = hd;
    opt.half = true;
    opt.compression = "dwaa";
    REQUIRE(tc::io::writeImage(dwaa, img, opt).empty());
    opt.compression = "dwab";
    REQUIRE(tc::io::writeImage(dwab, img, opt).empty());
    const int W = 3840, H = 2160;
    writeAovs(aovs, W, H, false, "dwaa");

    tc::graph::Graph g;
    auto& a = g.create<tc::io::Read>(dwaa);
    auto& b = g.create<tc::io::Read>(dwab);
    auto& c = g.create<tc::io::Read>(aovs);
    REQUIRE(a.header(1.0)->parts[0].exr);
    REQUIRE(b.header(1.0)->parts[0].exr);
    REQUIRE(c.header(1.0)->parts[0].exr);
    tc::render::TileCache cache(8ull << 30);
    tc::render::Evaluator ev(cache), one(cache, {1});
    const tc::graph::RenderContext ctx{1.0};
    const tc::image::ChannelSet rgba = tc::image::rgbaChannels();
    const bool was = tc::io::Read::fastExr();
    for (const bool fast : {true, false}) {
        tc::io::Read::setFastExr(fast);
        const std::string who = fast ? "ours: " : "OIIO: ";
        BENCHMARK(who + "1080p 5 half channels, dwaa") {
            cache.clear();
            return ev.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "1080p 5 half channels, dwaa, 1 thread") {
            cache.clear();
            return one.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "1080p 5 half channels, dwab") {
            cache.clear();
            return ev.view(&b, ctx, hd).tileCount();
        };
        BENCHMARK(who + "4K 24 half AOVs dwaa: all") {
            cache.clear();
            return ev.view(&c, ctx, Box2i{0, 0, W, H}).tileCount();
        };
        BENCHMARK(who + "4K 24 half AOVs dwaa: rgba") {
            cache.clear();
            return ev.view(&c, ctx, Box2i{0, 0, W, H}, rgba).tileCount();
        };
    }
    tc::io::Read::setFastExr(was);
    fs::remove_all(dir);
}

TEST_CASE("Read B44 EXR, cold", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_b44_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i hd{0, 0, 1920, 1080};
    tc::image::ImageBuffer img(hd, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    const std::string b44 = (dir / "plate_b44.exr").string(), b44a = (dir / "plate_b44a.exr").string(),
                      aovs = (dir / "aovs.exr").string();
    tc::io::WriteOptions opt;
    opt.format = hd;
    opt.half = true;
    opt.compression = "b44";
    REQUIRE(tc::io::writeImage(b44, img, opt).empty());
    opt.compression = "b44a";
    REQUIRE(tc::io::writeImage(b44a, img, opt).empty());
    const int W = 3840, H = 2160;
    writeAovs(aovs, W, H, false, "b44");

    tc::graph::Graph g;
    auto& a = g.create<tc::io::Read>(b44);
    auto& b = g.create<tc::io::Read>(b44a);
    auto& c = g.create<tc::io::Read>(aovs);
    REQUIRE(a.header(1.0)->parts[0].exr);
    REQUIRE(b.header(1.0)->parts[0].exr);
    REQUIRE(c.header(1.0)->parts[0].exr);
    tc::render::TileCache cache(8ull << 30);
    tc::render::Evaluator ev(cache), one(cache, {1});
    const tc::graph::RenderContext ctx{1.0};
    const tc::image::ChannelSet rgba = tc::image::rgbaChannels();
    const bool was = tc::io::Read::fastExr();
    for (const bool fast : {true, false}) {
        tc::io::Read::setFastExr(fast);
        const std::string who = fast ? "ours: " : "OIIO: ";
        BENCHMARK(who + "1080p 5 half channels, b44") {
            cache.clear();
            return ev.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "1080p 5 half channels, b44, 1 thread") {
            cache.clear();
            return one.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "1080p 5 half channels, b44a") {
            cache.clear();
            return ev.view(&b, ctx, hd).tileCount();
        };
        BENCHMARK(who + "4K 24 half AOVs b44: all") {
            cache.clear();
            return ev.view(&c, ctx, Box2i{0, 0, W, H}).tileCount();
        };
        BENCHMARK(who + "4K 24 half AOVs b44: rgba") {
            cache.clear();
            return ev.view(&c, ctx, Box2i{0, 0, W, H}, rgba).tileCount();
        };
    }
    tc::io::Read::setFastExr(was);
    fs::remove_all(dir);
}

TEST_CASE("Read PXR24 EXR, cold", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_pxr24_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i hd{0, 0, 1920, 1080};
    tc::image::ImageBuffer img(hd, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    const std::string plate = (dir / "plate.exr").string();
    tc::io::WriteOptions opt;
    opt.format = hd;
    opt.compression = "pxr24";
    REQUIRE(tc::io::writeImage(plate, img, opt).empty());
    tc::graph::Graph g;
    auto& a = g.create<tc::io::Read>(plate);
    REQUIRE(a.header(1.0)->parts[0].exr);
    tc::render::TileCache cache(8ull << 30);
    tc::render::Evaluator ev(cache), one(cache, {1});
    const tc::graph::RenderContext ctx{1.0};
    const bool was = tc::io::Read::fastExr();
    for (const bool fast : {true, false}) {
        tc::io::Read::setFastExr(fast);
        const std::string who = fast ? "ours: " : "OIIO: ";
        BENCHMARK(who + "1080p 5 float channels") {
            cache.clear();
            return ev.view(&a, ctx, hd).tileCount();
        };
        BENCHMARK(who + "1080p 5 float channels, 1 thread") {
            cache.clear();
            return one.view(&a, ctx, hd).tileCount();
        };
    }
    tc::io::Read::setFastExr(was);
    fs::remove_all(dir);
}

// Writing EXRs: 1080p 5 float channels and 4K 24 half AOVs, per compression.
static void benchWrites(const std::vector<const char*>& compressions) {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_write_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i hd{0, 0, 1920, 1080};
    tc::image::ImageBuffer img(hd, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    const Box2i uhd{0, 0, 3840, 2160};
    std::vector<std::string> names;
    for (const char* l : {"rgba", "diffuse", "specular", "sss", "emission", "indirect", "volume"})
        for (const char* c : {"red", "green", "blue"}) names.push_back(std::string(l) + "." + c);
    names.insert(names.begin() + 3, "rgba.alpha");
    names.push_back("motion.u");
    names.push_back("motion.v");
    tc::image::ChannelSet bigSet;
    for (const std::string& n : names) bigSet.insert(n);
    tc::image::ImageBuffer big(uhd, bigSet);
    for (int c = 0; c < big.channelCount(); ++c)
        for (int y = 0; y < 2160; ++y)
            for (int x = 0; x < 3840; ++x) big.at(c, x, y) = std::sin(float(x + 3 * c) * 0.003f) * float(y % 97) * 0.01f;
    for (const bool fast : {true, false}) {
        tc::io::setFastExrWrite(fast);
        const std::string who = fast ? "ours: " : "OIIO: ";
        for (const char* comp : compressions) {
            tc::io::WriteOptions opt;
            opt.format = hd;
            opt.compression = comp;
            const std::string a = (dir / "a.exr").string();
            BENCHMARK(who + "1080p 5 float, " + comp) { return tc::io::writeImage(a, img, opt).size(); };
            WARN(who << comp << " sizes: 1080p float " << fs::file_size(a));
            opt.half = true;
            BENCHMARK(who + "1080p 5 half, " + comp) { return tc::io::writeImage(a, img, opt).size(); };
            WARN(who << comp << " sizes: 1080p half " << fs::file_size(a));
            opt.format = uhd;
            BENCHMARK(who + "4K 24 half, " + comp) { return tc::io::writeImage(a, big, opt).size(); };
            WARN(who << comp << " sizes: 4K 24 half " << fs::file_size(a));
        }
    }
    tc::io::setFastExrWrite(true);
    fs::remove_all(dir);
}

TEST_CASE("Write EXR", "[!benchmark][io]") { benchWrites({"zip", "zips", "piz", "pxr24", "none", "dwaa", "dwab"}); }

TEST_CASE("Write B44 EXR", "[!benchmark][io]") { benchWrites({"b44", "b44a"}); }


// writeFrame of a cached node (a Read of a 4K 24-channel file, then 1080p 5 channels): the copy out
// of the cache plus the write.
TEST_CASE("writeFrame from the cache", "[!benchmark][io]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_wf_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const Box2i uhd{0, 0, 3840, 2160}, hd{0, 0, 1920, 1080};
    tc::image::ChannelSet bigSet;
    for (const char* l : {"rgba", "diffuse", "specular", "sss", "emission", "indirect", "volume"})
        for (const char* c : {"red", "green", "blue"}) bigSet.insert(std::string(l) + "." + c);
    bigSet.insert("rgba.alpha");
    bigSet.insert("motion.u");
    bigSet.insert("motion.v");
    tc::image::ImageBuffer big(uhd, bigSet);
    for (int c = 0; c < big.channelCount(); ++c)
        for (int y = 0; y < 2160; ++y)
            for (int x = 0; x < 3840; ++x) big.at(c, x, y) = std::sin(float(x + 3 * c) * 0.003f) * float(y % 97) * 0.01f;
    tc::image::ImageBuffer img(hd, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
    for (int c = 0; c < 5; ++c)
        for (int y = 0; y < 1080; ++y)
            for (int x = 0; x < 1920; ++x) img.at(c, x, y) = std::sin(float(x * (c + 1)) * 0.01f) * 0.5f + float(y) / 1080.0f;
    tc::io::WriteOptions o;
    o.format = uhd;
    o.half = true;
    REQUIRE(tc::io::writeImage((dir / "big.exr").string(), big, o).empty());
    o.format = hd;
    REQUIRE(tc::io::writeImage((dir / "hd.exr").string(), img, o).empty());
    tc::graph::Graph g;
    auto& rb = g.create<tc::io::Read>((dir / "big.exr").string());
    auto& rh = g.create<tc::io::Read>((dir / "hd.exr").string());
    tc::render::TileCache cache(8ull << 30);
    tc::render::Evaluator ev(cache);
    const std::string out = (dir / "out.####.exr").string();
    for (const char* comp : {"zip", "none"}) {
        tc::io::WriteOptions w;
        w.half = true;
        w.compression = comp;
        w.format = uhd;
        REQUIRE(tc::io::writeFrame(ev, rb, 1.0, out, w).empty());  // warm
        BENCHMARK(std::string("4K 24 half AOVs, ") + comp) { return tc::io::writeFrame(ev, rb, 1.0, out, w).size(); };
        w.format = hd;
        REQUIRE(tc::io::writeFrame(ev, rh, 1.0, out, w).empty());
        BENCHMARK(std::string("1080p 5 half, ") + comp) { return tc::io::writeFrame(ev, rh, 1.0, out, w).size(); };
    }
    fs::remove_all(dir);
}
