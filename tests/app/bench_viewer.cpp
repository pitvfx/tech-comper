// Interactive cost: change a knob, re-render the viewer. Hidden; run in release-app:
//   ./build/release-app/tests/app/tc_app_tests "[!benchmark]"
#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QGuiApplication>
#include <QWindow>
#include <QPointF>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "tc/app/gpu_display.h"
#include "tc/app/main_window.h"
#include "tc/app/timeline.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/color/color.h"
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
        // A 960x540 viewer: fitted (1080p at ~0.48: every 2nd pixel), then at 1:1 (a quarter visible).
        for (const bool oneToOne : {false, true}) {
            tc::app::ViewerWidget viewer(ev);
            viewer.resize(960, 540);
            viewer.setNode(&e);  // first render: reads the file
            REQUIRE(viewer.waitForRender());
            if (oneToOne) {
                viewer.setView(1.0, QPointF(960, 540));
                QCoreApplication::processEvents();
                REQUIRE(viewer.waitForRender());
            }
            std::vector<double> total, render;
            for (int i = 0; i < 15; ++i) {
                e.setParam("gain", {1.0 + 0.01 * (i + 1)});
                const auto t0 = std::chrono::steady_clock::now();
                viewer.refresh();
                REQUIRE(viewer.waitForRender());  // in the background: until the image is on screen
                total.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                render.push_back(viewer.renderMs());
            }
            const double t = median(total), r = median(render);
            std::printf("%-10s %-6s knob edit -> image: %6.1f ms  (render %6.1f, display %6.1f)  step %d, %dx%d rendered\n", name,
                        oneToOne ? "1:1" : "fitted", t, r, t - r, viewer.step(), viewer.renderedBox().width(), viewer.renderedBox().height());
        }
    }
    fs::remove_all(dir);
}
TEST_CASE("Viewer: knob edit to new image, 4K fitted", "[!benchmark][app][viewer]") {
    // A 4096x4096 source (cached before timing, as a Read's frame would be) and a 9x9 blur on it,
    // in a 960x540 viewer: fitted (zoom 0.125), every 4th pixel renders.
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 4096, 4096});
    REQUIRE(src.setSource("out = vec4(float(x % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    (void)ev.view(&src, {1}, src.format());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input src;\nparam float gain = 1.0;\nvec3 s = vec3(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += src(x + i, y + j).rgb;\n"
                        "out.rgb = s / 81.0 * gain;\n").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::app::ViewerWidget viewer(ev);
    viewer.resize(960, 540);
    viewer.setNode(&e);
    REQUIRE(viewer.waitForRender());
    std::vector<double> total;
    for (int i = 0; i < 9; ++i) {
        e.setParam("gain", {1.0 + 0.01 * (i + 1)});
        const auto t0 = std::chrono::steady_clock::now();
        viewer.refresh();
        REQUIRE(viewer.waitForRender());  // with a coarse preview first (renders > 50 ms)
        total.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::printf("blur9 4K fitted knob edit -> image: %6.1f ms  step %d\n", median(total), viewer.step());
    const auto t0 = std::chrono::steady_clock::now();
    e.setParam("gain", {3.0});
    (void)ev.view(&e, {1}, src.format());
    std::printf("blur9 4K full render (before: what the viewer did): %6.1f ms\n",
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

TEST_CASE("Viewer: pans after the region prefetch, 4K at 1:1", "[!benchmark][app][viewer][prefetch]") {
    // A 9x9 blur of a cached 4K source in a 960x540 viewer at 1:1: each pan moves a view's width
    // to pixels not shown yet. Without the region prefetch they render; with it (waited for after
    // each edit) they view cached tiles.
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 4096, 2160});
    REQUIRE(src.setSource("out = vec4(float(x % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    (void)ev.view(&src, {1}, src.format());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input src;\nparam float gain = 1.0;\nvec3 s = vec3(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += src(x + i, y + j).rgb;\n"
                        "out.rgb = s / 81.0 * gain;\n").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::app::ViewerWidget viewer(ev);
    g.setEditGuard([&] { viewer.stopRendering(); });
    viewer.resize(960, 540);
    viewer.setNode(&e);
    REQUIRE(viewer.waitForRender());
    for (const bool region : {false, true}) {
        viewer.setRegionPrefetch(region);
        std::vector<double> pans, waits;
        for (int round = 0; round < 5; ++round) {
            e.setParam("gain", {1.0 + 0.01 * (round + 1) + (region ? 0.5 : 0.0)});
            viewer.setView(1.0, QPointF(480, 270));
            REQUIRE(viewer.waitForRender());
            const auto w0 = std::chrono::steady_clock::now();
            if (region) {
                const int before = viewer.regionsPrefetched();
                while (viewer.regionsPrefetched() == before) QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
            }
            waits.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count());
            for (int k = 1; k <= 3; ++k) {
                const auto t0 = std::chrono::steady_clock::now();
                viewer.setView(1.0, QPointF(480 + 960 * k, 270 + 540 * (k % 3)));
                REQUIRE(viewer.waitForRender());
                pans.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
        }
        std::printf("blur9 4K 1:1 pan -> image, region prefetch %s: %6.1f ms (prefetch after the edit took %6.1f ms)\n", region ? "on " : "off",
                    median(pans), median(waits));
    }
}

TEST_CASE("Viewer: zooms after the region prefetch, 4K fitted", "[!benchmark][app][viewer][prefetch]") {
    // The blur9 of a cached 4K source in a 960x540 viewer, fitted (step 4): after each edit, a
    // zoom in (1:2, step 2) and a zoom out (1:8, step 8). With the region prefetch (waited for:
    // step 8 of the image, step 2 of the part shown) they view cached samples.
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 4096, 2160});
    REQUIRE(src.setSource("out = vec4(float(x % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    (void)ev.view(&src, {1}, src.format());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input src;\nparam float gain = 1.0;\nvec3 s = vec3(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += src(x + i, y + j).rgb;\n"
                        "out.rgb = s / 81.0 * gain;\n").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::app::ViewerWidget viewer(ev);
    g.setEditGuard([&] { viewer.stopRendering(); });
    viewer.resize(960, 540);
    viewer.setNode(&e);
    REQUIRE(viewer.waitForRender());
    for (const bool region : {false, true}) {
        viewer.setRegionPrefetch(region);
        std::vector<double> ins, outs, waits;
        for (int round = 0; round < 5; ++round) {
            for (const bool zoomIn : {true, false}) {
                e.setParam("gain", {1.0 + 0.01 * (round * 2 + zoomIn + 1) + (region ? 0.5 : 0.0)});
                viewer.setView(0.25, QPointF(2048, 1080));
                REQUIRE(viewer.waitForRender());
                REQUIRE(viewer.step() == 4);
                const auto w0 = std::chrono::steady_clock::now();
                if (region) {
                    const int before = viewer.regionsPrefetched();
                    while (viewer.regionsPrefetched() < before + 2) QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
                }
                waits.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count());
                const auto t0 = std::chrono::steady_clock::now();
                viewer.setView(zoomIn ? 0.5 : 0.125, QPointF(2048, 1080));
                REQUIRE(viewer.waitForRender());
                REQUIRE(viewer.step() == (zoomIn ? 2 : 8));
                (zoomIn ? ins : outs).push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
        }
        std::printf("blur9 4K fitted, region prefetch %s: zoom in (1:2) -> image %6.1f ms, zoom out (1:8) %6.1f ms (prefetch after the edit took %6.1f ms)\n",
                    region ? "on " : "off", median(ins), median(outs), median(waits));
    }
}

TEST_CASE("Viewer: upstream knob edit in a chain, fitted", "[!benchmark][app][viewer]") {
    // A source (cached before timing, as a Read's frame would be) -> grade (edited) -> a node below
    // it (viewed), in a 960x540 viewer fitted: the viewed node renders sampled; the grade too when
    // the node below reads it only at its own pixel (a look), not when it reads neighbours (blur9).
    const char* grade = "input src;\nparam float gain = 1.0;\nparam float gamma = 1.0;\nvec3 c = src(x, y).rgb * gain;\n"
                        "out.rgb = vec3(pow(max(c.x, 0.0), 1.0 / gamma), pow(max(c.y, 0.0), 1.0 / gamma), pow(max(c.z, 0.0), 1.0 / gamma));\n";
    const char* below[][2] = {
        {"look", "input src;\nparam float k = 1.0;\nvec3 c = src(x, y).rgb;\nfloat l = dot(c, vec3(0.2126, 0.7152, 0.0722));\nout.rgb = lerp(vec3(l), c, 1.2) * 0.9 * k + 0.02;\n"},
        {"blur9", "input src;\nparam float k = 1.0;\nvec3 s = vec3(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += src(x + i, y + j).rgb;\n"
                  "out.rgb = s / 81.0 * k;\n"},
    };
    for (const int size : {1920, 4096}) {
        tc::render::TileCache cache(std::size_t{4} << 30);
        tc::render::Evaluator ev(cache);
        tc::graph::Graph g;
        auto& src = g.create<tc::nodes::Expression>();
        const tc::core::Box2i format{0, 0, size, size == 1920 ? 1080 : 4096};
        src.setFormat(format);
        REQUIRE(src.setSource("out = vec4(float(x % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
        (void)ev.view(&src, {1}, format);
        for (const auto& [name, script] : below) {
            auto& gr = g.create<tc::nodes::Expression>();
            REQUIRE(gr.setSource(grade).empty());
            REQUIRE(g.connect(gr, 0, &src));
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource(script).empty());
            REQUIRE(g.connect(e, 0, &gr));
            tc::app::ViewerWidget viewer(ev);
            viewer.resize(960, 540);
            viewer.setNode(&e);
            REQUIRE(viewer.waitForRender());
            for (const bool editBelow : {false, true}) {
                std::vector<double> total;
                for (int i = 0; i < 9; ++i) {
                    if (editBelow) e.setParam("k", {1.0 + 0.01 * (i + 1)});
                    else gr.setParam("gain", {1.0 + 0.01 * (i + 1)});
                    const auto t0 = std::chrono::steady_clock::now();
                    viewer.refresh();
                    REQUIRE(viewer.waitForRender());
                    total.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                std::printf("grade -> %-5s %4dx%-4d fitted, %-5s edited -> image: %6.1f ms  step %d\n", name, format.width(), format.height(),
                            editBelow ? name : "grade", median(total), viewer.step());
            }
        }
    }
}

TEST_CASE("Viewer: playback, rendering and from the display cache", "[!benchmark][app][viewer]") {
    // 48 frames of a 1080p plate through a 3x3 blur and a grade, in a 960x540 viewer (fitted).
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(src.setSource("out = vec4(float((x + frame * 7) % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input s;\nparam float gain = 1.2;\nvec3 a = vec3(0.0);\n"
                        "for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) a += s(x + i, y + j).rgb;\n"
                        "out.rgb = pow(a / 9.0 * gain, vec3(0.8));").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::app::ViewerWidget viewer(ev);
    viewer.resize(960, 540);
    viewer.setNode(&e);
    REQUIRE(viewer.waitForRender());
    for (int pass = 0; pass < 2; ++pass) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int f = 1; f <= 48; ++f) {
            viewer.setFrame(f);
            REQUIRE(viewer.waitForRender());
        }
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("playback %s: %6.1f fps (%5.2f ms per frame)\n", pass == 0 ? "first pass (renders)" : "second pass (cached)", 48 / s, 1000 * s / 48);
    }
    // A first pass with the prefetch ahead (as the app plays: frames ahead render in batches while
    // the playhead waits for its own), after an edit so nothing is cached.
    viewer.setPrefetchRange(1, 48);
    viewer.setPlayDirection(1);
    viewer.setPlaying(true);
    REQUIRE(src.setSource("out = vec4(float((x + frame * 3) % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    viewer.setFrame(1);
    REQUIRE(viewer.waitForRender());
    {
        const auto t0 = std::chrono::steady_clock::now();
        for (int f = 2; f <= 48; ++f) {
            viewer.setFrame(f);
            REQUIRE(viewer.waitForRender());
        }
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("playback first pass, prefetch ahead: %6.1f fps (%5.2f ms per frame)\n", 47 / s, 1000 * s / 47);
    }
    viewer.setPlaying(false);
    // Prefetch: an edit upstream (every tile renders again), then the viewer fills the 48 frames by
    // itself while idle.
    viewer.setPrefetchRange(1, 48);
    REQUIRE(src.setSource("out = vec4(float((x + frame * 5) % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    const auto t0 = std::chrono::steady_clock::now();
    viewer.refresh();
    REQUIRE(viewer.waitForRender());
    while (viewer.cachedFrames(1, 48).size() < 48 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60))
        QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
    const double fill = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(viewer.cachedFrames(1, 48).size() == 48);
    std::printf("prefetch after an edit: 48 frames in %.2f s (%.1f ms per frame, %d ms of it the idle wait before starting)\n", fill,
                1000 * fill / 48, tc::app::ViewerWidget::kPrefetchIdleMs);
}

TEST_CASE("Viewer: a knob drag on a heavy script doesn't block the UI", "[!benchmark][app][viewer]") {
    // The 4K blur of the test above, fitted, while a knob changes every 16 ms for a second (a drag).
    // What counts: how long each edit holds the UI thread (stopping the render + starting the next),
    // how many images showed on the way, and the wait for the final image after the last edit.
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 4096, 4096});
    REQUIRE(src.setSource("out = vec4(float(x % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    (void)ev.view(&src, {1}, src.format());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input src;\nparam float gain = 1.0;\nvec3 s = vec3(0.0);\nfor (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += src(x + i, y + j).rgb;\n"
                        "out.rgb = s / 81.0 * gain;\n").empty());
    REQUIRE(g.connect(e, 0, &src));
    tc::app::ViewerWidget viewer(ev);
    g.setEditGuard([&] { viewer.stopRendering(); });
    viewer.resize(960, 540);
    viewer.setNode(&e);
    REQUIRE(viewer.waitForRender());
    int finals = 0;
    QObject::connect(&viewer, &tc::app::ViewerWidget::rendered, [&] { ++finals; });
    const int coarse0 = viewer.coarseShown();
    std::vector<double> blocked;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        e.setParam("gain", {1.0 + 0.01 * (i + 1)});
        viewer.refresh();
        blocked.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(16)) QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
    }
    const auto last = std::chrono::steady_clock::now();
    REQUIRE(viewer.waitForRender());
    const double tail = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - last).count();
    const double drag = std::chrono::duration<double, std::milli>(last - start).count();
    std::printf("blur9 4K fitted drag, 60 edits in %.0f ms: UI blocked per edit median %.2f ms, max %.2f ms; "
                "%d previews and %d final images shown during the drag; last edit -> final image %.1f ms\n",
                drag, median(blocked), *std::max_element(blocked.begin(), blocked.end()), viewer.coarseShown() - coarse0, finals - 1, tail);
}

TEST_CASE("Viewer: interactive renders and prefetch", "[!benchmark][app][viewer][prefetch]") {
    // A 1080p frame-dependent plate through a 5x5 blur and a grade, 960x540 viewer (fitted, 1:2).
    // What priorities could win: (1) the wait for a new frame while a prefetch renders another vs
    // idle, (2) scrubbing: images shown and frames prefetched meanwhile, (3) playback of uncached
    // frames at 24 fps with prefetch on and off.
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(src.setSource("param int gen;\nout = vec4(float((x + frame * 7 + gen) % 97) / 97.0, float(y % 89) / 89.0, 0.5, 1.0);").empty());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input s;\nparam float gain = 1.2;\nvec3 a = vec3(0.0);\n"
                        "for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) a += s(x + i, y + j).rgb;\n"
                        "out.rgb = pow(a / 25.0 * gain, vec3(0.8));").empty());
    REQUIRE(g.connect(e, 0, &src));
    auto& heavy = g.create<tc::nodes::Expression>();  // ~45 ms per frame: about the frame period
    heavy.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(heavy.setSource("param int gen;\nout = vec4(vec3(fbm(vec3(float(x) * 0.01, float(y) * 0.01, float(frame + gen) * 0.1), 3)), 1.0);").empty());
    tc::app::ViewerWidget viewer(ev);
    g.setEditGuard([&] { viewer.stopRendering(); });
    viewer.resize(960, 540);
    viewer.setNode(&e);
    REQUIRE(viewer.waitForRender());
    using clock = std::chrono::steady_clock;
    auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    auto pump = [](int forMs) {
        const auto t0 = clock::now();
        while (clock::now() - t0 < std::chrono::milliseconds(forMs)) QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
    };
    int gen = 0;
    auto fresh = [&] {  // nothing cached: every frame renders again
        viewer.stopRendering();
        src.setParam("gen", {double(++gen)});
        heavy.setParam("gen", {double(gen)});
        viewer.clearCache();
        pump(5);
        REQUIRE(viewer.waitForRender());
    };
    // (1) Frame changes, idle vs with a prefetch mid-render (started at a random point of it).
    std::mt19937 rng(7);
    for (const bool prefetching : {false, true}) {
        viewer.setPrefetchEnabled(prefetching);
        viewer.setPrefetchRange(1, 400);
        std::vector<double> waits;
        int f = 1;
        for (int k = 0; k < 16; ++k) {
            fresh();
            if (prefetching) {
                const auto t0 = clock::now();
                while (!viewer.prefetchRunning()) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    if (clock::now() - t0 > std::chrono::seconds(5)) FAIL("no prefetch");
                }
            }
            pump(int(rng() % 12));  // into the prefetch's render (same wait when idle)
            f += 100;  // never the frame being prefetched
            const auto t0 = clock::now();
            viewer.setFrame(f);
            REQUIRE(viewer.waitForRender());
            waits.push_back(ms(clock::now() - t0));
        }
        std::printf("new frame -> image, %s: median %.1f ms, max %.1f ms\n", prefetching ? "while prefetching" : "idle", median(waits),
                    *std::max_element(waits.begin(), waits.end()));
    }
    // (2) Scrubbing: a frame every 40 ms over 50 frames (2 s).
    viewer.setPrefetchEnabled(true);
    viewer.setPrefetchRange(1, 100);
    viewer.setFrame(1);
    fresh();
    {
        int shown = 0;
        auto c = QObject::connect(&viewer, &tc::app::ViewerWidget::rendered, [&] { ++shown; });
        const int p0 = viewer.prefetchedFrames();
        std::vector<double> waits;
        for (int f = 1; f <= 50; ++f) {
            const auto begin = clock::now();
            viewer.setFrame(f);
            REQUIRE(viewer.waitForRender());
            waits.push_back(ms(clock::now() - begin));
            while (clock::now() - begin < std::chrono::milliseconds(40)) QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        QObject::disconnect(c);
        std::printf("scrub 50 frames in 2 s: %d images shown, %d frames prefetched meanwhile, frame -> image median %.1f ms, max %.1f ms\n", shown,
                    viewer.prefetchedFrames() - p0, median(waits), *std::max_element(waits.begin(), waits.end()));
    }
    // (3) Playback at 24 fps (as Timeline: the next frame 1/fps after the previous began, at once if
    // it took longer), 48 uncached frames.
    for (const bool isHeavy : {false, true})
    for (const bool prefetching : {false, true}) {
        if (isHeavy) REQUIRE(g.connect(e, 0, &heavy));
        viewer.setPrefetchEnabled(prefetching);
        viewer.setPrefetchRange(1, 48);
        viewer.setFrame(1);
        fresh();
        viewer.setPlaying(true);
        const auto t0 = clock::now();
        std::vector<double> waits;
        for (int f = 1; f <= 48; ++f) {
            const auto begin = clock::now();
            viewer.setFrame(f);
            REQUIRE(viewer.waitForRender());
            waits.push_back(ms(clock::now() - begin));
            while (clock::now() - begin < std::chrono::microseconds(41667)) QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        viewer.setPlaying(false);
        const double s = std::chrono::duration<double>(clock::now() - t0).count();
        std::printf("playback at 24 fps, %s, prefetch %s: %.1f fps, frame request -> image median %.1f ms, max %.1f ms\n",
                    isHeavy ? "heavy" : "light", prefetching ? "on" : "off", 48 / s, median(waits), *std::max_element(waits.begin(), waits.end()));
    }
    REQUIRE(g.connect(e, 0, &src));
    // The render alone, for scale.
    fresh();
    viewer.setPrefetchEnabled(false);
    std::vector<double> renders;
    for (int k = 0; k < 8; ++k) {
        const auto t0 = clock::now();
        viewer.setFrame(1000 + k);
        REQUIRE(viewer.waitForRender());
        renders.push_back(ms(clock::now() - t0));
    }
    std::printf("one frame's render, idle: median %.1f ms:", median(renders));
    for (double r : renders) std::printf(" %.1f", r);
    std::printf("\n");
    for (int k = 0; k < 8; ++k) {
        pump(400);
        const auto t0 = clock::now();
        viewer.setFrame(2000 + k);
        REQUIRE(viewer.waitForRender());
        std::printf(" %.1f", ms(clock::now() - t0));
    }
    std::printf(" (each after 400 ms idle)\n");
}

TEST_CASE("Viewer: display conversion, built-in sRGB vs OCIO views", "[!benchmark][app][viewer][color]") {
    // The display conversion alone (no render): an exposure change re-displays the shown pixels.
    // A 1080p image in a 960x540 viewer (step 2: 960x540 samples) and in a 1920x1080 one (step 1).
    tc::render::TileCache cache(std::size_t{4} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(e.setSource("out = vec4(float(x) / 1920.0 * 4.0, float(y) / 1080.0, 0.18, 1.0);").empty());
    std::string error;
    const auto cg = tc::color::kOcioAvailable ? tc::color::Config::load("ocio://default", error) : nullptr;
    struct Case {
        const char* name;
        std::shared_ptr<const tc::color::Config> config;
        const char* display;
        const char* view;
        bool exact;
        bool gpuOff = false;  // GpuDisplay turned off: the CPU's LUT or exact processor (A/B)
    };
    std::vector<Case> cases{{"built-in sRGB", tc::color::Config::builtinSrgb(), "sRGB", "Standard", false}};
    if (cg) {
        cases.push_back({"Un-tone-mapped", cg, "sRGB - Display", "Un-tone-mapped", false});
        cases.push_back({"Un-tone-mapped exact", cg, "sRGB - Display", "Un-tone-mapped", true});
        cases.push_back({"ACES 1.0 SDR", cg, "sRGB - Display", "ACES 1.0 - SDR Video", false});
        cases.push_back({"ACES 1.0 SDR exact", cg, "sRGB - Display", "ACES 1.0 - SDR Video", true});
        cases.push_back({"ACES 1.0 SDR, GPU off", cg, "sRGB - Display", "ACES 1.0 - SDR Video", false, true});
    }
    for (const Case& c : cases)
        for (const auto& [w, h] : {std::pair{960, 540}, std::pair{1920, 1080}}) {
            tc::color::Config::setCurrent(c.config);
            tc::app::GpuDisplay::setEnabled(!c.gpuOff);
            tc::app::ViewerWidget viewer(ev);
            viewer.resize(w, h);
            viewer.setExactDisplay(c.exact);
            (void)viewer.setDisplayView("sRGB - Display", "Raw");  // something else first, so the next one bakes
            const auto b0 = std::chrono::steady_clock::now();
            REQUIRE(viewer.setDisplayView(c.display, c.view));
            const double bakeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b0).count();
            viewer.setNode(&e);
            REQUIRE(viewer.waitForRender());
            viewer.setView(w >= 1920 ? 1.0 : 0.5, QPointF(960, 540));
            QCoreApplication::processEvents();
            REQUIRE(viewer.waitForRender());
            std::vector<double> ms;
            for (int i = 0; i < 15; ++i) {
                const auto t0 = std::chrono::steady_clock::now();
                viewer.setExposure(0.01 * (i + 1));
                ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            const char* path = viewer.displayOnGpu() ? "GPU" : viewer.displayBaked() ? "LUT" : "CPU";
            std::printf("display %-20s %s %4dx%-4d viewer, step %d (%dx%d shown): %6.2f ms   (choosing the view: %.1f ms)\n", c.name, path, w, h,
                        viewer.step(), viewer.image().width(), viewer.image().height(), median(ms), bakeMs);
        }
    tc::app::GpuDisplay::setEnabled(true);
    tc::color::Config::setCurrent(tc::color::Config::builtinSrgb());
}
#endif

TEST_CASE("Viewer: paint cost of the shown image", "[!benchmark][app][viewer]") {
    // What a repaint costs on the UI thread (drawing the display image and the overlays), apart
    // from rendering and converting: pans and zooms within cached images pay only this; and the
    // paint of a new image after a knob edit (with the OpenGL canvas: its texture comes from the
    // render job).
    tc::render::TileCache cache(std::size_t{2} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(e.setSource("param float gain = 1.0; out = vec4(float(x) / 1920.0, float(y) / 1080.0, 0.18, 1.0) * gain;").empty());
    if (auto* gpu = tc::app::GpuDisplay::instance()) {
        // The render job's share: uploading the display image as a texture.
        for (const auto& [w, h] : {std::pair{960, 540}, std::pair{1920, 1080}}) {
            QImage image(w, h, QImage::Format_RGB32);
            image.fill(Qt::gray);
            double best = 1e9;
            for (int i = 0; i < 10; ++i) {
                const auto t0 = std::chrono::steady_clock::now();
                auto tex = gpu->upload(image);
                best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
            std::printf("texture upload %dx%d (render thread): %.2f ms\n", w, h, best);
        }
    }
    for (bool gl : {false, true})
        for (const auto& [w, h] : {std::pair{960, 540}, std::pair{1920, 1080}})
            for (double zoom : {0.5, 1.0, 2.0}) {
                tc::app::ViewerWidget::setGlCanvas(gl);
                tc::app::ViewerWidget viewer(ev);
                viewer.resize(w, h);
                viewer.show();
                for (int k = 0; k < 200 && !(viewer.windowHandle() && viewer.windowHandle()->isExposed()); ++k) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                viewer.setNode(&e);
                REQUIRE(viewer.waitForRender());
                viewer.setView(zoom, QPointF(960, 540));
                QCoreApplication::processEvents();
                REQUIRE(viewer.waitForRender());
                std::vector<double> ms;
                for (int i = 0; i < 20; ++i) {
                    const auto t0 = std::chrono::steady_clock::now();
                    viewer.repaintNow();
                    ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
                // A new image each time: a knob edit, rendered in the background, then painted.
                std::vector<double> fresh;
                for (int i = 0; i < 20; ++i) {
                    const int before = viewer.canvasPaints();
                    e.setParam("gain", {1.0 + 0.01 * (i + 1)});
                    viewer.refresh();
                    REQUIRE(viewer.waitForRender());
                    if (viewer.hasGlCanvas()) {
                        for (int k = 0; k < 1000 && viewer.canvasPaints() == before; ++k) QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                        REQUIRE(viewer.canvasPaints() > before);
                        fresh.push_back(viewer.canvasMs());
                    } else {
                        const auto t0 = std::chrono::steady_clock::now();
                        viewer.repaintNow();
                        fresh.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                    }
                }
                std::printf("paint %s %4dx%-4d viewer, zoom %.1f (%dx%d image): %6.2f ms, a new image %6.2f ms (%s)\n",
                            viewer.hasGlCanvas() ? "OpenGL" : "raster", w, h, zoom, viewer.image().width(), viewer.image().height(), median(ms),
                            median(fresh), qPrintable(QGuiApplication::platformName()));
            }
    tc::app::ViewerWidget::setGlCanvas(true);
}

TEST_CASE("Viewer: knob edit to the screen with a GPU display", "[!benchmark][app][viewer][color]") {
    // A shown viewer (the OpenGL canvas) with ACES 1.0 SDR on the GPU: the time from a knob edit
    // to the new image on screen (the canvas painted after the result arrived), with the GPU's
    // texture shown first vs the image read back and uploaded again.
    if (!tc::app::GpuDisplay::instance() || !tc::color::kOcioAvailable) {
        SUCCEED("no OpenGL here (or no OCIO)");
        return;
    }
    std::string error;
    const auto cg = tc::color::Config::load("ocio://default", error);
    REQUIRE(cg);
    tc::color::Config::setCurrent(cg);
    struct Restore {
        ~Restore() {
            tc::color::Config::setCurrent(tc::color::Config::builtinSrgb());
            tc::app::ViewerWidget::setTextureFirst(true);
        }
    } restore;
    tc::render::TileCache cache(std::size_t{2} << 30);
    tc::render::Evaluator ev(cache);
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(e.setSource("param float gain = 1.0; out = vec4(float(x) / 1920.0, float(y) / 1080.0, 0.18, 1.0) * gain;").empty());
    for (const auto& [w, h] : {std::pair{960, 540}, std::pair{1920, 1080}}) {
        for (bool first : {false, true, false, true}) {
            tc::app::ViewerWidget::setTextureFirst(first);
            tc::app::ViewerWidget viewer(ev);
            viewer.resize(w, h);
            viewer.show();
            for (int k = 0; k < 400 && !(viewer.windowHandle() && viewer.windowHandle()->isExposed()); ++k)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            REQUIRE(viewer.hasGlCanvas());
            REQUIRE(viewer.setDisplayView("sRGB - Display", "ACES 1.0 - SDR Video"));
            if (!viewer.displayOnGpu()) {
                SUCCEED("the CPU was faster for ACES here");
                return;
            }
            viewer.setPrefetchEnabled(false);
            viewer.setNode(&e);
            REQUIRE(viewer.waitForRender());
            std::vector<double> screen, done;
            for (int i = 0; i < 24; ++i) {
                const int shown = viewer.imagesShown();
                const auto t0 = std::chrono::steady_clock::now();
                e.setParam("gain", std::vector<double>{1.0 + 0.01 * (i + 1)});
                viewer.refresh();
                int paints = -1;
                double ms = 0.0;
                for (int k = 0; k < 20000; ++k) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents);
                    if (paints < 0 && viewer.imagesShown() > shown) paints = viewer.canvasPaints();
                    if (paints >= 0 && viewer.canvasPaints() > paints) {
                        ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
                REQUIRE(viewer.waitForRender());
                done.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                screen.push_back(ms);
            }
            std::sort(screen.begin(), screen.end());
            std::sort(done.begin(), done.end());
            std::printf("knob edit -> screen, %4dx%-4d viewer, ACES on the GPU, %-13s: %.1f ms on screen, %.1f ms to rendered() (medians)\n", w, h,
                        first ? "texture first" : "read back", screen[screen.size() / 2], done[done.size() / 2]);
        }
    }
}

TEST_CASE("Viewer: playback of a feedback node, the timeline's cached marks", "[!benchmark][app][viewer]") {
    // A feedback node's key at frame f hashes its chain back to the start, and the window asks for
    // the cached marks of the whole range after every frame shown: they cost O(range^2) hashes
    // (120 frames, 3 inputs read at +-32 frames: 150 ms per frame shown) before the viewer kept the
    // keys between edits. 1080p plate through 3 small sprites and a trail, 1403x501 viewer.
    tc::app::MainWindow w;
    w.resize(1900, 1050);
    w.show();
    tc::graph::Graph& g = w.graph();
    auto& trail = g.create<tc::nodes::Expression>();
    trail.setFormat(tc::core::Box2i{0, 0, 1920, 1080});
    REQUIRE(trail.setSource("optional input sprites[] frames 32;\nfeedback prev start 1;\n"
                            "vec4 s = vec4(0.0);\n"
                            "for (int i = 0; i < sprites.length; ++i) s += sprites[i](x % 128, y % 128, frame + i * 8 - 8);\n"
                            "out = s * 0.2 + prev(x, y, frame - 1) * 0.8;").empty());
    for (int i = 0; i < 3; ++i) {
        auto& sprite = g.create<tc::nodes::Expression>();
        sprite.setFormat(tc::core::Box2i{0, 0, 128, 128});
        REQUIRE(sprite.setSource("out = vec4(float((x + frame) % 128) / 128.0, float(y) / 128.0, 0.5, 1.0);").empty());
        REQUIRE(g.connect(trail, trail.inputIndex("sprites[" + std::to_string(i) + "]"), &sprite));
    }
    w.timeline()->setRange(1, 120);
    tc::app::ViewerWidget& viewer = *w.viewer()->viewer();
    viewer.setPrefetchEnabled(false);
    viewer.setNode(&trail);
    REQUIRE(viewer.waitForRender());
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<double> ms;
        for (int f = 1; f <= 40; ++f) {
            const auto t0 = std::chrono::steady_clock::now();
            viewer.setFrame(f);
            REQUIRE(viewer.waitForRender());
            QCoreApplication::processEvents();  // the window's marks update after the image shows
            ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        std::sort(ms.begin(), ms.end());
        std::printf("feedback playback %s: median %.2f ms per frame, max %.2f\n", pass == 0 ? "first pass (renders)" : "from the display cache",
                    ms[ms.size() / 2], ms.back());
    }
}
