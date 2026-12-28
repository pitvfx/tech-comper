#pragma once

#include "tc/core/edit_epoch.h"
#include "tc/core/hash.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "tc/graph/curve.h"
#include "tc/graph/knob_expr.h"

namespace tc::graph {

class Node;
struct RenderContext;

// How a knob's numbers are read. Values are stored and animated as doubles; Int and Bool knobs
// round when read (an animated int steps at the halfway point between keys). Text knobs hold one
// string instead (a colorspace's name): no components, not animatable. Path knobs hold a Bezier
// path: kPathComponents components per point (x, y, the in and out handles as offsets from the
// point, a width factor and a feather), each animatable like any component, and a variable
// number of points.
enum class KnobKind : std::uint8_t { Real, Int, Bool, Text, Path };
inline constexpr int kPathComponents = 8;  // x y inX inY outX outY width feather (expr::kPathStride)
// A path knob's points form shapes (2026-11-30): consecutive runs of points, each open or closed.
struct PathShape {
    int points = 0;
    bool closed = false;
    bool operator==(const PathShape&) const = default;
};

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
        std::string tooltip;   // the script's `tooltip "..."`
        bool color = false;    // `color`: a vec3 / vec4 shown with a colour swatch and picker
        bool hidden = false;   // `hidden`: no row in the knobs panel (Python, scenes, expressions see it)
        // `param choice`: the options' texts; the value is an index, clamped to them when read.
        std::vector<std::string> choices;
        // `param channel ch from matte`: the input whose channels the panel lists (empty: the first).
        std::string from;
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
    void setText(std::string text) {
        core::bumpEditEpoch();
        text_ = std::move(text);
    }
    const std::string& defaultText() const { return defaultText_; }
    void setDefaultText(std::string text) { defaultText_ = std::move(text); }
    // A text knob's link (2026-12-08): `Node.param` (or a bare `param`: this node's) names another
    // text knob whose value this one shows. Checked here for syntax only (empty text removes it;
    // the owner checks names, kinds and cycles: Script::setParamExpression).
    std::string setTextLink(const std::string& text);
    const std::string& textLink() const { return linkText_; }
    // The value renders use: the linked knob's (followed through its own link), else text().
    std::string textValue() const;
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

    // Knob expressions (knob_expr.h): component i computed from other knobs per frame; empty text
    // removes it. Returns an error message (a parse error), empty on success. References are
    // checked by the node that owns the knob (Script::setParamExpression: names, cycles).
    std::string setExpression(int i, const std::string& text);
    const std::string& expression(int i) const { return exprText_.at(static_cast<std::size_t>(i)); }
    bool hasExpression() const;
    const KnobExpr* parsedExpression(int i) const { return expr_.at(static_cast<std::size_t>(i)).get(); }
    // The node whose graph resolves references (Script sets it on its knobs).
    void setOwner(const Node* owner) { owner_ = owner; }
    // Every expression's references to node `from` now name `to`.
    bool renameNode(const std::string& from, const std::string& to);

    // Path knobs: points of kPathComponents components each, inserted and removed with their
    // constants, curves and expressions; the points form shapes (runs of points, each open or
    // closed), and per point a smooth flag (the UI moves a smooth point's handles mirrored).
    // Throw std::logic_error on other kinds.
    int pathPoints() const { return components() / kPathComponents; }
    // A point inserted at `index` joins the shape of the point before it (the first shape at 0),
    // or with newShape starts a shape there (open; the points after it in its old shape follow it).
    void insertPathPoint(int index, std::span<const double> point, bool newShape = false);  // kPathComponents numbers, constant
    void removePathPoint(int index);  // a shape left empty goes
    const std::vector<PathShape>& shapes() const { return shapes_; }
    // Replaces the shapes (their points must add up to pathPoints(); empty shapes are dropped).
    void setShapes(std::vector<PathShape> shapes);
    int shapeOf(int point) const;     // the shape holding a point
    int shapeStart(int shape) const;  // its first point
    bool closed(int shape = 0) const;  // false for a shape that doesn't exist
    void setClosed(bool closed);       // every shape
    void setClosed(int shape, bool closed);
    bool smooth(int point) const { return smooth_.at(static_cast<std::size_t>(point)); }
    void setSmooth(int point, bool smooth);
    // Every key frame of every component, sorted (a path's key frames).
    std::vector<double> keyFrames() const;

    // Component i at `frame`: rounded for Int knobs (saturating to int32, NaN -> 0), 0 or 1 for Bool.
    // ctx: where an expression finds measured outputs (`stats.whites`: RenderContext::measures).
    // Without it, or where an output isn't known, such a reference doesn't resolve and the knob
    // has its own value. Throws if measuring fails.
    double value(double frame, int i = 0, const RenderContext* ctx = nullptr) const;
    // As value, but nullopt when an output it reads isn't known yet (a UI's known-only source).
    std::optional<double> knownValue(double frame, int i, const RenderContext& ctx) const;
    // What component i's value depends on: the value itself, or for one that reads outputs their
    // measure keys (nothing is measured).
    void hashValue(core::Hasher& h, double frame, int i, const RenderContext& ctx) const;
    // Component i's expression names an output, directly or through other knobs.
    bool reachesOutput(int i) const;
    // Component i's own value (its constant or curve), without its expression.
    double baseValue(double frame, int i = 0) const;
    // Every component at `frame` into out (out.size() must be components()).
    void values(double frame, std::span<double> out, const RenderContext* ctx = nullptr) const;

private:
    double read(double v) const;

    std::string name_;
    KnobKind kind_;
    UiHints hints_;
    std::vector<double> defaults_;
    std::vector<double> constants_;
    std::vector<Curve> curves_;  // per component; empty = the constant
    std::string text_, defaultText_;  // Text knobs
    std::string linkText_, linkNode_, linkKnob_;  // a text knob's link: as written, then its parts
    std::vector<PathShape> shapes_;    // Path knobs
    std::vector<bool> smooth_;         // Path knobs: per point
    std::vector<std::string> exprText_;               // per component; empty: none
    std::vector<std::shared_ptr<const KnobExpr>> expr_;
    const Node* owner_ = nullptr;
    // The value before rounding: the expression's, else the constant or curve. unknown: set when an
    // output it reads isn't known (then its own).
    double raw(double frame, int i, const RenderContext* ctx, bool* unknown) const;
    std::optional<double> refValue(const KnobExpr::Ref& ref, int component, int self, double frame, const RenderContext* ctx, bool* unknown) const;
};

}  // namespace tc::graph
