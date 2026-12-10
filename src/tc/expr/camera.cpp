#include "tc/expr/camera.h"
#include "tc/expr/own_math.h"

#include <cmath>
#include <iterator>
#include <stdexcept>

namespace tc::expr {

std::optional<RotOrder> parseRotOrder(std::string_view name) {
    for (std::size_t i = 0; i < std::size(kRotOrderNames); ++i)
        if (kRotOrderNames[i] == name) return static_cast<RotOrder>(i);
    return std::nullopt;
}

namespace {

using M3 = std::array<double, 9>;

// As the interpreter's (and the JIT's) mat3 product: each element summed left to right.
M3 mul(const M3& a, const M3& b) {
    M3 d{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) d[r * 3 + c] = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
    return d;
}

}  // namespace

std::array<double, 9> rotationMatrix(const double degrees[3], RotOrder order) {
    const double rx = degrees[0] * kDegToRad, ry = degrees[1] * kDegToRad, rz = degrees[2] * kDegToRad;
    const double cx = ownCosD(rx), sx = ownSinD(rx);  // own math: rotation() in scripts gives the same bits
    const double cy = ownCosD(ry), sy = ownSinD(ry);
    const double cz = ownCosD(rz), sz = ownSinD(rz);
    const M3 m[3] = {
        {1.0, 0.0, 0.0, 0.0, cx, -sx, 0.0, sx, cx},
        {cy, 0.0, sy, 0.0, 1.0, 0.0, -sy, 0.0, cy},
        {cz, -sz, 0.0, sz, cz, 0.0, 0.0, 0.0, 1.0},
    };
    const std::string_view name = kRotOrderNames[static_cast<int>(order)];
    const M3& first = m[name[0] - 'x'];
    const M3& second = m[name[1] - 'x'];
    const M3& third = m[name[2] - 'x'];
    return mul(mul(third, second), first);
}

RotOrder rotOrderOf(double v) {
    if (!(v == v)) return RotOrder::XYZ;
    const double r = std::round(v);
    return static_cast<RotOrder>(r < 0.0 ? 0 : r > 5.0 ? 5 : static_cast<int>(r));
}

CameraUniforms cameraUniforms(std::span<const double> knob) {
    if (knob.size() != static_cast<std::size_t>(kCameraComponents)) throw std::invalid_argument("cameraUniforms: wrong number of values");
    CameraUniforms u;
    const double deg[3] = {knob[kCamRx], knob[kCamRy], knob[kCamRz]};
    u.rotation = rotationMatrix(deg, rotOrderOf(knob[kCamOrder]));
    u.position = {knob[kCamTx], knob[kCamTy], knob[kCamTz]};
    u.focal = knob[kCamFocal];
    u.haperture = knob[kCamHaperture];
    return u;
}

}  // namespace tc::expr
