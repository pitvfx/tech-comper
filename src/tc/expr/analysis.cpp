#include "tc/expr/analysis.h"

#include <algorithm>
#include <optional>

#include "tc/expr/host.h"

namespace tc::expr {

using namespace ir;

namespace {

// Immediate dominators (Cooper, Harvey, Kennedy: "A Simple, Fast Dominance Algorithm").
// Blocks are numbered in reverse post-order by lower(), which the algorithm relies on.
std::vector<BlockId> dominators(const Function& f) {
    const std::size_t n = f.blocks.size();
    std::vector<BlockId> idom(n, kNone);
    if (n == 0) return idom;
    idom[0] = 0;
    auto intersect = [&](BlockId a, BlockId b) {
        while (a != b) {
            while (a > b) a = idom[a];
            while (b > a) b = idom[b];
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId b = 1; b < n; ++b) {
            BlockId nd = kNone;
            for (BlockId p : f.blocks[b].preds) {
                if (idom[p] == kNone) continue;
                nd = nd == kNone ? p : intersect(p, nd);
            }
            if (nd != idom[b]) {
                idom[b] = nd;
                changed = true;
            }
        }
    }
    return idom;
}

struct Loop {
    BlockId header;
    std::vector<bool> body;  // per block
};

}  // namespace

void analyzeUniformity(Function& f) {
    const std::size_t nb = f.blocks.size();
    const std::vector<BlockId> idom = dominators(f);
    auto dominates = [&](BlockId a, BlockId b) {  // a dominates b
        for (;;) {
            if (b == a) return true;
            if (b == 0 || idom[b] == kNone) return false;
            b = idom[b];
        }
    };

    // Natural loops: a back edge b -> h (h dominates b) makes h a header; the body is h plus
    // everything that reaches b without passing h. Loops sharing a header are merged.
    std::vector<Loop> loops;
    std::vector<bool> isHeader(nb, false);
    for (BlockId b = 0; b < nb; ++b)
        for (BlockId h : f.successors(b)) {
            if (!dominates(h, b)) continue;
            auto it = std::find_if(loops.begin(), loops.end(), [&](const Loop& l) { return l.header == h; });
            if (it == loops.end()) {
                loops.push_back({h, std::vector<bool>(nb, false)});
                it = loops.end() - 1;
                it->body[h] = true;
            }
            isHeader[h] = true;
            std::vector<BlockId> stack;
            if (!it->body[b]) {
                it->body[b] = true;
                stack.push_back(b);
            }
            while (!stack.empty()) {
                const BlockId x = stack.back();
                stack.pop_back();
                for (BlockId p : f.blocks[x].preds)
                    if (!it->body[p]) {
                        it->body[p] = true;
                        stack.push_back(p);
                    }
            }
        }

    std::vector<bool> varying(f.insts.size(), false);
    std::vector<bool> varyingBranch(nb, false);    // block ends in a CondBr on a varying value
    std::vector<bool> divergentExit(loops.size(), false);

    // Is operand `v` varying as seen from a use in block `use`?
    auto varyingAt = [&](ValueId v, BlockId use) {
        if (varying[v]) return true;
        const BlockId def = f[v].block;
        for (std::size_t l = 0; l < loops.size(); ++l)
            if (divergentExit[l] && loops[l].body[def] && !loops[l].body[use]) return true;
        return false;
    };

    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId b = 0; b < nb; ++b)
            for (ValueId v : f.blocks[b].insts) {
                if (varying[v]) continue;
                const Inst& I = f[v];
                bool vary = false;
                switch (I.op) {
                case Op::Builtin:
                    vary = I.imm == static_cast<int>(BuiltinVar::X) || I.imm == static_cast<int>(BuiltinVar::Y);
                    break;
                case Op::Sample:
                case Op::Splat: vary = true; break;  // a side effect: never hoisted into the prologue
                case Op::Phi:
                    for (std::size_t i = 0; i < I.operands.size() && !vary; ++i)
                        vary = varyingAt(I.operands[i], f.blocks[b].preds[i]);
                    if (!vary && !isHeader[b] && idom[b] != kNone) {
                        for (BlockId c = 0; c < nb && !vary; ++c)
                            vary = varyingBranch[c] && dominates(idom[b], c) && !dominates(b, c);
                    }
                    break;
                default:
                    for (ValueId o : I.operands) vary = vary || varyingAt(o, b);
                    break;
                }
                if (!vary) continue;
                varying[v] = true;
                changed = true;
                if (I.op == Op::CondBr) varyingBranch[b] = true;
            }
        // Loops that pixels can leave at different iterations.
        for (std::size_t l = 0; l < loops.size(); ++l) {
            if (divergentExit[l]) continue;
            for (BlockId b = 0; b < nb && !divergentExit[l]; ++b) {
                if (!loops[l].body[b] || !varyingBranch[b]) continue;
                for (BlockId s : f.successors(b))
                    if (!loops[l].body[s]) {
                        divergentExit[l] = true;
                        changed = true;
                    }
            }
        }
    }
    for (ValueId v = 0; v < f.insts.size(); ++v) f.insts[v].uniform = !varying[v];
}

namespace {

// `v` is the built-in `which` plus a constant int: that constant.
std::optional<int> offsetFrom(const Function& f, ValueId v, BuiltinVar which) {
    auto isVar = [&](ValueId x) { return f[x].op == Op::Builtin && f[x].imm == static_cast<int>(which); };
    auto constInt = [&](ValueId x) -> std::optional<int> {
        if (f[x].op != Op::Const || f[x].type != Type::intType()) return std::nullopt;
        return static_cast<int>(f.constants[static_cast<std::size_t>(f[x].imm)]);
    };
    if (isVar(v)) return 0;
    const Inst& I = f[v];
    if ((I.op != Op::Add && I.op != Op::Sub) || I.type != Type::intType()) return std::nullopt;
    const ValueId a = I.operands[0], b = I.operands[1];
    if (isVar(a))
        if (auto c = constInt(b)) return I.op == Op::Add ? *c : -*c;
    if (I.op == Op::Add && isVar(b))
        if (auto c = constInt(a)) return *c;
    return std::nullopt;
}

}  // namespace

std::vector<InputAccess> analyzeAccess(const Function& f, int numInputs) {
    std::vector<InputAccess> out(static_cast<std::size_t>(std::max(numInputs, 0)));
    std::vector<bool> haveOffsets(out.size(), false);
    for (const Block& B : f.blocks)
        for (ValueId v : B.insts) {
            const Inst& I = f[v];
            if (I.op != Op::Sample) continue;
            const std::size_t in = static_cast<std::size_t>(f.samples[static_cast<std::size_t>(I.imm)].input);
            InputAccess& a = out[in];
            // Filtered reads (real positions) cover a footprint around a computed point: unbounded.
            const bool filtered = f.samples[static_cast<std::size_t>(I.imm)].filter != Filter::None;
            if (!f.samples[static_cast<std::size_t>(I.imm)].bounded()) a.sitesBounded = false;
            std::optional<int> dx, dy;
            if (!filtered) {
                dx = offsetFrom(f, I.operands[0], BuiltinVar::X);
                dy = offsetFrom(f, I.operands[1], BuiltinVar::Y);
            }
            const auto df = I.operands.size() > 2 ? offsetFrom(f, I.operands[2], BuiltinVar::Frame) : std::optional<int>(0);
            if (dx && dy) {
                const bool first = !haveOffsets[in];
                a.dxMin = first ? *dx : std::min(a.dxMin, *dx);
                a.dxMax = first ? *dx : std::max(a.dxMax, *dx);
                a.dyMin = first ? *dy : std::min(a.dyMin, *dy);
                a.dyMax = first ? *dy : std::max(a.dyMax, *dy);
                haveOffsets[in] = true;
            } else {
                a.roiBounded = false;
            }
            if (df) {
                if (std::find(a.frameOffsets.begin(), a.frameOffsets.end(), *df) == a.frameOffsets.end())
                    a.frameOffsets.push_back(*df);
            } else {
                if (a.framesBounded) a.unboundedFrameAt = I.loc;
                a.framesBounded = false;
            }
            a.read = true;
        }
    for (InputAccess& a : out) std::sort(a.frameOffsets.begin(), a.frameOffsets.end());
    return out;
}

namespace {

// value = var + [lo, hi] (var -1: just [lo, hi]); lo, hi index RangeAnalysis::pool.
struct Rel {
    int var = -1;
    int lo = -1, hi = -1;
};

class RangeAnalysis {
public:
    explicit RangeAnalysis(const Function& f) : f_(f), idom_(dominators(f)), memo_(f.insts.size()), state_(f.insts.size(), 0) {}

    std::optional<Rel> rel(ValueId v) {
        if (state_[v] == 2) return memo_[v];
        if (state_[v] == 1) return std::nullopt;  // a cycle other than a recognised loop counter
        state_[v] = 1;
        memo_[v] = compute(v);
        state_[v] = 2;
        return memo_[v];
    }

    // Copies the tree under pool[e] into `out`; returns its index there.
    // Stops early (returns 0) once `out` holds more than 4096 nodes; the caller then gives up.
    int copy(int e, std::vector<BoundExpr>& out) const {
        if (out.size() > 4096) return 0;
        BoundExpr n = pool[static_cast<std::size_t>(e)];
        if (n.a >= 0) n.a = copy(n.a, out);
        if (n.b >= 0) n.b = copy(n.b, out);
        out.push_back(n);
        return static_cast<int>(out.size() - 1);
    }

    std::vector<BoundExpr> pool;

private:
    using K = BoundExpr::Kind;
    int node(K k, int a = -1, int b = -1, std::int64_t c = 0) {
        pool.push_back(BoundExpr{k, c, a, b});
        return static_cast<int>(pool.size() - 1);
    }
    bool isInt(ValueId v) const { return f_[v].type == Type::intType(); }
    std::optional<std::int64_t> constInt(ValueId v) const {
        if (f_[v].op != Op::Const || !isInt(v)) return std::nullopt;
        return static_cast<std::int64_t>(f_.constants[static_cast<std::size_t>(f_[v].imm)]);
    }
    bool dominates(BlockId a, BlockId b) const {
        for (;;) {
            if (b == a) return true;
            if (b == 0 || idom_[b] == kNone) return false;
            b = idom_[b];
        }
    }
    static std::optional<Rel> sameVar(const std::optional<Rel>& a, const std::optional<Rel>& b) {
        if (!a || !b || a->var != b->var) return std::nullopt;
        return a;
    }

    std::optional<Rel> compute(ValueId v) {
        const Inst& I = f_[v];
        if (!isInt(v)) return std::nullopt;
        switch (I.op) {
        case Op::Const: {
            const int c = node(K::Const, -1, -1, *constInt(v));
            return Rel{-1, c, c};
        }
        case Op::Builtin: {
            const auto b = static_cast<BuiltinVar>(I.imm);
            if (b == BuiltinVar::Width || b == BuiltinVar::Height) {
                const int c = node(b == BuiltinVar::Width ? K::Width : K::Height);
                return Rel{-1, c, c};
            }
            const int z = node(K::Const);
            return Rel{I.imm, z, z};  // x, y, frame: the variable itself
        }
        case Op::Uniform: {
            if (!I.operands.empty()) return std::nullopt;  // array elements: not tracked
            const int u = node(K::Uniform, -1, -1, I.imm);
            return Rel{-1, u, u};
        }
        case Op::Add: {
            const auto a = rel(I.operands[0]), b = rel(I.operands[1]);
            if (!a || !b || (a->var >= 0 && b->var >= 0)) return std::nullopt;
            return Rel{std::max(a->var, b->var), node(K::Add, a->lo, b->lo), node(K::Add, a->hi, b->hi)};
        }
        case Op::Sub: {
            const auto a = rel(I.operands[0]), b = rel(I.operands[1]);
            if (!a || !b || b->var >= 0) return std::nullopt;
            return Rel{a->var, node(K::Add, a->lo, node(K::Neg, b->hi)), node(K::Add, a->hi, node(K::Neg, b->lo))};
        }
        case Op::Neg: {
            const auto a = rel(I.operands[0]);
            if (!a || a->var >= 0) return std::nullopt;
            return Rel{-1, node(K::Neg, a->hi), node(K::Neg, a->lo)};
        }
        case Op::Mul: {
            auto k = constInt(I.operands[1]);
            ValueId o = I.operands[0];
            if (!k) {
                k = constInt(I.operands[0]);
                o = I.operands[1];
            }
            if (!k || *k > (1 << 30) || *k < -(1 << 30)) return std::nullopt;
            const auto a = rel(o);
            if (!a || a->var >= 0) return std::nullopt;
            if (*k >= 0) return Rel{-1, node(K::Mul, a->lo, -1, *k), node(K::Mul, a->hi, -1, *k)};
            return Rel{-1, node(K::Mul, a->hi, -1, *k), node(K::Mul, a->lo, -1, *k)};
        }
        case Op::Select: {
            const auto a = sameVar(rel(I.operands[1]), rel(I.operands[2]));
            if (!a) return std::nullopt;
            const auto b = rel(I.operands[2]);
            return Rel{a->var, node(K::Min, a->lo, b->lo), node(K::Max, a->hi, b->hi)};
        }
        case Op::Call: {
            const auto fn = static_cast<BuiltinFn>(I.imm);
            if (fn == BuiltinFn::Min || fn == BuiltinFn::Max) {
                const auto a = sameVar(rel(I.operands[0]), rel(I.operands[1]));
                if (!a) return std::nullopt;
                const auto b = rel(I.operands[1]);
                const K k = fn == BuiltinFn::Min ? K::Min : K::Max;
                return Rel{a->var, node(k, a->lo, b->lo), node(k, a->hi, b->hi)};
            }
            if (fn == BuiltinFn::Clamp) {  // min(max(v, lo), hi)
                const auto v0 = rel(I.operands[0]), lo = rel(I.operands[1]), hi = rel(I.operands[2]);
                if (!sameVar(v0, lo) || !sameVar(v0, hi)) return std::nullopt;
                return Rel{v0->var, node(K::Min, node(K::Max, v0->lo, lo->lo), hi->lo), node(K::Min, node(K::Max, v0->hi, lo->hi), hi->hi)};
            }
            return std::nullopt;
        }
        case Op::Phi: return phi(v);
        default: return std::nullopt;
        }
    }

    std::optional<Rel> phi(ValueId v) {
        const Inst& I = f_[v];
        const BlockId b = I.block;
        const Block& B = f_.blocks[b];
        bool header = false;
        for (BlockId p : B.preds) header = header || dominates(b, p);
        if (!header) {  // a join: the union
            std::optional<Rel> r;
            for (ValueId o : I.operands) {
                const auto a = rel(o);
                if (!a || (r && a->var != r->var)) return std::nullopt;
                r = r ? Rel{r->var, node(K::Min, r->lo, a->lo), node(K::Max, r->hi, a->hi)} : a;
            }
            return r;
        }
        // A loop counter: [init, back] with back = v +- constant, tested against a bound in the header.
        if (I.operands.size() != 2) return std::nullopt;
        const bool firstIsBack = dominates(b, B.preds[0]);
        if (firstIsBack == dominates(b, B.preds[1])) return std::nullopt;
        const ValueId init = I.operands[firstIsBack ? 1 : 0], back = I.operands[firstIsBack ? 0 : 1];
        const Inst& Bk = f_[back];
        std::optional<std::int64_t> step;
        if (Bk.op == Op::Add && Bk.operands[0] == v) step = constInt(Bk.operands[1]);
        else if (Bk.op == Op::Add && Bk.operands[1] == v) step = constInt(Bk.operands[0]);
        else if (Bk.op == Op::Sub && Bk.operands[0] == v) {
            step = constInt(Bk.operands[1]);
            if (step) step = -*step;
        }
        if (!step || *step == 0 || *step > (1 << 20) || *step < -(1 << 20) || Bk.block == b) return std::nullopt;
        // The header's test: `v rel k`, and which branch stays in the loop.
        const Inst& T = f_.terminator(b);
        if (T.op != Op::CondBr) return std::nullopt;
        const Inst& C = f_[T.operands[0]];
        Op rel0 = C.op;
        if (rel0 != Op::Lt && rel0 != Op::Le && rel0 != Op::Gt && rel0 != Op::Ge) return std::nullopt;
        ValueId k;
        if (C.operands[0] == v) {
            k = C.operands[1];
        } else if (C.operands[1] == v) {  // k rel v  ==  v rel' k
            k = C.operands[0];
            rel0 = rel0 == Op::Lt ? Op::Gt : rel0 == Op::Le ? Op::Ge : rel0 == Op::Gt ? Op::Lt : Op::Le;
        } else {
            return std::nullopt;
        }
        // The increment must happen only after the test passed: its block is dominated by the
        // successor that stays in the loop (and isn't the header).
        if (T.target[0] != b && dominates(T.target[0], Bk.block)) {
            // stays when the test is true
        } else if (T.target[1] != b && dominates(T.target[1], Bk.block)) {
            rel0 = rel0 == Op::Lt ? Op::Ge : rel0 == Op::Le ? Op::Gt : rel0 == Op::Gt ? Op::Le : Op::Lt;  // stays when false
        } else {
            return std::nullopt;
        }
        const auto ri = rel(init), rk = rel(k);
        if (!ri || !rk || ri->var != rk->var) return std::nullopt;
        const int s = node(K::Const, -1, -1, *step);
        if (*step > 0 && (rel0 == Op::Lt || rel0 == Op::Le)) {
            const int last = rel0 == Op::Lt ? node(K::Add, rk->hi, node(K::Const, -1, -1, -1)) : rk->hi;  // the largest value that passes
            return Rel{ri->var, ri->lo, node(K::Max, ri->hi, node(K::Add, last, s))};
        }
        if (*step < 0 && (rel0 == Op::Gt || rel0 == Op::Ge)) {
            const int last = rel0 == Op::Gt ? node(K::Add, rk->lo, node(K::Const, -1, -1, 1)) : rk->lo;  // the smallest value that passes
            return Rel{ri->var, node(K::Min, ri->lo, node(K::Add, last, s)), ri->hi};
        }
        return std::nullopt;
    }

    const Function& f_;
    std::vector<BlockId> idom_;
    std::vector<std::optional<Rel>> memo_;
    std::vector<std::uint8_t> state_;  // 0 new, 1 in progress, 2 done
};

}  // namespace

void analyzeRanges(Function& f) {
    RangeAnalysis ra(f);
    for (const Block& B : f.blocks)
        for (ValueId v : B.insts) {
            const Inst& I = f[v];
            if (I.op != Op::Sample) continue;
            SampleRef& ref = f.samples[static_cast<std::size_t>(I.imm)];
            ref.bounds.clear();
            ref.dxLo = ref.dxHi = ref.dyLo = ref.dyHi = -1;
            if (ref.filter != Filter::None) continue;
            const auto rx = ra.rel(I.operands[0]), ry = ra.rel(I.operands[1]);
            if (!rx || rx->var != static_cast<int>(BuiltinVar::X) || !ry || ry->var != static_cast<int>(BuiltinVar::Y)) continue;
            const auto df = I.operands.size() > 2 ? offsetFrom(f, I.operands[2], BuiltinVar::Frame) : std::optional<int>(0);
            if (!df) continue;
            ref.frameOffset = *df;
            ref.dxLo = ra.copy(rx->lo, ref.bounds);
            ref.dxHi = ra.copy(rx->hi, ref.bounds);
            ref.dyLo = ra.copy(ry->lo, ref.bounds);
            ref.dyHi = ra.copy(ry->hi, ref.bounds);
            if (ref.bounds.size() > 4096) {  // shared subtrees copied out: give up rather than grow
                ref.bounds.clear();
                ref.dxLo = ref.dxHi = ref.dyLo = ref.dyHi = -1;
            }
        }
}

}  // namespace tc::expr
