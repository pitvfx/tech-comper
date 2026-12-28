#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Which frames `level@(f)` reads of an output param. They must be known before anything renders
// (each is measured first), so a frame is either a FrameFormula, worked out per call, or computed:
// then the output's `frames N` says which frames to measure.
namespace tc::expr {

inline constexpr int kMaxOutputFrames = 256;  // the most `frames N` reaches either side

struct Ast;
struct Expr;

// A frame made from `frame`, int constants and int params with + - min max clamp and unary -.
class FrameFormula {
public:
    // From the parsed expression (before sema); nullopt: it isn't one.
    static std::optional<FrameFormula> from(const Expr& e, const Ast& ast);
    // In 64 bits, limited to the int range. `param` gives an int param's value.
    int evaluate(int frame, const std::function<int(std::string_view param)>& param) const;
    // The params it names, each once.
    const std::vector<std::string>& params() const { return params_; }
    // The same formula, written the same way.
    bool operator==(const FrameFormula& o) const { return key_ == o.key_; }

private:
    struct Node;
    std::shared_ptr<const Node> root_;
    std::vector<std::string> params_;
    std::string key_;
};

// The frames an output is read at, other than the current one: a formula (host uniform `uniform`
// holds the value), or no formula: the values at frame - N .. frame + N (`uniform`, a table) from
// the frame in `firstUniform`.
struct OutputRead {
    int output = -1;  // Program::outputParams
    std::optional<FrameFormula> at;
    int uniform = -1;
    int firstUniform = -1;
};

}  // namespace tc::expr
