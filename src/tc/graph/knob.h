#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "tc/graph/curve.h"

namespace tc::graph {

// How a knob's numbers are read. Values are stored and animated as doubles; Int and Bool knobs
// round when read (an animated int steps at the halfway point between keys). Text knobs hold one
// string instead (a colorspace's name): no components, not animatable.
enum class KnobKind : std::uint8_t { Real, Int, Bool, Text };

// A named parameter with N numeric components, each a constant or an animation curve: gain (1),
// a position (2), a colour (4), a camera matrix per frame (189). Free of any UI toolkit, so it can
// be scripted and bound later. Not thread-safe to change: change knobs only while no render runs.
class Knob {
public:
    // How a UI shows the knob: an optional slider range, a label, and the value's shape.
    struct UiHints {
        bool hasRange = false;
        double rangeLo = 0.0, rangeHi = 1.0;
        std::string label;     // empty: use name()
        std::string typeName;  // "float", "vec3", "dmat3", ...
        int rows = 1, cols = 1;  // components = rows * cols * arrayLength
        int arrayLength = 0;     // 0: not an array
    };

    Knob(std::string name, KnobKind kind, std::vector<double> defaults);

    const UiHints& hints() const { return hints_; }
    void setHints(UiHints hints) { hints_ = std::move(hints); }
    // Removes component i's key at `frame` (false if there was none).
    bool removeKey(double frame, int i);

    const std::string& name() const { return name_; }
    // Text knobs: the value, and its default.
    const std::string& text() const { return text_; }
    void setText(std::string text) { text_ = std::move(text); }
    const std::string& defaultText() const { return defaultText_; }
    void setDefaultText(std::string text) { defaultText_ = std::move(text); }
    KnobKind kind() const { return kind_; }
    int components() const { return static_cast<int>(constants_.size()); }
    std::span<const double> defaults() const { return defaults_; }

    // Set a component to a constant (removes its animation). Throws std::out_of_range for a bad i.
    void setValue(int i, double v);
    // Every component; throws std::invalid_argument unless values has components() numbers.
    void setValues(std::span<const double> values);
    // Animates component i with a key at `frame` (replacing one at the same frame).
    void setKey(double frame, int i, double v, Interp interp = Interp::Smooth);
    // Animates component i with `key` as it is (slopes included), replacing one at the same frame.
    void setKey(int i, const Key& key);
    // User tangents of component i's key at `frame` (see Curve::setSlopes); false without such a key.
    bool setSlopes(double frame, int i, double in, double out, bool broken);
    bool setAutoSlopes(double frame, int i);
    // A key on every component; throws std::invalid_argument unless values has components() numbers.
    void setKeys(double frame, std::span<const double> values, Interp interp = Interp::Smooth);
    // Back to the defaults, with no animation.
    void reset();

    bool animated(int i) const { return !curves_.at(static_cast<std::size_t>(i)).empty(); }
    bool animated() const;
    // Component i's curve (empty when it is constant).
    const Curve& curve(int i) const { return curves_.at(static_cast<std::size_t>(i)); }
    // True when nothing was set: every component at its default, no animation.
    bool isDefault() const;

    // Component i at `frame`: rounded for Int knobs (saturating to int32, NaN -> 0), 0 or 1 for Bool.
    double value(double frame, int i = 0) const;
    // Every component at `frame` into out (out.size() must be components()).
    void values(double frame, std::span<double> out) const;

private:
    double read(double v) const;

    std::string name_;
    KnobKind kind_;
    UiHints hints_;
    std::vector<double> defaults_;
    std::vector<double> constants_;
    std::vector<Curve> curves_;  // per component; empty = the constant
    std::string text_, defaultText_;  // Text knobs
};

}  // namespace tc::graph
