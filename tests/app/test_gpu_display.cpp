// The viewer's GPU display (OCIO's shader on an OpenGL context of its own) against OCIO's CPU
// processor. Skipped where there is no OpenGL (no display, TC_NO_GPU).
#include <catch2/catch_test_macros.hpp>

#include <QImage>

#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

#include "tc/app/gpu_display.h"
#include "tc/color/color.h"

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
