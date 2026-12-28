#include "tc/expr/output_frames.h"

#include <algorithm>
#include <limits>

#include "tc/expr/ast.h"

namespace tc::expr {

struct FrameFormula::Node {
    enum class Kind { Frame, Constant, Param, Neg, Add, Sub, Min, Max, Clamp } kind = Kind::Frame;
    std::int64_t value = 0;
    std::string param;
    std::vector<std::shared_ptr<const Node>> args;
};

std::optional<FrameFormula> FrameFormula::from(const Expr& expr, const Ast& ast) {
    using Kind = Node::Kind;
    using Ptr = std::shared_ptr<const Node>;
    FrameFormula f;
    // Also spells the formula into key_, unambiguously.
    std::function<Ptr(const Expr&)> build = [&](const Expr& e) -> Ptr {
        auto n = std::make_shared<Node>();
        const auto operands = [&](Kind kind, const char* name) -> Ptr {
            n->kind = kind;
            f.key_ += name;
            f.key_ += '(';
            for (const Expr* o : e.operands) {
                Ptr a = build(*o);
                if (!a) return nullptr;
                n->args.push_back(std::move(a));
                f.key_ += ',';
            }
            f.key_ += ')';
            return n;
        };
        switch (e.kind) {
        case ExprKind::IntLit:
            n->kind = Kind::Constant;
            n->value = e.intValue;
            f.key_ += std::to_string(e.intValue);
            return n;
        case ExprKind::Name: {
            f.key_ += e.name;
            if (e.name == "frame") return n;
            const auto p = std::find_if(ast.params.begin(), ast.params.end(), [&](const ParamDecl& d) { return d.name == e.name; });
            if (p == ast.params.end() || p->type != Type::intType() || p->arrayLength > 0 || p->camera || p->circle || p->path || p->colorspace)
                return nullptr;
            n->kind = Kind::Param;
            n->param = std::string(e.name);
            if (std::find(f.params_.begin(), f.params_.end(), n->param) == f.params_.end()) f.params_.push_back(n->param);
            return n;
        }
        case ExprKind::Unary:
            if (e.unaryOp == UnaryOp::Neg) return operands(Kind::Neg, "neg");
            return e.unaryOp == UnaryOp::Plus ? build(*e.operands[0]) : nullptr;
        case ExprKind::Binary:
            if (e.binaryOp == BinaryOp::Add) return operands(Kind::Add, "add");
            return e.binaryOp == BinaryOp::Sub ? operands(Kind::Sub, "sub") : nullptr;
        case ExprKind::Call:
            if (e.arrayIndex) return nullptr;
            if (e.name == "min" && e.operands.size() == 2) return operands(Kind::Min, "min");
            if (e.name == "max" && e.operands.size() == 2) return operands(Kind::Max, "max");
            if (e.name == "clamp" && e.operands.size() == 3) return operands(Kind::Clamp, "clamp");
            return nullptr;
        default: return nullptr;
        }
    };
    f.root_ = build(expr);
    if (!f.root_) return std::nullopt;
    return f;
}

int FrameFormula::evaluate(int frame, const std::function<int(std::string_view)>& param) const {
    using Kind = Node::Kind;
    constexpr std::int64_t lo = std::numeric_limits<int>::min(), hi = std::numeric_limits<int>::max();
    std::function<std::int64_t(const Node&)> eval = [&](const Node& n) -> std::int64_t {
        const auto arg = [&](std::size_t i) { return eval(*n.args[i]); };
        std::int64_t v = 0;
        switch (n.kind) {
        case Kind::Frame: v = frame; break;
        case Kind::Constant: v = n.value; break;
        case Kind::Param: v = param(n.param); break;
        case Kind::Neg: v = -arg(0); break;
        case Kind::Add: v = arg(0) + arg(1); break;
        case Kind::Sub: v = arg(0) - arg(1); break;
        case Kind::Min: v = std::min(arg(0), arg(1)); break;
        case Kind::Max: v = std::max(arg(0), arg(1)); break;
        case Kind::Clamp: v = std::min(std::max(arg(0), arg(1)), arg(2)); break;
        }
        return std::clamp(v, lo, hi);  // so no step overflows
    };
    return static_cast<int>(eval(*root_));
}

}  // namespace tc::expr
