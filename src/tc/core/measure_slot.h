#pragma once

#include <cstdint>
#include <limits>

namespace tc::core {

// How the contributions of an output param (`output` / `measure`) combine: in any order, with
// one result, so pixels can be measured in parallel.
enum class Reduction : std::uint8_t { Sum, Min, Max };

// One component of one output, accumulated over some pixels. Float outputs use `real` (sums in
// double, rounded once by finish), int ones `integer` (sums wrap at 64 bits). JIT code writes
// these fields itself: keep addReal / addInt and jit.cpp's emitReduce the same.
struct MeasureSlot {
    double real = 0.0;
    std::int64_t integer = 0;
    std::int64_t count = 0;  // contributions that counted (0: the value is 0)
};
static_assert(sizeof(MeasureSlot) == 24);

// Minimum and maximum skip NaN (it doesn't count); a NaN added to a sum gives NaN.
inline void addReal(MeasureSlot& s, Reduction r, double v) {
    if (r == Reduction::Sum) {
        s.real += v;
    } else {
        if (v != v) return;
        if (s.count == 0 || (r == Reduction::Min ? v < s.real : v > s.real)) s.real = v;
    }
    ++s.count;
}

inline void addInteger(MeasureSlot& s, Reduction r, std::int64_t v) {
    if (r == Reduction::Sum) s.integer = static_cast<std::int64_t>(static_cast<std::uint64_t>(s.integer) + static_cast<std::uint64_t>(v));
    else if (s.count == 0 || (r == Reduction::Min ? v < s.integer : v > s.integer)) s.integer = v;
    ++s.count;
}
inline void addInt(MeasureSlot& s, Reduction r, std::int32_t v) { addInteger(s, r, v); }

// Adds what `next` accumulated (over the pixels after `into`'s).
inline void merge(MeasureSlot& into, const MeasureSlot& next, Reduction r, bool isInt) {
    if (next.count == 0) return;
    const std::int64_t count = into.count + next.count;
    if (isInt) addInteger(into, r, next.integer);
    else addReal(into, r, next.real);
    into.count = count;
}

// The output's value: 0 when nothing counted; ints limited to the int range.
inline double finish(const MeasureSlot& s, bool isInt, bool isFloat) {
    if (s.count == 0) return 0.0;
    if (isInt) return s.integer < INT32_MIN ? double(INT32_MIN) : s.integer > INT32_MAX ? double(INT32_MAX) : double(s.integer);
    if (s.real != s.real) return std::numeric_limits<double>::quiet_NaN();  // one NaN, whatever the operands' were
    return isFloat ? static_cast<double>(static_cast<float>(s.real)) : s.real;
}

}  // namespace tc::core
