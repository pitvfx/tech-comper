#pragma once

#include <array>
#include <string>
#include <string_view>

#include "tc/expr/types.h"

namespace tc::expr {

// Circle params (2026-12-11): `param circle c;` is one knob of five numbers, an ellipse in pixels
// (y up, as everything): centre x y, radius w h (the half-axes before the rotation), rotation in
// turns (1 = 360 degrees, counter-clockwise). Scripts read c.center (vec2), c.radius (vec2) and
// c.rotation (float), and the same of c@(f); the viewer shows the circle with handles while the
// node's panel is open. The default: `= circle(vec2(960, 540), vec2(200), 0.0)` (centre, radius,
// optional rotation; a number for a vec2 fills both), else these.
enum CircleComponent : int { kCircleCx, kCircleCy, kCircleRx, kCircleRy, kCircleRotation, kCircleComponents };
inline constexpr std::array<double, kCircleComponents> kCircleDefaults = {960.0, 540.0, 200.0, 200.0, 0.0};

// What a script sees of a circle: the uniforms compile() declares for it, named "<c>.<member>",
// in this order, each the knob's components from kCircleMemberFirst[m] on.
inline constexpr std::string_view kCircleMembers[] = {"center", "radius", "rotation"};
inline constexpr int kCircleMemberFirst[] = {kCircleCx, kCircleRx, kCircleRotation};
inline constexpr int kCircleMemberSize[] = {2, 2, 1};
inline std::string circleMemberName(std::string_view circle, std::size_t member) {
    return std::string(circle) + "." + std::string(kCircleMembers[member]);
}
inline Type circleMemberType(std::size_t member) { return member == 2 ? Type::floatType() : Type::vec(Scalar::Float, 2); }

}  // namespace tc::expr
