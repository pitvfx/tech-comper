#pragma once

#include <cstdint>

// random(), noise() and fbm() in the DSL. Integer hashing and plain float arithmetic only (no libm
// transcendentals), so values are identical on every machine and in both backends: the
// interpreter calls these functions, the JIT inlines random(), noise() and fbm() with the same
// operations (2026-11-29). A NaN result is the canonical quiet NaN (which NaN an operation passes on
// depends on its operands' order, which compilers may swap).
namespace tc::expr {

// The hash: h = mix(h, word) per 32-bit word of the arguments, from kHashSeed. mix is
// lowbias32(h + word) (Chris Wellons' integer hash).
inline constexpr std::uint32_t kHashSeed = 0x9E3779B9u;
inline std::uint32_t hashMix(std::uint32_t h, std::uint32_t word) {
    std::uint32_t x = h + word;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}
// [0, 1) from a hash: its top 24 bits / 2^24 (exact in float).
inline float hashToUnit(std::uint32_t h) { return static_cast<float>(h >> 8) * (1.0f / 16777216.0f); }

// random(a, b, ...): each argument's words in order. An int is its 32 bits, a float its bit
// pattern, a double its low then high 32 bits: random(1) and random(1.0) differ.

// Gradient noise (Perlin style, quintic fade) in 1-3 dimensions, about [-1, 1], 0 at integer
// positions; octaves 0 = noise(p, seed), else fbm: octaves (clamped to 1..16) of noise at doubling
// frequency and halving amplitude, octave i hashed with seed + i, divided by the summed amplitude.
float noiseF(const float* p, std::int32_t dims, std::int32_t seed, std::int32_t octaves);
double noiseD(const double* p, std::int32_t dims, std::int32_t seed, std::int32_t octaves);

}  // namespace tc::expr
