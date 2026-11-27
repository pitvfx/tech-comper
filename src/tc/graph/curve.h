#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace tc::graph {

// How a curve moves from a key to the next one.
enum class Interp : std::uint8_t {
    Constant,  // hold the key's value until the next key
    Linear,    // straight line to the next key
    Smooth,    // cubic (Hermite), monotone: never overshoots the keys around it
};

struct Key {
    double frame = 0.0;
    double value = 0.0;
    Interp interp = Interp::Smooth;  // of the segment that starts at this key
    // Tangents (value per frame) of smooth segments at this key: automatic unless userSlope. With
    // userSlope, slopeIn is used by the segment ending here and slopeOut by the one starting here;
    // tied (not broken) keys have slopeIn == slopeOut.
    bool userSlope = false;
    bool broken = false;
    double slopeIn = 0.0, slopeOut = 0.0;
};

// An animation curve: keys sorted by frame, evaluated at any (fractional) frame. Before the first
// key and after the last, the value holds. Evaluation is deterministic (double arithmetic in a
// fixed order, in curve.cpp) because cached pixels depend on it.
//
// Smooth segments are cubic Hermite. A key's automatic tangent is the Catmull-Rom slope through
// its neighbours, limited so the curve stays monotone between keys (Fritsch-Carlson): 0 at the
// first and last key and at local extrema, and at most 3x the slope of either adjacent segment. A
// key with user slopes uses them instead (in for the segment before it, out for the one after;
// they may overshoot: the user asked for it).
class Curve {
public:
    // Adds a key, or sets the value and interpolation of the key at the same frame (keeping its
    // slopes).
    void setKey(double frame, double value, Interp interp = Interp::Smooth);
    // Adds or replaces a key with everything it holds (slopes included).
    void setKey(const Key& key);
    // User slopes at the key at `frame` (false if there is none): tied (in == out) unless broken.
    bool setSlopes(double frame, double in, double out, bool broken);
    // Back to the automatic tangent (false if there is no key at `frame`).
    bool setAutoSlopes(double frame);
    // The slopes key i uses (its user slopes, or the automatic tangent for both).
    double slopeIn(std::size_t i) const;
    double slopeOut(std::size_t i) const;
    // False if there was no key at `frame`.
    bool removeKey(double frame);
    void clear() { keys_.clear(); }

    bool empty() const { return keys_.empty(); }
    std::span<const Key> keys() const { return keys_; }

    double value(double frame) const;

private:
    double tangent(std::size_t i) const;

    std::vector<Key> keys_;
};

}  // namespace tc::graph
