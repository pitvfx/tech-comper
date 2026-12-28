#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Knob expressions: a knob component computed from other knobs, per frame, in the DSL's syntax
// (a subset, evaluated in double on the host): numbers, `frame`, `pi`, + - * / % (floored, as
// the DSL's mod) and ** (right-associative, above unary minus), parentheses, the functions sin cos
// tan asin acos atan atan2 sqrt exp log pow abs floor ceil round fract sign min max clamp lerp mix
// mod, and references `Node.param` or `Node.param.x` (a component: x y z w, r g b a, or a number
// 0..), or a bare `param` of the node itself (its Ref has an empty node name, so renames and
// copies leave it alone). A reference without a component reads the same component as the knob
// being computed (blur.size on a vec2's y reads size.y). `@(expr)` after a reference reads it at
// another frame, rounded to a whole one: `plate.gain@(frame - 1)`. Inside it a reference without a
// component reads the first. Qt-free.
namespace tc::graph {

class KnobExpr {
public:
    struct Ref {
        std::string node, knob;
        int component = -1;  // -1: the component being computed
        bool choosesFrame = false;  // inside an `@(...)`: it decides which frame another one reads
    };
    // Parses `text`; on failure, nullopt and `error` ("col 5: expected a number").
    static std::optional<KnobExpr> parse(std::string_view text, std::string& error);

    // The value at `frame` for component `component`; `lookup` gives a reference's value
    // (nullopt: it doesn't resolve, the whole expression is then nullopt).
    using Lookup = std::function<std::optional<double>(const Ref& ref, int component, double frame)>;
    std::optional<double> evaluate(double frame, int component, const Lookup& lookup) const;

    const std::vector<Ref>& refs() const { return refs_; }
    // The frame each of refs() is read at when evaluating at `frame` (nullopt: its `@(...)` gives none).
    std::vector<std::optional<double>> refFrames(double frame, int component, const Lookup& lookup) const;
    // `text` with every reference to node `from` renamed `to` (identifiers before a '.').
    static std::string renameNode(std::string_view text, std::string_view from, std::string_view to);

    struct Node;  // the parsed tree (knob_expr.cpp)

private:
    std::shared_ptr<const Node> root_;
    std::vector<Ref> refs_;
};

}  // namespace tc::graph
