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
