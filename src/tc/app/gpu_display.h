#pragma once

#include <QImage>
#include <QString>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>

#include "tc/color/color.h"

namespace tc::app {

// A texture made by GpuDisplay::upload, in the OpenGL contexts' share group (the viewer's canvas
// draws it). Deleted on the GPU thread when the last reference goes.
struct GpuTexture {
    unsigned id = 0;  // GLuint
    int width = 0, height = 0;
    bool swapped = false;  // stored B G R A, sampled as R G B A (convertToTexture's)
};
using GpuTextureRef = std::shared_ptr<const GpuTexture>;

// The viewer's display transform on the GPU (2026-12-08): OCIO's shader for the transform, then
// gamma and 8 bits through the viewer's 4097-entry lut, on an OpenGL context owned by a thread of
// its own (callers on any thread block until their image is back; the GPU is one, so conversions
// run one at a time). Exact in OCIO's sense (its GPU path, float32), and fast at any size.
// Needs OpenGL 4.0 (GLSL 4.0, OCIO's shader language here). Without it (no display, an old
// driver, TC_NO_GPU set in the environment), instance() is null and the viewer converts on the
// CPU as before. The viewer uses it for views where it beats OCIO's exact CPU processor (timed
// when the view is chosen): 1080p ACES 1.0 SDR 9.4 ms vs 48 exact on the CPU and 11.7 through the
// baked LUT, within an 8-bit step of the CPU's values (0.04% of values one step off).
class GpuDisplay {
public:
    // Before the QApplication exists (main): every OpenGL context shares textures
    // (Qt::AA_ShareOpenGLContexts) and uses OpenGL 4.1 core without waiting for vsync.
    static void prepareApplication();

    // The one instance; the first call must come from the GUI thread (it makes the offscreen
    // surface). Null when OpenGL can't be used. The first call on another thread returns null.
    static GpuDisplay* instance();
    // Turns the GPU path off for this process (tests, A/B benchmarks): instance() is null after.
    static void setEnabled(bool on);
    static bool enabled();
    // Why instance() is null ("no OpenGL context", "TC_NO_GPU is set", ...); empty when it isn't.
    static QString unavailableReason();

    // r, g, b: w * h scene-linear values each (exposure applied), the top row first. Writes
    // `image` (Format_RGB32, w x h): lut[floor(v * 4096)] of each channel of transform(rgb)
    // (v <= 0 or NaN: lut[0]; v >= 1: lut[4096]). False (image untouched) when the transform has
    // no GPU shader, the image is larger than the GPU's textures, or OpenGL failed: convert on
    // the CPU then.
    // `parallel(n, body)` (optional) runs body(i) for i < n on other threads: the result is
    // copied into the new image in bands with it.
    using ParallelFor = std::function<void(int n, const std::function<void(int)>& body)>;
    bool convert(const color::Processor& transform, const float* r, const float* g, const float* b, int w, int h,
                 const std::array<std::uint8_t, 4097>& lut, QImage& image, const ParallelFor& parallel = {});
    // The same with the planes written by fill(R, G, B) (w * h floats each, top row first) into
    // the GPU's upload buffer: no copy of the caller's own. fill runs on the GPU thread (it may
    // use other threads; the memory is write-combined: write it, don't read it).
    using Fill = std::function<void(float* R, float* G, float* B)>;
    bool convert(const color::Processor& transform, int w, int h, const Fill& fill, const std::array<std::uint8_t, 4097>& lut,
                 QImage& image, const ParallelFor& parallel = {});
    // image (RGB32) as a texture of the share group, uploaded on the GPU thread (the caller waits:
    // render jobs call it, so the UI thread doesn't upload: ~2.4 ms for 1080p). Null when there
    // is no share group (prepareApplication wasn't called) or OpenGL failed.
    GpuTextureRef upload(const QImage& image);
    // The conversion into a new texture of the share group, nothing read back (2026-12-08: the
    // viewer's canvas shows it at once, the image is read back after with download()). Null when
    // convert() would fail or there is no share group.
    GpuTextureRef convertToTexture(const color::Processor& transform, int w, int h, const Fill& fill,
                                   const std::array<std::uint8_t, 4097>& lut);
    // A texture of this display (convertToTexture's or upload's) back as an RGB32 image.
    bool download(const GpuTexture& texture, QImage& image, const ParallelFor& parallel = {});
    // "AMD RENOIR ..., OpenGL 4.6", for the viewer's tooltip and tests.
    QString renderer() const;
    QString lastError() const;

    ~GpuDisplay();

private:
    GpuDisplay();
    GpuTextureRef makeRef(unsigned id, int w, int h, bool swapped);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace tc::app
