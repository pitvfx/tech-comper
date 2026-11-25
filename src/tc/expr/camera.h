#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "tc/expr/types.h"

// Cameras in the DSL (`param camera cam;`, project, unproject, rotation): the conventions and the
// math the node and the language share.
//
// A camera is Nuke's: translate, rotate (degrees, about the camera's own pivot at translate) in a
// rotation order, focal length and horizontal aperture (mm). It looks down its -Z axis, y up.
// R (camera -> world) is the product of the three axis rotations in the order's sequence: order
// `zxy` rotates about Z first, then X, then Y, so R = Ry * Rx * Rz (as Nuke and Maya name orders).
// A world point P is q = transpose(R) * (P - translate) in camera space, in front when q.z < 0,
// at depth z = -q.z (distance along the view axis, not 1/z).
//
// Projection fits the aperture to the image width, with square pixels (Nuke's default, horizontal
// film fit; the vertical aperture doesn't matter): k = focal * width / haperture pixels per unit
// at depth 1, px = q.x * k / z + width / 2, py = q.y * k / z + height / 2, in the language's pixel
// coordinates (centres at i + 0.5, y up), so plate(p.x, p.y) reads the point.
namespace tc::expr {

enum class RotOrder : int { XYZ, XZY, YXZ, YZX, ZXY, ZYX };
inline constexpr std::string_view kRotOrderNames[] = {"xyz", "xzy", "yxz", "yzx", "zxy", "zyx"};
inline constexpr RotOrder kDefaultRotOrder = RotOrder::ZXY;
std::optional<RotOrder> parseRotOrder(std::string_view name);

// The camera knob's components, in this order (a .chan row's columns: tx ty tz rx ry rz, then
// focal; Nuke's export order).
enum CameraComponent : int { kCamTx, kCamTy, kCamTz, kCamRx, kCamRy, kCamRz, kCamFocal, kCamHaperture, kCamOrder, kCameraComponents };
inline constexpr std::array<double, kCameraComponents> kCameraDefaults = {0, 0, 0, 0, 0, 0, 50.0, 24.576, double(kDefaultRotOrder)};

// What a script sees of a camera (cam.rotation, cam.position, ...): the uniforms compile()
// declares for it, named "<cam>.<member>", in this order.
inline constexpr std::string_view kCameraMembers[] = {"rotation", "position", "focal", "haperture"};
inline std::string cameraMemberName(std::string_view camera, std::size_t member) {
    return std::string(camera) + "." + std::string(kCameraMembers[member]);
}
inline Type cameraMemberType(std::size_t member) {
    return member == 0 ? Type::mat3(Scalar::Double) : member == 1 ? Type::vec(Scalar::Double, 3) : Type::doubleType();
}

inline constexpr double kDegToRad = 0.017453292519943295;  // pi / 180

// R (row-major, camera -> world) from angles in degrees, in exactly the operations the language's
// rotation(angles, order) performs on doubles, so the two agree bit for bit: radians = deg * pi/180,
// per axis cos and sin (libm), the axis matrices, then (third * second) * first.
std::array<double, 9> rotationMatrix(const double degrees[3], RotOrder order);

// The rounded order component (clamped to the six orders; NaN gives xyz).
RotOrder rotOrderOf(double v);

// A camera knob's values (kCameraComponents numbers) -> the uniforms a script reads.
struct CameraUniforms {
    std::array<double, 9> rotation;
    std::array<double, 3> position;
    double focal, haperture;
};
CameraUniforms cameraUniforms(std::span<const double> knob);

}  // namespace tc::expr
