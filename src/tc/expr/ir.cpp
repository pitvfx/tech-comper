#include "tc/expr/ir.h"

#include <cmath>

#include <algorithm>

#include <cstdio>

#include "tc/expr/host.h"

namespace tc::expr::ir {

const char* opName(Op op) {
    switch (op) {
    case Op::Const: return "const";
    case Op::Builtin: return "builtin";
    case Op::Uniform: return "uniform";
    case Op::Sample: return "sample";
    case Op::Neg: return "neg";
    case Op::Not: return "not";
    case Op::Add: return "add";
    case Op::Sub: return "sub";
    case Op::Mul: return "mul";
    case Op::Div: return "div";
    case Op::Mod: return "mod";
    case Op::Eq: return "eq";
    case Op::Ne: return "ne";
    case Op::Lt: return "lt";
    case Op::Le: return "le";
    case Op::Gt: return "gt";
    case Op::Ge: return "ge";
    case Op::Select: return "select";
    case Op::Convert: return "convert";
    case Op::Construct: return "construct";
    case Op::Extract: return "extract";
    case Op::Insert: return "insert";
    case Op::MatVec: return "matvec";
    case Op::VecMat: return "vecmat";
    case Op::MatMat: return "matmat";
    case Op::Call: return "call";
    case Op::Splat: return "splat";
    case Op::Reduce: return "reduce";
    case Op::Load: return "load";
    case Op::Store: return "store";
    case Op::Phi: return "phi";
    case Op::Br: return "br";
    case Op::CondBr: return "condbr";
    case Op::Ret: return "ret";
    }
    return "?";
}

std::vector<BlockId> Function::successors(BlockId b) const {
    if (blocks[b].insts.empty()) return {};
    const Inst& t = terminator(b);
    if (t.op == Op::Br) return {t.target[0]};
    if (t.op == Op::CondBr) return {t.target[0], t.target[1]};
    return {};
}

namespace {

std::string num(double v, Scalar s) {
    char buf[32];
    if (s == Scalar::Int) std::snprintf(buf, sizeof buf, "%d", static_cast<int>(v));
    else if (s == Scalar::Bool) return v != 0 ? "true" : "false";
    else std::snprintf(buf, sizeof buf, "%.9g", v);
    return buf;
}

std::string val(ValueId v) { return "%" + std::to_string(v); }
std::string blk(BlockId b) { return "b" + std::to_string(b); }

std::string swizzleText(std::int32_t packed) {
    static constexpr char letters[] = "xyzw";
    std::string s = ".";
    for (int i = 0; i < swizzleCount(packed); ++i) s += letters[swizzleIndex(packed, i)];
    return s;
}

}  // namespace

std::string print(const Function& f) {
    std::string out;
    for (BlockId b = 0; b < f.blocks.size(); ++b) {
        const Block& B = f.blocks[b];
        out += blk(b) + ":";
        if (!B.preds.empty()) {
            out += "  ; preds";
            for (BlockId p : B.preds) out += " " + blk(p);
        }
        out += "\n";
        for (ValueId v : B.insts) {
            const Inst& I = f[v];
            std::string line = "  ";
            if (!isTerminator(I.op) && I.op != Op::Splat && I.op != Op::Reduce && I.op != Op::Store) line += val(v) + ":" + typeName(I.type) + " = ";
            line += opName(I.op);
            std::string args;
            auto arg = [&](const std::string& a) { args += (args.empty() ? " " : ", ") + a; };
            switch (I.op) {
            case Op::Const: {
                const int n = I.type.components();
                std::string c;
                for (int i = 0; i < n; ++i)
                    c += (i ? ", " : "") + num(f.constants[static_cast<std::size_t>(I.imm + i)], I.type.scalar);
                arg(n > 1 ? "(" + c + ")" : c);
                break;
            }
            case Op::Builtin: arg(std::string(kBuiltinVarNames[I.imm])); break;
            case Op::Uniform: {
                std::string u = static_cast<std::size_t>(I.imm) < f.uniformNames.size() ? f.uniformNames[static_cast<std::size_t>(I.imm)]
                                                                                       : "u" + std::to_string(I.imm);
                if (!I.operands.empty()) u += "[" + val(I.operands[0]) + "]";
                arg(u);
                break;
            }
            case Op::Sample: {
                const SampleRef& s = f.samples[static_cast<std::size_t>(I.imm)];
                std::string ch;
                for (std::size_t i = 0; i < s.channels.size(); ++i) ch += (i ? "," : "") + s.channels[i];
                arg((static_cast<std::size_t>(s.input) < f.inputNames.size() ? f.inputNames[static_cast<std::size_t>(s.input)] : "input" + std::to_string(s.input)) + "[" + ch + "]" + (s.filter == Filter::None ? "" : " " + std::string(filterName(s.filter))));
                for (ValueId o : I.operands) arg(val(o));
                break;
            }
            case Op::Extract: arg(val(I.operands[0]) + swizzleText(I.imm)); break;
            case Op::Insert: arg(val(I.operands[0]) + swizzleText(packSwizzle({I.imm}))); arg(val(I.operands[1])); break;
            case Op::Splat:
                arg(std::string(filterName(static_cast<Filter>(I.imm))));
                for (ValueId o : I.operands) arg(val(o));
                break;
            case Op::Reduce: {
                static constexpr const char* names[] = {"sum", "min", "max"};
                arg(std::string(names[I.imm & 3]) + " s" + std::to_string(I.imm >> 2));
                arg(val(I.operands[0]));
                break;
            }
            case Op::Load: arg("a" + std::to_string(I.imm) + "[" + val(I.operands[0]) + "]"); break;
            case Op::Store: arg("a" + std::to_string(I.imm) + "[" + val(I.operands[0]) + "]"); arg(val(I.operands[1])); break;
            case Op::Call:
                arg(std::string(kBuiltinFnNames[I.imm]));
                for (ValueId o : I.operands) arg(val(o));
                break;
            case Op::Phi:
                for (std::size_t i = 0; i < I.operands.size(); ++i)
                    arg("[" + val(I.operands[i]) + ", " + blk(i < B.preds.size() ? B.preds[i] : kNone) + "]");
                break;
            case Op::Br: arg(blk(I.target[0])); break;
            case Op::CondBr:
                arg(val(I.operands[0]));
                arg(blk(I.target[0]));
                arg(blk(I.target[1]));
                break;
            default:
                for (ValueId o : I.operands) arg(val(o));
                break;
            }
            line += args;
            if (!isTerminator(I.op) && I.op != Op::Const && I.op != Op::Splat && I.op != Op::Reduce && I.op != Op::Store && !I.uniform) line += "   ; varying";
            out += line + "\n";
        }
    }
    return out;
}

std::optional<std::int64_t> evaluate(const std::vector<BoundExpr>& bounds, int e, const BoundContext& ctx) {
    constexpr std::int64_t kLimit = std::int64_t{1} << 30;
    if (e < 0 || static_cast<std::size_t>(e) >= bounds.size()) return std::nullopt;
    const BoundExpr& n = bounds[static_cast<std::size_t>(e)];
    std::optional<std::int64_t> r;
    auto both = [&](auto&& f) -> std::optional<std::int64_t> {
        const auto a = evaluate(bounds, n.a, ctx), b = evaluate(bounds, n.b, ctx);
        if (!a || !b) return std::nullopt;
        return f(*a, *b);
    };
    switch (n.kind) {
    case BoundExpr::Kind::Const: r = n.c; break;
    case BoundExpr::Kind::Uniform: {
        const std::size_t u = static_cast<std::size_t>(n.c);
        const bool have = ctx.uniforms && u < ctx.numUniforms && ctx.uniformLength[u] > 0 && ctx.uniforms[u];
        r = have ? *static_cast<const std::int32_t*>(ctx.uniforms[u]) : 0;
        break;
    }
    case BoundExpr::Kind::UniformFloor:
    case BoundExpr::Kind::UniformCeil: {
        const std::size_t u = static_cast<std::size_t>(n.c);
        double v = 0.0;  // missing: 0, as the kernel reads it
        if (ctx.uniforms && u < ctx.numUniforms && ctx.uniformLength[u] > 0 && ctx.uniforms[u])
            v = n.dbl ? static_cast<const double*>(ctx.uniforms[u])[n.comp] : double(static_cast<const float*>(ctx.uniforms[u])[n.comp]);
        // Positions stay exact integers' neighbours in float below 2^24: larger knobs (and NaN) give no bound.
        if (!(std::fabs(v) < double(1 << 22))) return std::nullopt;
        r = static_cast<std::int64_t>(n.kind == BoundExpr::Kind::UniformFloor ? std::floor(v) : std::ceil(v));
        break;
    }
    case BoundExpr::Kind::Frame: r = ctx.frame; break;
    case BoundExpr::Kind::Width: r = ctx.width; break;
    case BoundExpr::Kind::Height: r = ctx.height; break;
    case BoundExpr::Kind::Add: r = both([](std::int64_t a, std::int64_t b) { return a + b; }); break;
    case BoundExpr::Kind::Min: r = both([](std::int64_t a, std::int64_t b) { return std::min(a, b); }); break;
    case BoundExpr::Kind::Max: r = both([](std::int64_t a, std::int64_t b) { return std::max(a, b); }); break;
    case BoundExpr::Kind::Neg:
        if (const auto a = evaluate(bounds, n.a, ctx)) r = -*a;
        break;
    case BoundExpr::Kind::Mul:
        if (const auto a = evaluate(bounds, n.a, ctx)) r = *a * n.c;  // |c| <= 2^30, |a| <= 2^30: fits
        break;
    case BoundExpr::Kind::Div:
        if (const auto a = evaluate(bounds, n.a, ctx)) r = n.c == 0 ? 0 : *a / n.c;  // truncated, as the language's int division
        break;
    }
    if (!r || *r > kLimit || *r < -kLimit) return std::nullopt;
    return r;
}

}  // namespace tc::expr::ir
