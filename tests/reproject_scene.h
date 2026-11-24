// C++ port of bench/ (reprojection cleanup) running inside the engine.
//
// - SceneRender: source node, port of bench/gen/generate.py. Static scene (floor, wall, spheres),
//   view-independent Lambert shading, so a world point has the same RGB in every frame.
// - reprojectCleanup(): bench/cpp/native.cpp's kernel, reading all frames through TileView.
//   This is the hand-written baseline the Expression node / DSL will be measured against.
//
// Differences from bench/: y points up (engine convention), so the vertical pixel <-> sensor
// mapping is flipped; results equal bench/ outputs with the rows flipped.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <span>
#include <thread>
#include <vector>

#include "tc/graph/node.h"
#include "tc/image/tile.h"
#include "tc/render/evaluator.h"

namespace tc_test::reproject {

using tc::core::Box2i;
using tc::graph::RenderContext;

inline constexpr double kPi = 3.14159265358979323846;

struct Camera {
    double focal = 0, sensorW = 0, sensorH = 0;
    std::array<double, 3> pos{}, rotDeg{};  // rotation order xzy: R_cam_to_world = Ry * Rz * Rx
    std::array<double, 9> R{};              // row-major, camera -> world
};

// Port of camera_for_frame(): a gentle move over +-10 frames around `center`.
inline Camera cameraForFrame(int f, int center) {
    const double t = (f - center) / 10.0;
    Camera c;
    c.focal = 35.0;
    c.sensorW = 36.0;
    c.sensorH = 20.25;
    c.pos = {80.0 * t, 160.0 + 15.0 * t * t, 600.0 - 40.0 * t};
    c.rotDeg = {-8.0 + 2.0 * t, -6.0 * t, 1.5 * t};
    const double d2r = kPi / 180.0;
    const double cx = std::cos(c.rotDeg[0] * d2r), sx = std::sin(c.rotDeg[0] * d2r);
    const double cy = std::cos(c.rotDeg[1] * d2r), sy = std::sin(c.rotDeg[1] * d2r);
    const double cz = std::cos(c.rotDeg[2] * d2r), sz = std::sin(c.rotDeg[2] * d2r);
    c.R = {cy * cz, -cy * sz * cx + sy * sx, cy * sz * sx + sy * cx,
           sz,      cz * cx,                 -cz * sx,
           -sy * cz, sy * sz * cx + cy * sx, -sy * sz * sx + cy * cx};
    return c;
}

class SceneRender final : public tc::graph::Node {
public:
    SceneRender(int width, int height, int centerFrame) : Node(0), w_(width), h_(height), center_(centerFrame) {}

    std::string_view typeName() const override { return "test.ReprojectScene"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return {0, 0, w_, h_}; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override {
        return {"rgba.red", "rgba.green", "rgba.blue", "depth.Z"};
    }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(w_).add(h_).add(center_); }

    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>,
                    tc::image::ImageBuffer& out) const override {
        const Camera cam = cameraForFrame(static_cast<int>(std::lround(ctx.frame)), center_);
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                float rgb[3], depth;
                shadePixel(cam, x, y, rgb, depth);
                for (int c = 0; c < 3; ++c) out.at(c, x, y) = rgb[c];
                out.at(3, x, y) = depth;
            }
    }

private:
    struct Sphere {
        double c[3], r, base[3];
    };
    static constexpr Sphere kSpheres[] = {
        {{-120.0, 60.0, 50.0}, 60.0, {0.70, 0.12, 0.08}},
        {{60.0, 45.0, -120.0}, 45.0, {0.10, 0.45, 0.15}},
        {{200.0, 90.0, -350.0}, 90.0, {0.12, 0.18, 0.65}},
        {{-30.0, 25.0, 220.0}, 25.0, {0.80, 0.65, 0.10}},
    };
    static constexpr double kWallZ = -900.0;

    // numpy's floor(v) % 2 == 0 (Python modulo, so negative odd numbers are odd).
    static bool evenCell(double v) { return std::fmod(std::floor(v), 2.0) == 0.0; }

    static void shade(const double alb[3], const double n[3], double out[3]) {
        static const double len = std::sqrt(0.4 * 0.4 + 0.8 * 0.8 + 0.35 * 0.35);
        const double lam = std::max(0.0, (n[0] * 0.4 + n[1] * 0.8 + n[2] * 0.35) / len);
        for (int k = 0; k < 3; ++k) out[k] = alb[k] * (0.15 + 0.85 * lam);
    }

    // Port of render(): ray with camera-space z = -1, so the hit distance t is camera-Z depth.
    void shadePixel(const Camera& cam, int x, int y, float rgbOut[3], float& depthOut) const {
        const double X = ((x + 0.5) / w_ - 0.5) * cam.sensorW;
        const double Y = ((y + 0.5) / h_ - 0.5) * cam.sensorH;  // y up
        const double dc[3] = {X / cam.focal, Y / cam.focal, -1.0};
        const auto& R = cam.R;
        const double d[3] = {R[0] * dc[0] + R[1] * dc[1] + R[2] * dc[2],
                             R[3] * dc[0] + R[4] * dc[1] + R[5] * dc[2],
                             R[6] * dc[0] + R[7] * dc[1] + R[8] * dc[2]};
        const auto& p = cam.pos;
        double best = std::numeric_limits<double>::infinity();
        double rgb[3] = {0.35, 0.5, 0.8};  // sky

        {  // floor y = 0, 50 cm checkerboard
            const double t = -p[1] / d[1];
            if (t > 0 && t < best) {
                const double P[3] = {p[0] + d[0] * t, p[1] + d[1] * t, p[2] + d[2] * t};
                const bool chk = evenCell(std::floor(P[0] / 50) + std::floor(P[2] / 50));
                const double a1[3] = {0.55, 0.55, 0.5}, a2[3] = {0.12, 0.12, 0.14}, n[3] = {0, 1, 0};
                shade(chk ? a1 : a2, n, rgb);
                best = t;
            }
        }
        {  // back wall z = kWallZ, stripes
            const double t = (kWallZ - p[2]) / d[2];
            if (t > 0 && t < best) {
                const double P[3] = {p[0] + d[0] * t, p[1] + d[1] * t, p[2] + d[2] * t};
                const bool stripe = evenCell(P[0] / 40) != evenCell(P[1] / 120);
                const double a1[3] = {0.6, 0.35, 0.2}, a2[3] = {0.25, 0.2, 0.18}, n[3] = {0, 0, 1};
                shade(stripe ? a1 : a2, n, rgb);
                best = t;
            }
        }
        for (const Sphere& s : kSpheres) {  // spheres with longitude bands
            const double oc[3] = {p[0] - s.c[0], p[1] - s.c[1], p[2] - s.c[2]};
            const double a = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            const double bq = 2 * (d[0] * oc[0] + d[1] * oc[1] + d[2] * oc[2]);
            const double cq = oc[0] * oc[0] + oc[1] * oc[1] + oc[2] * oc[2] - s.r * s.r;
            const double disc = bq * bq - 4 * a * cq;
            if (!(disc > 0)) continue;
            const double t = (-bq - std::sqrt(disc)) / (2 * a);
            if (!(t > 0 && t < best)) continue;
            const double n[3] = {(p[0] + d[0] * t - s.c[0]) / s.r, (p[1] + d[1] * t - s.c[1]) / s.r,
                                 (p[2] + d[2] * t - s.c[2]) / s.r};
            const bool band = evenCell(std::atan2(n[2], n[0]) / (kPi / 8));
            const double dark[3] = {s.base[0] * 0.35, s.base[1] * 0.35, s.base[2] * 0.35};
            shade(band ? s.base : dark, n, rgb);
            best = t;
        }
        for (int k = 0; k < 3; ++k) rgbOut[k] = static_cast<float>(rgb[k]);
        depthOut = static_cast<float>(best);
    }

    int w_, h_, center_;
};

// The kernel's inputs: one view per frame in [frame - offset, frame + offset], plus the cameras.
// Borrows the views (from Frames below, or from ViewNode::renderTileViews).
struct Inputs {
    int frame = 0, offset = 0, first = 0;
    std::span<const tc::image::TileView> views;  // index f - first
    std::vector<Camera> cams;
    const tc::image::TileView& view(int f) const { return views[std::size_t(f - first)]; }
    const Camera& cam(int f) const { return cams[std::size_t(f - first)]; }
};

inline Inputs makeInputs(std::span<const tc::image::TileView> views, int frame, int offset, int center) {
    Inputs in;
    in.frame = frame;
    in.offset = offset;
    in.first = frame - offset;
    in.views = views;
    for (int f = frame - offset; f <= frame + offset; ++f) in.cams.push_back(cameraForFrame(f, center));
    return in;
}

// Views acquired by hand from the evaluator (the benchmark's direct-kernel path).
// Move-only: in.views points into views (a moved vector keeps its buffer, a copy would not).
struct Frames {
    std::vector<tc::image::TileView> views;
    Inputs in;
    Frames() = default;
    Frames(Frames&&) = default;
    Frames& operator=(Frames&&) = default;
    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;
};

inline Frames acquire(tc::render::Evaluator& ev, const SceneRender& scene, int frame, int offset, int center) {
    Frames fr;
    for (int f = frame - offset; f <= frame + offset; ++f) {
        const RenderContext ctx{double(f)};
        fr.views.push_back(ev.view(&scene, ctx, scene.getRegionOfDefinition(ctx)));
    }
    fr.in = makeInputs(fr.views, frame, offset, center);
    return fr;
}

// Port of bench/cpp/native.cpp run<HOIST>() for the pixels of `box`, writing RGBA into out.
//   HOIST = false: rotations as sin/cos per pixel and frame, literally as the user expression
//   HOIST = true : per-frame rotation matrix (what uniform hoisting in the DSL should produce)
template <bool HOIST>
void reprojectBox(const Inputs& in, int W, int H, const Box2i& box, tc::image::ImageBuffer& out) {
    const auto& V = in.view(in.frame);
    const Camera& C = in.cam(in.frame);
    const double d2r = kPi / 180.0;
    for (int y = box.y1; y < box.y2; ++y) {
        for (int x = box.x1; x < box.x2; ++x) {
            for (int c = 0; c < 4; ++c) out.at(c, x, y) = 0.f;
            const double d = V.atClamped(3, x, y);
            if (!(d > 0 && d < 1e30)) continue;
            double vx = ((x + 0.5) / W - 0.5) * C.sensorW / C.focal * d;
            double vy = ((y + 0.5) / H - 0.5) * C.sensorH / C.focal * d;  // y up
            double vz = -d, wx, wy, wz;
            if constexpr (HOIST) {
                const auto& M = C.R;
                wx = M[0] * vx + M[1] * vy + M[2] * vz + C.pos[0];
                wy = M[3] * vx + M[4] * vy + M[5] * vz + C.pos[1];
                wz = M[6] * vx + M[7] * vy + M[8] * vz + C.pos[2];
            } else {
                double co, si, t;
                co = std::cos(C.rotDeg[0] * d2r); si = std::sin(C.rotDeg[0] * d2r);
                t = co * vy - si * vz; vz = si * vy + co * vz; vy = t;
                co = std::cos(C.rotDeg[2] * d2r); si = std::sin(C.rotDeg[2] * d2r);
                t = co * vx - si * vy; vy = si * vx + co * vy; vx = t;
                co = std::cos(C.rotDeg[1] * d2r); si = std::sin(C.rotDeg[1] * d2r);
                t = co * vx + si * vz; vz = -si * vx + co * vz; vx = t;
                wx = vx + C.pos[0]; wy = vy + C.pos[1]; wz = vz + C.pos[2];
            }
            double sr = 0, sg = 0, sb = 0;
            int n = 0;
            for (int f = in.frame - in.offset; f <= in.frame + in.offset; ++f) {
                if (f == in.frame) continue;
                const Camera& F = in.cam(f);
                double qx = wx - F.pos[0], qy = wy - F.pos[1], qz = wz - F.pos[2];
                if constexpr (HOIST) {  // R^T * q
                    const auto& M = F.R;
                    const double ax = M[0] * qx + M[3] * qy + M[6] * qz;
                    const double ay = M[1] * qx + M[4] * qy + M[7] * qz;
                    const double az = M[2] * qx + M[5] * qy + M[8] * qz;
                    qx = ax; qy = ay; qz = az;
                } else {
                    double co, si, t;
                    co = std::cos(F.rotDeg[1] * d2r); si = std::sin(F.rotDeg[1] * d2r);
                    t = co * qx - si * qz; qz = si * qx + co * qz; qx = t;
                    co = std::cos(F.rotDeg[2] * d2r); si = std::sin(F.rotDeg[2] * d2r);
                    t = co * qx + si * qy; qy = -si * qx + co * qy; qx = t;
                    co = std::cos(F.rotDeg[0] * d2r); si = std::sin(F.rotDeg[0] * d2r);
                    t = co * qy + si * qz; qz = -si * qy + co * qz; qy = t;
                }
                if (qz >= 0) continue;
                const double z = -qz;
                const double px = ((qx * F.focal / z) / F.sensorW + 0.5) * W - 0.5;
                const double py = ((qy * F.focal / z) / F.sensorH + 0.5) * H - 0.5;  // y up
                if (px < 0 || py < 0 || px > W - 1 || py > H - 1) continue;
                const auto& S = in.view(f);
                const double dn = S.atClamped(3, int(std::floor(px + 0.5)), int(std::floor(py + 0.5)));
                if (std::fabs(dn - z) > 0.01 * z) continue;
                const int x0 = int(std::floor(px)), y0 = int(std::floor(py));
                const int x1 = std::min(x0 + 1, W - 1), y1 = std::min(y0 + 1, H - 1);
                const double fx = px - x0, fy = py - y0;
                const double w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
                const auto p00 = S.pixel(x0, y0), p10 = S.pixel(x1, y0), p01 = S.pixel(x0, y1), p11 = S.pixel(x1, y1);
                sr += w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0];
                sg += w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1];
                sb += w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2];
                ++n;
            }
            if (n > 0) {
                out.at(0, x, y) = float(sr / n);
                out.at(1, x, y) = float(sg / n);
                out.at(2, x, y) = float(sb / n);
            }
            out.at(3, x, y) = float(double(n) / (2 * in.offset));
        }
    }
}

// Rows per work item. Whole 256x256 tiles are too coarse for heavy kernels: 1280x720 is only 15
// tiles, so 12 threads sit idle at the end (hoisted, 12 threads: 171 ms with tiles, 142 ms with strips).
inline constexpr int kStripRows = 16;

// Whole frame, split into engine tiles and each tile into kStripRows-row strips, handed out
// dynamically to `threads` workers (stand-in for the TBB tile scheduler, which doesn't exist yet).
template <bool HOIST>
void reprojectCleanup(const Inputs& in, int W, int H, int threads, tc::image::ImageBuffer& out) {
    std::vector<Box2i> strips;
    tc::image::forEachTile(Box2i{0, 0, W, H}, [&](tc::image::TileCoord t) {
        const Box2i b = tc::image::tileBox(t).intersect({0, 0, W, H});
        for (int y = b.y1; y < b.y2; y += kStripRows) strips.push_back({b.x1, y, b.x2, std::min(y + kStripRows, b.y2)});
    });
    std::atomic<std::size_t> next{0};
    auto work = [&] {
        for (std::size_t i; (i = next.fetch_add(1)) < strips.size();) reprojectBox<HOIST>(in, W, H, strips[i], out);
    };
    if (threads <= 1) return work();
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i) pool.emplace_back(work);
    for (auto& t : pool) t.join();
}

// The cleanup as a graph node: a ViewNode reading input 0 at 2 * offset + 1 frames. This is the
// shape the Expression node will have (the DSL compiles the kernel; the plumbing is the same).
class ReprojectCleanup final : public tc::graph::ViewNode {
public:
    ReprojectCleanup(int offset, int centerFrame) : ViewNode(1), offset_(offset), center_(centerFrame) {}

    std::string_view typeName() const override { return "test.ReprojectCleanup"; }
    Box2i getRegionOfDefinition(const RenderContext& ctx) const override {
        return input(0) ? input(0)->getRegionOfDefinition(ctx) : Box2i{};
    }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(offset_).add(center_).add(generation_); }

    std::optional<tc::graph::FramesNeeded> getFramesNeeded(const RenderContext& ctx) const override {
        std::vector<double> frames;
        for (int f = -offset_; f <= offset_; ++f) frames.push_back(ctx.frame + f);
        return tc::graph::FramesNeeded{frames};
    }
    // Reads land wherever the cameras project them: no bound, so ask for the whole input.
    std::vector<Box2i> getRegionsOfInterest(const RenderContext& ctx, const Box2i&) const override {
        return {getRegionOfDefinition(ctx)};
    }

    void renderTileViews(const RenderContext& ctx, std::span<const tc::image::TileView> inputs,
                         tc::image::ImageBuffer& out, const Box2i& region) const override {
        const Box2i rod = getRegionOfDefinition(ctx);
        const Inputs in = makeInputs(inputs, static_cast<int>(std::lround(ctx.frame)), offset_, center_);
        reprojectBox<true>(in, rod.width(), rod.height(), region, out);
    }

    // Benchmark helper: a new key without changing the result, so output tiles re-render while
    // the (expensive) scene tiles stay cached.
    void bumpGeneration() { ++generation_; }

private:
    int offset_, center_;
    int generation_ = 0;
};

}  // namespace tc_test::reproject
