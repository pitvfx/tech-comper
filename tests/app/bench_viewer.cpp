// Interactive cost: change a knob, re-render the viewer. Hidden; run in release-app:
//   ./build/release-app/tests/app/tc_app_tests "[!benchmark]"
#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "tc/app/viewer_widget.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"
#include "tc/render/tile_cache.h"

#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#include "tc/io/write.h"

namespace fs = std::filesystem;

namespace {

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}  // namespace

TEST_CASE("Viewer: knob edit to new image, 1080p", "[!benchmark][app][viewer]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_bench_viewer_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const std::string path = (dir / "plate.exr").string();
    {
        tc::image::ImageBuffer img(tc::core::Box2i{0, 0, 1920, 1080}, {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "depth.Z"});
        std::mt19937 rng(1);
        std::uniform_real_distribution<float> u(0.0f, 1.0f);
        for (int c = 0; c < img.channelCount(); ++c)
            for (int y = 0; y < 1080; ++y)
                for (int x = 0; x < 1920; ++x) img.at(c, x, y) = u(rng);
        tc::io::WriteOptions o;
        o.format = img.bounds();
        REQUIRE(tc::io::writeImage(path, img, o).empty());
    }
    const char* scripts[][2] = {
        {"gain", "input src;\nparam float gain = 1.0 [0, 4];\nout.rgb = src(x, y).rgb * gain;\n"},
        {"grade", "input src;\nparam float gain = 1.0 [0, 4];\nparam float gamma = 1.0;\nparam vec3 lift;\n"
                  "vec3 c = src(x, y).rgb * gain + lift;\nout.rgb = vec3(pow(max(c.x, 0.0), 1.0 / gamma), pow(max(c.y, 0.0), 1.0 / gamma), pow(max(c.z, 0.0), 1.0 / gamma));\n"},
        {"blur9", "input src;\nparam float gain = 1.0;\nvec3 s = vec3(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += src(x + i, y + j).rgb;\n"
                  "out.rgb = s / 81.0 * gain;\n"},
        {"generator", "param float gain = 1.0;\nout = vec4(float(x) / float(width), float(y) / float(height), 0.25, 1.0) * gain;\n"},
    };
    tc::render::TileCache cache(std::size_t{2} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& read = g.create<tc::io::Read>(path);
    for (const auto& [name, src] : scripts) {
        auto& e = g.create<tc::nodes::Expression>();
        e.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
        REQUIRE(e.setSource(src).empty());
        if (e.inputCount()) REQUIRE(g.connect(e, 0, &read));
        tc::app::ViewerWidget viewer(ev);
        viewer.resize(960, 540);
        viewer.setNode(&e);  // first render: reads the file
        std::vector<double> total, render;
        for (int i = 0; i < 15; ++i) {
            e.setParam("gain", {1.0 + 0.01 * (i + 1)});
            const auto t0 = std::chrono::steady_clock::now();
            viewer.refresh();
            total.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            render.push_back(viewer.renderMs());
        }
        const double t = median(total), r = median(render);
        std::printf("%-10s knob edit -> image: %6.1f ms  (render %6.1f, display %6.1f)\n", name, t, r, t - r);
    }
    fs::remove_all(dir);
}
#endif
