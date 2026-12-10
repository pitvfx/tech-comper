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
// Keep jit.cpp's filterWeightsIR() in step with filterWeights().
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
// Footprints a splat may use: no negative weights (they make normalised splatting unstable).
inline constexpr bool splatFootprint(Filter f) { return f == Filter::Impulse || f == Filter::Bilinear || f == Filter::Parzen; }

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

// sin(pi n / a) (cosine: cos(pi n / a)) in double, exact (0 or +-1) where pi n / a is a multiple
// of pi / 2: the window's phase constants (see filterWeights).
double sincPhase(int a, int n, bool cosine);

// Saturating floor -> int for tap positions, limited to +-2^30 so tap arithmetic can't overflow.
template <class T>
std::int32_t tapIndex(T floored) {
    if (!(floored == floored)) return 0;
    if (floored >= T(1073741824.0)) return 1073741824;
    if (floored <= T(-1073741824.0)) return -1073741824;
    return static_cast<std::int32_t>(floored);
}

// Weights of the taps for position u along one axis; returns the first tap index.
// w receives filterTaps(f) weights. T is float or double. They depend on the position only
// through its fraction (frac below), so a caller may reuse them while it repeats bit for bit.
//
// Windowed sincs (2026-11-28): for x_k = n + f (k < r, n = r - 1 - k) or m - f (k >= r,
// m = k - r + 1), sin(pi x_k) = +-sin(pi f) and sin(pi x_k / a) = S wc +- C ws, with
// ws = sin(pi f / a), wc = cos(pi f / a) (pi f / a is T(pi / a) * f) and S, C = sincPhase(a, n or m)
// rounded to T: two calls per axis. The common factor sin(pi f) a / pi^2 cancels in the
// normalisation, so v_k = +-win_k * (f / x_k)^2 and w_k = v_k * (1 / sum v): one division per tap
// and one per axis (filters.cpp has the exact steps). f == 0, or f == 1 (rounding of tiny negative
// positions), gives weight 1 on the tap at distance 0 and 0 elsewhere.
//
// Defined (and instantiated for float and double) only in filters.cpp, which is compiled without
// FMA contraction. Not inline on purpose: an inline definition would be compiled into every
// including file with that file's flags, and the linker keeps one arbitrary copy, e.g. a test's
// FMA-contracted one, which changes the last bits.
template <class T>
std::int32_t filterWeights(Filter f, T u, T* w);
extern template std::int32_t filterWeights<float>(Filter, float, float*);
extern template std::int32_t filterWeights<double>(Filter, double, double*);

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

// splat(px, py, value, weight, filter): accumulates into KernelArgs::accum. The values are the
// numValues given, then the numPass pass channels at the source pixel (srcX, srcY), as double.
// Taps outside the accumulation box are dropped. For tap (i, j), in this order:
//   w = wx_i * wy_j (in the positions' type),  wd = double(w) * weight,
//   accum[c] += wd * value[c] for every channel c,  weightAcc += wd
// taps j-major, then i. A splat at a NaN or infinite position is dropped. The interpreter calls
// these; JIT code calls them off its fast path.
//
// Depth-tested splats (hasDepth, smaller z = nearer; NaN/infinite z: dropped) run in two passes
// (KernelArgs::splatPass). Pass 0: every tap inside with w > 0 sets zNear = min(zNear, z); nothing
// accumulates. Pass 1: a tap accumulates only if z <= zNear + depthTolerance * |zNear|.
// Splats without depth do nothing in pass 0 and always accumulate in pass 1.
void splatInto(const KernelArgs* a, std::int32_t filter, float px, float py, const double* value, double weight,
               std::int32_t hasDepth, double z, std::int32_t srcX, std::int32_t srcY);
void splatInto(const KernelArgs* a, std::int32_t filter, double px, double py, const double* value, double weight,
               std::int32_t hasDepth, double z, std::int32_t srcX, std::int32_t srcY);
// Recorded write()s (SplatRecord, kernel_args.h) recs[idx[0 .. n)] replayed in that order, exactly
// as splatInto would have run them (full records: full[r.full], their values in `values`). Runs
// of records of one kind (compact, or full with the same precision and depth flag) and filter go
// through one loop specialised for them.
struct SplatRecord;
struct SplatRecordD;
struct SplatRecordFull;
void replaySplats(const KernelArgs* a, const SplatRecord* recs, const SplatRecordFull* full, const std::uint32_t* idx, std::size_t n,
                  const double* values);
void replaySplats(const KernelArgs* a, const SplatRecordD* recs, const SplatRecordFull* full, const std::uint32_t* idx, std::size_t n,
                  const double* values);

}  // namespace tc::expr
