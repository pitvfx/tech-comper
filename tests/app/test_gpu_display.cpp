// The viewer's GPU display (OCIO's shader on an OpenGL context of its own) against OCIO's CPU
// processor. Skipped where there is no OpenGL (no display, TC_NO_GPU).
#include <algorithm>
#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QImage>
#include <QWindow>

#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#include "tc/app/gpu_display.h"
#include "tc/app/viewer_widget.h"
#include "tc/color/color.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

namespace {

// The viewer's lut with gamma 1: [0, 1] in 4096 steps -> 8 bits.
std::array<std::uint8_t, 4097> identityLut() {
    std::array<std::uint8_t, 4097> lut{};
    for (int i = 0; i <= 4096; ++i) lut[std::size_t(i)] = std::uint8_t(std::lround(double(i) / 4096.0 * 255.0));
    return lut;
}

}  // namespace

TEST_CASE("GPU display: OCIO's shader against its CPU processor", "[app][viewer][color][gpu]") {
    auto* gpu = tc::app::GpuDisplay::instance();
    if (!gpu || !tc::color::kOcioAvailable) {
        std::printf("GPU display: none here (%s): the viewer converts on the CPU\n", tc::app::GpuDisplay::unavailableReason().toUtf8().constData());
        SUCCEED("no OpenGL here (or no OCIO)");
        return;
    }
    INFO(gpu->renderer().toStdString());
    std::string error;
    const auto cg = tc::color::Config::load("ocio://default", error);
    REQUIRE(cg);
    const auto lut = identityLut();
    for (const char* view : {"ACES 1.0 - SDR Video", "Un-tone-mapped"}) {
        INFO(view);
        const auto exact = cg->displayProcessor("sRGB - Display", view);
        REQUIRE(exact.gpuShader());
        // Odd sizes (row alignment), image-like colours over 14 stops plus a few negatives.
        const int w = 333, h = 211;
        const std::size_t n = std::size_t(w) * h;
        std::mt19937 rng(11);
        std::uniform_real_distribution<float> stops(-10.0f, 4.0f), spread(-1.5f, 1.5f), s(0.0f, 1.0f);
        std::vector<float> R(n), G(n), B(n);
        for (std::size_t i = 0; i < n; ++i) {
            const float base = std::exp2(stops(rng));
            R[i] = base, G[i] = base * std::exp2(spread(rng)), B[i] = base * std::exp2(spread(rng));
            if (s(rng) < 0.01f) B[i] = -0.005f * s(rng);
        }
        R[0] = std::nanf("");  // NaN: the lut's first entry, as on the CPU
        QImage image;
        REQUIRE(gpu->convert(exact, R.data(), G.data(), B.data(), w, h, lut, image));
        INFO(gpu->lastError().toStdString());
        REQUIRE(image.width() == w);
        REQUIRE(image.height() == h);
        std::vector<float> r = R, g = G, b = B;
        exact.apply(r.data(), g.data(), b.data(), n);
        auto code = [&](float v) {
            const float q = v * 4096.0f;
            return int(lut[!(q > 0.0f) ? 0 : q >= 4096.0f ? 4096 : std::size_t(q)]);
        };
        int worst = 0, off = 0;
        for (int y = 0; y < h; ++y) {
            const auto* line = reinterpret_cast<const std::uint32_t*>(image.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                const std::size_t i = std::size_t(y) * w + x;
                const std::uint32_t p = line[x];
                const int got[3] = {int((p >> 16) & 255), int((p >> 8) & 255), int(p & 255)};
                const int want[3] = {code(r[i]), code(g[i]), code(b[i])};
                for (int k = 0; k < 3; ++k) {
                    const int d = std::abs(got[k] - want[k]);
                    worst = std::max(worst, d);
                    off += d > 0;
                }
            }
        }
        const double share = off / (3.0 * double(n));
        std::printf("GPU display, %s: %.3f%% of values off by >= 1 step, worst %d (%s)\n", view, share * 100, worst,
                    gpu->renderer().toUtf8().constData());
        CHECK(share < 0.01);
        CHECK(worst <= 2);
    }
}

TEST_CASE("Viewer's OpenGL canvas: a shown viewer paints through OpenGL, the same pixels as the raster paint", "[app][viewer][gpu]") {
    if (!tc::app::GpuDisplay::instance()) {
        SUCCEED("no OpenGL here: the viewer paints itself");
        return;
    }
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 160, 90});
    REQUIRE(e.setSource("out = vec4(float(x % 7) / 7.0, float(y % 5) / 5.0, float((x + y) % 3) / 3.0, 1.0);").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    tc::app::ViewerWidget v(ev);
    v.resize(320, 200);
    v.show();
    for (int k = 0; k < 400 && !(v.windowHandle() && v.windowHandle()->isExposed()); ++k)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    REQUIRE(v.hasGlCanvas());
    v.setNode(&e);
    REQUIRE(v.waitForRender());
    // A redraw renders the canvas (once per event-loop turn).
    const int before = v.canvasPaints();
    v.redraw();
    v.redraw();
    QCoreApplication::processEvents();
    CHECK(v.canvasPaints() == before + 1);
    for (double zoom : {1.0, 3.0, 0.5}) {
        INFO("zoom " << zoom);
        v.setView(zoom, QPointF(80, 45));
        QCoreApplication::processEvents();
        REQUIRE(v.waitForRender());
        const int drawsBefore = v.textureDraws();
        const QImage gl = v.canvasGrab().convertToFormat(QImage::Format_RGB32);
        CHECK(v.textureDraws() > drawsBefore);  // the render job's texture, not an upload here
        const QImage raster = v.grab().toImage().convertToFormat(QImage::Format_RGB32);
        REQUIRE(gl.size() == raster.size());
        // Pixel for pixel, but for the dashed RoD outline and the edges of magnified blocks
        // (where the two engines may round a block boundary differently).
        int same = 0;
        for (int y = 0; y < gl.height(); ++y)
            for (int x = 0; x < gl.width(); ++x) same += gl.pixel(x, y) == raster.pixel(x, y);
        const double share = double(same) / (gl.width() * gl.height());
        INFO("same " << share * 100 << "%");
        std::printf("canvas vs raster, zoom %.1f: %.2f%% of pixels the same\n", zoom, share * 100);
        CHECK(share > 0.97);
    }
    // Compare modes: B drawn from its own job's texture, clipped by the wipe; Difference draws
    // the images with Qt (its composition mode).
    auto& b = g.create<tc::nodes::Expression>();
    b.setFormat(tc::core::Box2i{0, 0, 160, 90});
    REQUIRE(b.setSource("out = vec4(0.2, float(x % 4) / 4.0, 0.7, 1.0);").empty());
    v.setView(2.0, QPointF(80, 45));
    v.setCompareNode(&b);
    using Compare = tc::app::ViewerWidget::Compare;
    for (Compare mode : {Compare::Wipe, Compare::WipeHorizontal, Compare::SideBySide, Compare::Difference}) {
        INFO("compare mode " << int(mode));
        v.setCompare(mode);
        QCoreApplication::processEvents();
        REQUIRE(v.waitForRender());
        REQUIRE(v.compareViewer()->waitForRender());
        const QImage gl = v.canvasGrab().convertToFormat(QImage::Format_RGB32);
        const QImage raster = v.grab().toImage().convertToFormat(QImage::Format_RGB32);
        int same = 0;
        for (int y = 0; y < gl.height(); ++y)
            for (int x = 0; x < gl.width(); ++x) same += gl.pixel(x, y) == raster.pixel(x, y);
        const double share = double(same) / (gl.width() * gl.height());
        std::printf("canvas vs raster, compare mode %d: %.2f%% of pixels the same\n", int(mode), share * 100);
        CHECK(share > 0.97);
    }
}

TEST_CASE("Viewer's OpenGL canvas: a GPU display shows its texture first, the image follows", "[app][viewer][gpu][color]") {
    if (!tc::app::GpuDisplay::instance() || !tc::color::kOcioAvailable) {
        SUCCEED("no OpenGL here (or no OCIO)");
        return;
    }
    std::string error;
    const auto cg = tc::color::Config::load("ocio://default", error);
    REQUIRE(cg);
    tc::color::Config::setCurrent(cg);
    struct Restore {
        ~Restore() { tc::color::Config::setCurrent(tc::color::Config::builtinSrgb()); }
    } restore;
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 160, 90});
    // Red and blue differ everywhere (a swap would show).
    REQUIRE(e.setSource("param float gain = 1.0; out = vec4(float(x) / 160.0, 0.3, float(y) / 300.0, 1.0) * gain;").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    tc::app::ViewerWidget v(ev);
    v.resize(320, 200);
    v.show();
    for (int k = 0; k < 400 && !(v.windowHandle() && v.windowHandle()->isExposed()); ++k)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    REQUIRE(v.hasGlCanvas());
    REQUIRE(v.setDisplayView("sRGB - Display", "ACES 1.0 - SDR Video"));
    if (!v.displayOnGpu()) {
        SUCCEED("the CPU was faster for this view here: no GPU texture");
        return;
    }
    v.setNode(&e);
    REQUIRE(v.waitForRender());
    for (double gain : {1.0, 0.5}) {
        INFO("gain " << gain);
        e.setParam("gain", std::vector<double>{gain});
        v.refresh();
        REQUIRE(v.waitForRender());  // rendered(): the image is in too
        const int drawsBefore = v.textureDraws();
        const QImage gl = v.canvasGrab().convertToFormat(QImage::Format_RGB32);
        CHECK(v.textureDraws() > drawsBefore);
        const QImage raster = v.grab().toImage().convertToFormat(QImage::Format_RGB32);  // the read-back image
        REQUIRE(gl.size() == raster.size());
        // Magnified blocks: the two engines may round a block's edge a pixel apart, so a pixel
        // matches when the raster paint has its colour within a pixel of it.
        int same = 0;
        for (int y = 0; y < gl.height(); ++y)
            for (int x = 0; x < gl.width(); ++x) {
                bool found = false;
                for (int dy = -1; dy <= 1 && !found; ++dy)
                    for (int dx = -1; dx <= 1 && !found; ++dx) {
                        const int xx = std::clamp(x + dx, 0, gl.width() - 1), yy = std::clamp(y + dy, 0, gl.height() - 1);
                        found = gl.pixel(x, y) == raster.pixel(xx, yy);
                    }
                same += found;
            }
        const double share = double(same) / (gl.width() * gl.height());
        std::printf("texture first vs its read-back image, gain %.1f: %.2f%% of pixels the same (within a pixel)\n", gain, share * 100);
        CHECK(share > 0.99);
        const QRgb p = v.displayed(100, 45);
        CHECK(qRed(p) != qBlue(p));
        CHECK(qRed(p) > 0);
    }
    // In the display cache: showing the first gain again needs no render.
    e.setParam("gain", std::vector<double>{1.0});
    v.refresh();
    REQUIRE(v.waitForRender());
    CHECK(v.fromCache());
}
