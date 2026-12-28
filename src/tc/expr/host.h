#pragma once

#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "tc/expr/types.h"

namespace tc::expr {

// A read-only value the host (the Script node) passes to every pixel: a knob, a camera
// parameter. arrayLength 0 = a single value; N > 0 = an array indexed as name[i] (the index
// clamps to [0, N-1]).
struct UniformDecl {
    std::string name;
    Type type;
    int arrayLength = 0;
    // Declared by the script (`param float gain = 1.0;`) rather than by the host. compile() appends
    // the script's params after the host's uniforms; the backends treat both the same.
    bool param = false;
};

// Gather: the kernel runs per output pixel and sets `out` (or returns its rgba).
// Splat (scatter): the kernel runs per source pixel (input A's RoD) and writes with write().
// compile() picks the kind from the code: a script that calls write() is a scatter.
// Measure: a script's `measure` block (Program::measure): runs per pixel, writes only outputs.
enum class KernelKind { Gather, Splat, Measure };

// What the program can see besides its own variables and the built-ins.
struct HostInterface {
    KernelKind kind = KernelKind::Gather;  // ignored by compile() (set from the code), used after it
    // Image inputs by name, in slot order. compile() appends the script's `input` declarations to
    // these (the Script node declares none itself: its inputs are exactly the script's).
    std::vector<std::string> inputs;
    int numInputs() const { return static_cast<int>(inputs.size()); }
    // The lengths of the script's input arrays (`input plates[];`), by name (missing: 0): compile()
    // puts plates[0] .. plates[n - 1] among the inputs where the array is declared. The Script
    // node sets them from its connections.
    std::map<std::string, int> inputArrayLengths;
    std::vector<UniformDecl> uniforms;
    // Set by compile(): the slot of the script's `feedback` input (always the last), or -1.
    int feedback = -1;
    // The first input `in`, pass-through and out's start values come from: slot 0, unless that is
    // the feedback input (a script whose only input is its feedback is a generator).
    bool hasFirstInput() const { return numInputs() > 0 && feedback != 0; }
};

// Read-only int values every pixel sees.
// format_width / format_height (2026-12-07): the node's format (display window), which cameras
// project onto; width / height are the first input's RoD (or the format without one).
enum class BuiltinVar { X, Y, Frame, Width, Height, FormatWidth, FormatHeight };
inline constexpr std::string_view kBuiltinVarNames[] = {"x", "y", "frame", "width", "height", "format_width", "format_height"};

enum class BuiltinFn {
    Sin, Cos, Tan, Sqrt, Exp, Log, Floor, Ceil, Abs, Fract, Sign,  // componentwise, one argument
    Atan2, Pow, Min, Max, Step, Mod,                               // componentwise, two arguments
    Clamp, Lerp, Mix, Smoothstep,                                  // componentwise, three arguments
    Dot, Cross, Length, Normalize, Transpose,
    Lerp5, Fit,                                                    // componentwise, five arguments
    // Cameras (camera.h): expanded into arithmetic by lowering, so the backends never see them.
    // Project: [R, t, focal, haperture, P] -> dvec3(px, py, depth). Unproject: [R, t, focal,
    // haperture, px, py, depth] -> world dvec3. Rotation: [angles] (Expr::refIndex = RotOrder).
    Project, Unproject, Rotation,
    // connected(input): rewritten by sema into a read of the input's hidden "<name>@connected" uniform.
    Connected,
    // noise.h. Random: 1-4 scalars (any kinds) -> float in [0, 1). Noise: [p (float/double,
    // 1-3 components), seed (int)] -> p's kind. Fbm: [p, octaves (int), seed (int)].
    Random, Noise, Fbm,
    // color_math.h: [value (vec3/vec4, float or double), op (int ColorOp), arg (int: site or
    // standard)] -> value's type. The script's names (rgb_to_hsv, color_transform, ...) map to it.
    ColorCall,
    // inverse(M): mat3 / mat4 (float or double), the adjugate over the determinant (matrix.cpp,
    // the same arithmetic on both backends; a singular matrix gives infinities or NaN).
    Inverse,
    // color_cdl(c, slope, offset, power, saturation): ASC CDL, expanded into arithmetic by
    // lowering (Op::Pow etc.), so the backends never see it.
    Cdl,
    // worley(p[, seed]) (F1: the distance to the nearest feature point) and curl(p[, seed]) (the
    // 2D curl of noise): 2D positions, expanded by lowering into random, noise and arithmetic.
    Worley, Curl,
    // simplex(p[, seed]) (Gustavson's simplex noise, 2D-4D, about [-1, 1]) and
    // simplex_fbm(p, octaves[, seed]) (fbm's octaves over it): expanded by lowering into random
    // and plain arithmetic, branch-free, so the backends never see them. Operands after sema:
    // [p, seed] / [p, octaves, seed].
    Simplex, SimplexFbm,
    // Paths (path.h), operands after sema: [site (int), ...]. PathDraw: [site, pos vec2, width at
    // the start, width at the end (with kStrokeTaper), softness, t0, t1, style (int)] -> float; PathFill: [site, pos, softness] -> float; PathDistance: [site,
    // pos] -> float; PathAt / PathTangent: [site, t, shape (int, -1: all)] -> vec2; PathLength:
    // [site, shape] -> float; PathShapes: [site] -> int (p.shapes). PathFill's operands end with
    // its rule (int: 0 nonzero, 1 even-odd).
    PathDraw, PathFill, PathDistance, PathAt, PathTangent, PathLength, PathShapes,
};
inline constexpr std::string_view kBuiltinFnNames[] = {
    "sin", "cos", "tan", "sqrt", "exp", "log", "floor", "ceil", "abs", "fract", "sign",
    "atan2", "pow", "min", "max", "step", "mod",
    "clamp", "lerp", "mix", "smoothstep",
    "dot", "cross", "length", "normalize", "transpose",
    "lerp", "fit",  // Lerp5: lerp with five arguments (sema picks it by count; lookups find Lerp first)
    "project", "unproject", "rotation",
    "connected",
    "random", "noise", "fbm",
    "@color",  // not a script name: rgb_to_hsv, color_transform, ... (sema)
    "inverse",
    "color_cdl", "worley", "curl", "simplex", "simplex_fbm",
    "draw", "fill", "path_distance", "path_at", "path_tangent", "path_length", "@shapes",
};
static_assert(std::size(kBuiltinFnNames) == static_cast<std::size_t>(BuiltinFn::PathShapes) + 1);

}  // namespace tc::expr
