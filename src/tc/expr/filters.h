#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

// Reconstruction filters for reading inputs at fractional positions: A(px, py, f, cubic).
//
// Coordinates follow Nuke: pixel (i, j) covers [i, i+1) x [j, j+1), its centre is (i + 0.5, j + 0.5).
// A filter of radius r reads 2r taps per axis. With t = u - 0.5, base = floor(t) and f = t - base,
// the taps are i = base - r + 1 + k (k = 0 .. 2r-1) at signed distance d_k = (k - (r - 1)) - f.
//
// The exact arithmetic below is part of the language: the interpreter and the JIT compute these
// weights with the same operations in the same order, so the backends agree bit for bit.
// Keep jit.cpp's emitFilterWeights() in step with filterWeights().
namespace tc::expr {

enum class Filter : std::uint8_t {
    None,  // exact read at int positions (not a filter)
    Impulse,
    Bilinear,
    Cubic, Keys, Simon, Rifman, Mitchell, Parzen, Notch,  // Mitchell-Netravali (B, C) cubics, radius 2
    Lanczos4, Lanczos6, Sinc4,                             // windowed sinc, normalised
};

inline constexpr std::string_view kFilterNames[] = {"", "impulse", "bilinear", "cubic", "keys", "simon", "rifman",
                                                    "mitchell", "parzen", "notch", "lanczos4", "lanczos6", "sinc4"};

std::optional<Filter> parseFilter(std::string_view name);
inline std::string_view filterName(Filter f) { return kFilterNames[static_cast<int>(f)]; }

// Taps per axis = 2 * radius (impulse: 1).
inline constexpr int filterRadius(Filter f) {
    switch (f) {
    case Filter::None:
    case Filter::Impulse: return 0;
    case Filter::Bilinear: return 1;
    case Filter::Lanczos6: return 3;
    case Filter::Sinc4: return 4;
    default: return 2;
    }
}
inline constexpr int filterTaps(Filter f) { return f == Filter::Impulse || f == Filter::None ? 1 : 2 * filterRadius(f); }
inline constexpr int kMaxFilterTaps = 8;

inline constexpr bool isCubic(Filter f) { return f >= Filter::Cubic && f <= Filter::Notch; }
inline constexpr bool isWindowedSinc(Filter f) { return f >= Filter::Lanczos4 && f <= Filter::Sinc4; }

// Mitchell-Netravali B, C. Nuke's names; cubic = (0, 0), parzen = cubic B-spline.
struct CubicBC {
    double b, c;
};
inline constexpr CubicBC cubicBC(Filter f) {
    switch (f) {
    case Filter::Keys: return {0.0, 0.5};
    case Filter::Simon: return {0.0, 0.75};
    case Filter::Rifman: return {0.0, 1.0};
    case Filter::Mitchell: return {1.0 / 3.0, 1.0 / 3.0};
    case Filter::Parzen: return {1.0, 0.0};
    case Filter::Notch: return {1.5, -0.25};
    default: return {0.0, 0.0};  // cubic
    }
}

// Polynomial coefficients (a3, a2, a1, a0), evaluated as ((a3*x + a2)*x + a1)*x + a0, for the
// inner segment |x| < 1 and the outer segment 1 <= |x| < 2. Computed in double; a float filter
// rounds each coefficient to float once.
struct CubicCoefficients {
    double inner[4], outer[4];
};
inline constexpr CubicCoefficients cubicCoefficients(Filter f) {
    const auto [b, c] = cubicBC(f);
    return {{(12.0 - 9.0 * b - 6.0 * c) / 6.0, (-18.0 + 12.0 * b + 6.0 * c) / 6.0, 0.0, (6.0 - 2.0 * b) / 6.0},
            {(-b - 6.0 * c) / 6.0, (6.0 * b + 30.0 * c) / 6.0, (-12.0 * b - 48.0 * c) / 6.0, (8.0 * b + 24.0 * c) / 6.0}};
}

// Windowed-sinc lobes: lanczos4 a = 2, lanczos6 a = 3, sinc4 a = 4 (Lanczos window; Nuke's exact
// sinc4 window is unverified).
inline constexpr int sincLobes(Filter f) { return filterRadius(f); }

inline constexpr double kPi = 3.14159265358979323846;

// Saturating floor -> int for tap positions, limited to +-2^30 so tap arithmetic can't overflow.
template <class T>
std::int32_t tapIndex(T floored) {
    if (!(floored == floored)) return 0;
    if (floored >= T(1073741824.0)) return 1073741824;
    if (floored <= T(-1073741824.0)) return -1073741824;
    return static_cast<std::int32_t>(floored);
}

// Weights of the taps for position u along one axis; returns the first tap index.
// w receives filterTaps(f) weights. T is float or double.
template <class T>
std::int32_t filterWeights(Filter f, T u, T* w) {
    if (f == Filter::Impulse) {
        w[0] = T(1);
        return tapIndex(std::floor(u));
    }
    const T t = u - T(0.5);
    const T base = std::floor(t);
    const T frac = t - base;
    const int r = filterRadius(f);
    const std::int32_t first = tapIndex(base) - r + 1;
    if (f == Filter::Bilinear) {
        w[0] = T(1) - frac;
        w[1] = frac;
        return first;
    }
    if (isCubic(f)) {
        const CubicCoefficients k = cubicCoefficients(f);
        auto poly = [&](const double* a, T x) {
            return ((T(a[0]) * x + T(a[1])) * x + T(a[2])) * x + T(a[3]);
        };
        // Distances |d_k| for k = 0..3: 1 + f, f, 1 - f, 2 - f (outer, inner, inner, outer).
        w[0] = poly(k.outer, T(1) + frac);
        w[1] = poly(k.inner, frac);
        w[2] = poly(k.inner, T(1) - frac);
        w[3] = poly(k.outer, T(2) - frac);
        return first;
    }
    // Windowed sinc: sinc(x) * sinc(x / a), sinc(x) = sin(pi x) / (pi x), weight 1 at x = 0;
    // normalised so the weights sum to 1. |d_k| = (r - 1 - k) + f for k < r, (k - r + 1) - f above.
    const T a = T(sincLobes(f));
    T sum = T(0);
    for (int k = 0; k < 2 * r; ++k) {
        const T x = k < r ? T(r - 1 - k) + frac : T(k - r + 1) - frac;
        const T px = T(kPi) * x;
        const T pxa = px / a;
        const T v = x == T(0) ? T(1) : (std::sin(px) / px) * (std::sin(pxa) / pxa);
        w[k] = v;
        sum = k == 0 ? v : sum + v;
    }
    for (int k = 0; k < 2 * r; ++k) w[k] = w[k] / sum;
    return first;
}

struct KernelArgs;

// Filtered read of input `input` at (px, py) and `frame` for sample site `site` with `n` channels,
// into dst[0..n): the reference implementation of A(px, py, frame, filter). Taps clamp to the view;
// a frame not loaded, an empty view or a missing channel gives 0. Accumulation, per channel:
//   row_j = ((wx0*p(0,j) + wx1*p(1,j)) + ...),   result = ((wy0*row_0 + wy1*row_1) + ...)
// The interpreter calls these; JIT code calls them when a footprint isn't inside one tile.
void sampleFiltered(const KernelArgs* a, std::int32_t site, std::int32_t input, std::int32_t n, float px, float py,
                    std::int32_t frame, std::int32_t filter, float* dst);
void sampleFiltered(const KernelArgs* a, std::int32_t site, std::int32_t input, std::int32_t n, double px, double py,
                    std::int32_t frame, std::int32_t filter, double* dst);

}  // namespace tc::expr
