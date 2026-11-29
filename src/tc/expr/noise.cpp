#include "tc/expr/noise.h"

#include <algorithm>
#include <cmath>
#include <limits>

// Part of tc_expr, compiled with -ffp-contract=off: the arithmetic below is the definition.
namespace tc::expr {

namespace {

template <class T>
T fade(T t) {
    return t * t * t * (t * (t * T(6) - T(15)) + T(10));
}
template <class T>
T lerp(T a, T b, T t) {
    return a + (b - a) * t;
}

// The lattice cell: floor(v) as an int (saturated), and the offset into the cell.
template <class T>
std::int32_t cell(T v, T& frac) {
    const T f = std::floor(v);
    frac = v - f;
    if (!(f >= T(-2147483648.0))) return f != f ? 0 : INT32_MIN;  // NaN -> 0
    if (f >= T(2147483647.0)) return INT32_MAX;
    return static_cast<std::int32_t>(f);
}

// The next lattice point, wrapping at the int range's end (as two's complement: no UB).
std::int32_t inc(std::int32_t v, int k = 1) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(v) + static_cast<std::uint32_t>(k)); }

std::uint32_t corner(std::uint32_t seed, std::int32_t x) { return hashMix(hashMix(kHashSeed, seed), std::uint32_t(x)); }
std::uint32_t corner(std::uint32_t seed, std::int32_t x, std::int32_t y) { return hashMix(corner(seed, x), std::uint32_t(y)); }
std::uint32_t corner(std::uint32_t seed, std::int32_t x, std::int32_t y, std::int32_t z) {
    return hashMix(corner(seed, x, y), std::uint32_t(z));
}

// 1D: a slope in [-1, 1) per lattice point; |n| <= 0.5, scaled by 2.
template <class T>
T grad1(std::uint32_t h, T x) {
    return (T(hashToUnit(h)) * T(2) - T(1)) * x;
}
// 2D: eight unit directions; |n| <= sqrt(2) / 2, scaled by sqrt(2).
template <class T>
T grad2(std::uint32_t h, T x, T y) {
    const T s = T(0.70710678118654752);
    switch (h >> 29) {
    case 0: return x;
    case 1: return -x;
    case 2: return y;
    case 3: return -y;
    case 4: return s * x + s * y;
    case 5: return -s * x + s * y;
    case 6: return s * x - s * y;
    default: return -s * x - s * y;
    }
}
// 3D: Perlin's twelve cube-edge directions (sixteen, four repeated).
template <class T>
T grad3(std::uint32_t h, T x, T y, T z) {
    switch (h >> 28) {
    case 0: case 12: return x + y;
    case 1: case 13: return -x + y;
    case 2: return x - y;
    case 3: return -x - y;
    case 4: return x + z;
    case 5: return -x + z;
    case 6: return x - z;
    case 7: return -x - z;
    case 8: return y + z;
    case 9: case 14: return -y + z;
    case 10: return y - z;
    default: return -y - z;  // 11, 15
    }
}

template <class T>
T noise(const T* p, int dims, std::uint32_t seed) {
    if (dims == 1) {
        T fx;
        const std::int32_t ix = cell(p[0], fx);
        const T n = lerp(grad1(corner(seed, ix), fx), grad1(corner(seed, inc(ix)), fx - T(1)), fade(fx));
        return n * T(2);
    }
    if (dims == 2) {
        T fx, fy;
        const std::int32_t ix = cell(p[0], fx), iy = cell(p[1], fy);
        const T u = fade(fx), v = fade(fy);
        const T a = lerp(grad2(corner(seed, ix, iy), fx, fy), grad2(corner(seed, inc(ix), iy), fx - T(1), fy), u);
        const T b = lerp(grad2(corner(seed, ix, inc(iy)), fx, fy - T(1)), grad2(corner(seed, inc(ix), inc(iy)), fx - T(1), fy - T(1)), u);
        return lerp(a, b, v) * T(1.41421356237309505);
    }
    T fx, fy, fz;
    const std::int32_t ix = cell(p[0], fx), iy = cell(p[1], fy), iz = cell(p[2], fz);
    const T u = fade(fx), v = fade(fy), w = fade(fz);
    T layer[2];
    for (int k = 0; k < 2; ++k) {
        const T z = fz - T(k);
        const T a = lerp(grad3(corner(seed, ix, iy, inc(iz, k)), fx, fy, z), grad3(corner(seed, inc(ix), iy, inc(iz, k)), fx - T(1), fy, z), u);
        const T b = lerp(grad3(corner(seed, ix, inc(iy), inc(iz, k)), fx, fy - T(1), z),
                         grad3(corner(seed, inc(ix), inc(iy), inc(iz, k)), fx - T(1), fy - T(1), z), u);
        layer[k] = lerp(a, b, v);
    }
    return lerp(layer[0], layer[1], w);
}

template <class T>
T noiseOrFbm(const T* p, std::int32_t dims, std::int32_t seed, std::int32_t octaves) {
    dims = std::clamp(dims, 1, 3);
    if (octaves <= 0) return noise(p, dims, std::uint32_t(seed));
    octaves = std::min(octaves, 16);
    T q[3] = {p[0], dims > 1 ? p[1] : T(0), dims > 2 ? p[2] : T(0)};
    T sum = T(0), amp = T(1), norm = T(0);
    for (std::int32_t i = 0; i < octaves; ++i) {
        sum = sum + amp * noise(q, dims, std::uint32_t(seed) + std::uint32_t(i));
        norm = norm + amp;
        amp = amp * T(0.5);
        for (int d = 0; d < dims; ++d) q[d] = q[d] * T(2);
    }
    return sum / norm;
}

}  // namespace

// A NaN result is the canonical quiet NaN: which NaN an operation passes on depends on its
// operands' order, which compilers may swap (the JIT's inline noise returns the same).
template <class T>
T canonical(T v) {
    return v != v ? std::numeric_limits<T>::quiet_NaN() : v;
}

float noiseF(const float* p, std::int32_t dims, std::int32_t seed, std::int32_t octaves) { return canonical(noiseOrFbm(p, dims, seed, octaves)); }
double noiseD(const double* p, std::int32_t dims, std::int32_t seed, std::int32_t octaves) { return canonical(noiseOrFbm(p, dims, seed, octaves)); }

}  // namespace tc::expr
