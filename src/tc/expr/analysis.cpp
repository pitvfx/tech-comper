#include "tc/expr/analysis.h"

#include <algorithm>
#include <functional>
#include <cmath>
#include <set>
#include <map>
#include <optional>

#include "tc/expr/filters.h"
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
                case Op::Load:   // local arrays are per pixel
                case Op::Store:
                case Op::Reduce:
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
    // min / max of two exact offsets is the min / max of the offsets (a declared radius's clamp).
    if (I.op == Op::Call && I.type == Type::intType() && I.operands.size() == 2 &&
        (static_cast<BuiltinFn>(I.imm) == BuiltinFn::Min || static_cast<BuiltinFn>(I.imm) == BuiltinFn::Max)) {
        const auto a = offsetFrom(f, I.operands[0], which), b = offsetFrom(f, I.operands[1], which);
        if (!a || !b) return std::nullopt;
        return static_cast<BuiltinFn>(I.imm) == BuiltinFn::Min ? std::min(*a, *b) : std::max(*a, *b);
    }
    if ((I.op != Op::Add && I.op != Op::Sub) || I.type != Type::intType()) return std::nullopt;
    const ValueId a = I.operands[0], b = I.operands[1];
    if (isVar(a))
        if (auto c = constInt(b)) return I.op == Op::Add ? *c : -*c;
    if (I.op == Op::Add && isVar(b))
        if (auto c = constInt(a)) return *c;
    return std::nullopt;
}

}  // namespace

std::optional<int> exactFrameOffset(const ir::Function& f, ir::ValueId v) { return offsetFrom(f, v, BuiltinVar::Frame); }

namespace {

// `v` is a frame given by int params: frame +- u, u + frame, u alone, or a select of such frames
// (or of exact offsets, collected into `offsets`). False otherwise.
bool frameRefsOf(const Function& f, ValueId v, std::vector<InputAccess::FrameRef>& refs, std::vector<int>& offsets, int depth = 0) {
    if (depth > 8) return false;
    if (const auto c = offsetFrom(f, v, BuiltinVar::Frame)) {
        offsets.push_back(*c);
        return true;
    }
    const Inst& I = f[v];
    auto intUniform = [&](ValueId x) -> int {
        const Inst& u = f[x];
        return u.op == Op::Uniform && u.operands.empty() && u.type == Type::intType() ? u.imm : -1;
    };
    auto isFrame = [&](ValueId x) { return f[x].op == Op::Builtin && f[x].imm == static_cast<int>(BuiltinVar::Frame); };
    if (const int u = intUniform(v); u >= 0) {
        refs.push_back({u, 1, true});
        return true;
    }
    if (I.op == Op::Select && I.operands.size() == 3)
        return frameRefsOf(f, I.operands[1], refs, offsets, depth + 1) && frameRefsOf(f, I.operands[2], refs, offsets, depth + 1);
    if ((I.op == Op::Add || I.op == Op::Sub) && I.type == Type::intType()) {
        const ValueId a = I.operands[0], b = I.operands[1];
        if (isFrame(a))
            if (const int u = intUniform(b); u >= 0) {
                refs.push_back({u, I.op == Op::Add ? 1 : -1, false});
                return true;
            }
        if (I.op == Op::Add && isFrame(b))
            if (const int u = intUniform(a); u >= 0) {
                refs.push_back({u, 1, false});
                return true;
            }
    }
    return false;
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
            std::vector<InputAccess::FrameRef> refs;
            std::vector<int> offsets;
            if (df) offsets.push_back(*df);
            if (df || frameRefsOf(f, I.operands[2], refs, offsets)) {
                for (int o : offsets)
                    if (std::find(a.frameOffsets.begin(), a.frameOffsets.end(), o) == a.frameOffsets.end()) a.frameOffsets.push_back(o);
                for (const InputAccess::FrameRef& r : refs)
                    if (std::find(a.frameRefs.begin(), a.frameRefs.end(), r) == a.frameRefs.end()) a.frameRefs.push_back(r);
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

// value = var + [lo, hi] (var -1: just [lo, hi]); lo, hi index RangeAnalysis::pool, or kInf:
// unbounded on that side (-infinity for lo, +infinity for hi).
constexpr int kInf = -2;
struct Rel {
    int var = -1;
    int lo = kInf, hi = kInf;
};

// Ranges of int values as seen at a block: a loop counter inside its loop's body has passed the
// loop's test there (`j <= r`), so it is tighter than its range anywhere (which includes the exit
// value). Values the analysis can't follow are unbounded (not a failure: min(v, K) is still at
// most K, max(v, K) at least K).
class RangeAnalysis {
public:
    explicit RangeAnalysis(const Function& f) : f_(f), idom_(dominators(f)) {}

    Rel rel(ValueId v, BlockId at) {
        const auto key = std::make_pair(v, at);
        if (auto it = memo_.find(key); it != memo_.end()) return it->second;
        if (busy_.count(key)) return Rel{};  // a cycle other than a recognised loop counter
        busy_.insert(key);
        const Rel r = compute(v, at);
        busy_.erase(key);
        memo_[key] = r;
        return r;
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
    int addConst(int e, std::int64_t c) { return add(e, cst(c)); }

private:
    using K = BoundExpr::Kind;
    int node(K k, int a = -1, int b = -1, std::int64_t c = 0) {
        pool.push_back(BoundExpr{k, c, a, b});
        return static_cast<int>(pool.size() - 1);
    }
    // Bound arithmetic with kInf: sums and products stay unbounded; a minimum as an upper bound
    // (or a maximum as a lower bound) keeps the bounded side ("Keep"), the other way it is
    // unbounded if either is ("Any").
    int add(int a, int b) { return a == kInf || b == kInf ? kInf : node(K::Add, a, b); }
    int neg(int a) { return a == kInf ? kInf : node(K::Neg, a); }
    int mul(int a, std::int64_t k) { return a == kInf ? kInf : node(K::Mul, a, -1, k); }
    int cst(std::int64_t c) { return node(K::Const, -1, -1, c); }
    int minAny(int a, int b) { return a == kInf || b == kInf ? kInf : node(K::Min, a, b); }
    int maxAny(int a, int b) { return a == kInf || b == kInf ? kInf : node(K::Max, a, b); }
    int minKeep(int a, int b) { return a == kInf ? b : b == kInf ? a : node(K::Min, a, b); }
    int maxKeep(int a, int b) { return a == kInf ? b : b == kInf ? a : node(K::Max, a, b); }

    bool isInt(ValueId v) const { return f_[v].type == Type::intType(); }
    // Real scalars (filtered reads' positions) are bounded by integers: lo <= v - var <= hi.
    bool isRealScalar(ValueId v) const { return f_[v].type.isReal() && f_[v].type.components() == 1; }
    // floor / ceil of a real uniform's component (a knob), per call.
    int uniformBound(const Inst& U, int comp, bool ceil) {
        const int n = node(ceil ? K::UniformCeil : K::UniformFloor, -1, -1, U.imm);
        pool[static_cast<std::size_t>(n)].comp = static_cast<std::int16_t>(comp);
        pool[static_cast<std::size_t>(n)].dbl = U.type.scalar == Scalar::Double;
        return n;
    }
    std::optional<std::int64_t> constInt(ValueId v) const {
        if (f_[v].op == Op::Neg && isInt(v)) {  // -4 (a negated literal)
            const auto c = constInt(f_[v].operands[0]);
            if (c) return -*c;
            return std::nullopt;
        }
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
    // Two ranges combined need the same variable (x + .. with x + ..); otherwise unknown.
    static bool sameVar(const Rel& a, const Rel& b) { return a.var == b.var; }
    // A value unbounded on both sides is any value, relative to any variable: min / max / clamp
    // give it the others' variable (min(int(mv.x), x + 4) is at most x + 4).
    static void adopt(std::initializer_list<Rel*> rs) {
        int var = -2;
        for (Rel* r : rs)
            if (r->lo != kInf || r->hi != kInf) {
                if (var != -2 && var != r->var) return;
                var = r->var;
            }
        if (var == -2) return;
        for (Rel* r : rs) r->var = var;
    }
    int quot(int a, std::int64_t k) { return a == kInf ? kInf : node(K::Div, a, -1, k); }
    // a / k and a % k for a constant k (int division truncates; % has the sign of a, |a % k| < |k|).
    Rel divide(const Rel& a, std::int64_t k) {
        if (k == 0) {  // gives 0
            const int z = cst(0);
            return Rel{-1, z, z};
        }
        if (a.var >= 0 || k < -(1 << 30) || k > (1 << 30)) return Rel{};
        if (k > 0) return Rel{-1, quot(a.lo, k), quot(a.hi, k)};
        return Rel{-1, quot(a.hi, k), quot(a.lo, k)};
    }
    Rel remainder(const Rel& a, std::int64_t k) {
        if (k == 0 || k < -(1 << 30) || k > (1 << 30)) {
            const int z = cst(0);
            return k == 0 ? Rel{-1, z, z} : Rel{};
        }
        const std::int64_t m = k < 0 ? -k : k;
        if (a.var >= 0) return Rel{-1, cst(1 - m), cst(m - 1)};
        // [min(0, max(lo, 1 - m)), max(0, min(hi, m - 1))]
        return Rel{-1, node(K::Min, cst(0), maxKeep(a.lo, cst(1 - m))), node(K::Max, cst(0), minKeep(a.hi, cst(m - 1)))};
    }
    Rel minMaxClamp(BuiltinFn fn, const Inst& I, BlockId at) {
        if (fn == BuiltinFn::Min || fn == BuiltinFn::Max) {
            Rel a = rel(I.operands[0], at), b = rel(I.operands[1], at);
            adopt({&a, &b});
            if (!sameVar(a, b)) return Rel{};
            if (fn == BuiltinFn::Min) return Rel{a.var, minAny(a.lo, b.lo), minKeep(a.hi, b.hi)};
            return Rel{a.var, maxKeep(a.lo, b.lo), maxAny(a.hi, b.hi)};
        }
        // clamp(v, lo, hi) = min(max(v, lo), hi)
        Rel v0 = rel(I.operands[0], at), lo = rel(I.operands[1], at), hi = rel(I.operands[2], at);
        adopt({&v0, &lo, &hi});
        if (!sameVar(v0, lo) || !sameVar(v0, hi)) return Rel{};
        return Rel{v0.var, minAny(maxKeep(v0.lo, lo.lo), hi.lo), minKeep(maxAny(v0.hi, lo.hi), hi.hi)};
    }

    Rel compute(ValueId v, BlockId at) {
        const Inst& I = f_[v];
        if (I.op == Op::Load) return stored(I.imm);
        if (isRealScalar(v)) return computeReal(v, at);
        if (!isInt(v)) return Rel{};
        switch (I.op) {
        case Op::Const: {
            const int c = cst(*constInt(v));
            return Rel{-1, c, c};
        }
        case Op::Builtin: {
            const auto b = static_cast<BuiltinVar>(I.imm);
            if (b == BuiltinVar::Width || b == BuiltinVar::Height) {
                const int c = node(b == BuiltinVar::Width ? K::Width : K::Height);
                return Rel{-1, c, c};
            }
            if (b == BuiltinVar::FormatWidth || b == BuiltinVar::FormatHeight) return Rel{};  // not tracked
            const int z = cst(0);
            return Rel{I.imm, z, z};  // x, y, frame: the variable itself
        }
        case Op::Uniform: {
            if (!I.operands.empty()) return Rel{};  // array elements: not tracked
            const int u = node(K::Uniform, -1, -1, I.imm);
            return Rel{-1, u, u};
        }
        case Op::Add: {
            const Rel a = rel(I.operands[0], at), b = rel(I.operands[1], at);
            if (a.var >= 0 && b.var >= 0) return Rel{};
            return Rel{std::max(a.var, b.var), add(a.lo, b.lo), add(a.hi, b.hi)};
        }
        case Op::Sub: {
            const Rel a = rel(I.operands[0], at), b = rel(I.operands[1], at);
            if (b.var >= 0) return Rel{};
            return Rel{a.var, add(a.lo, neg(b.hi)), add(a.hi, neg(b.lo))};
        }
        case Op::Neg: {
            const Rel a = rel(I.operands[0], at);
            if (a.var >= 0) return Rel{};
            return Rel{-1, neg(a.hi), neg(a.lo)};
        }
        case Op::Mul: {
            auto k = constInt(I.operands[1]);
            ValueId o = I.operands[0];
            if (!k) {
                k = constInt(I.operands[0]);
                o = I.operands[1];
            }
            if (!k || *k > (1 << 30) || *k < -(1 << 30)) return Rel{};
            const Rel a = rel(o, at);
            if (a.var >= 0) return Rel{};
            if (*k >= 0) return Rel{-1, mul(a.lo, *k), mul(a.hi, *k)};
            return Rel{-1, mul(a.hi, *k), mul(a.lo, *k)};
        }
        case Op::Div:
        case Op::Mod: {
            const auto k = constInt(I.operands[1]);
            if (!k) return Rel{};
            const Rel a = rel(I.operands[0], at);
            return I.op == Op::Div ? divide(a, *k) : remainder(a, *k);
        }
        case Op::Select: {
            const Rel a = rel(I.operands[1], at), b = rel(I.operands[2], at);
            if (!sameVar(a, b)) return Rel{};
            return Rel{a.var, minAny(a.lo, b.lo), maxAny(a.hi, b.hi)};
        }
        case Op::Call: {
            const auto fn = static_cast<BuiltinFn>(I.imm);
            if (fn == BuiltinFn::Min || fn == BuiltinFn::Max || fn == BuiltinFn::Clamp) return minMaxClamp(fn, I, at);
            if (fn == BuiltinFn::Mod) {  // floored: [0, k - 1] for k > 0, [k + 1, 0] for k < 0, 0 for 0
                const auto k = constInt(I.operands[1]);
                if (!k || *k < -(1 << 30) || *k > (1 << 30)) return Rel{};
                return *k >= 0 ? Rel{-1, cst(0), cst(*k > 0 ? *k - 1 : 0)} : Rel{-1, cst(*k + 1), cst(0)};
            }
            return Rel{};
        }
        case Op::Phi: return phi(v, at);
        default: return Rel{};
        }
    }

    // Real scalars: constants (floor, ceil), real knobs (uniforms and their components), ints
    // converted, conversions between float and double, sums, differences, negations, selects,
    // minima, maxima, clamps, and joins. Integer bounds of reals stay valid through rounding while the
    // values are below 2^24 (exact integers in float); larger ones are rejected per call.
    Rel computeReal(ValueId v, BlockId at) {
        const Inst& I = f_[v];
        switch (I.op) {
        case Op::Const: {
            const double c = f_.constants[static_cast<std::size_t>(I.imm)];
            if (!(std::fabs(c) < double(1 << 22))) return Rel{};  // see UniformFloor
            return Rel{-1, cst(static_cast<std::int64_t>(std::floor(c))), cst(static_cast<std::int64_t>(std::ceil(c)))};
        }
        case Op::Uniform:
            if (!I.operands.empty()) return Rel{};
            return Rel{-1, uniformBound(I, 0, false), uniformBound(I, 0, true)};
        case Op::Extract: {
            if (swizzleCount(I.imm) != 1) return Rel{};
            const Inst& U = f_[I.operands[0]];
            if (U.op != Op::Uniform || !U.operands.empty() || !U.type.isReal()) return Rel{};
            const int k = swizzleIndex(I.imm, 0);
            return Rel{-1, uniformBound(U, k, false), uniformBound(U, k, true)};
        }
        case Op::Convert: {
            const ValueId o = I.operands[0];
            if (isInt(o) || isRealScalar(o)) return rel(o, at);
            return Rel{};
        }
        case Op::Add: {
            const Rel a = rel(I.operands[0], at), b = rel(I.operands[1], at);
            if (a.var >= 0 && b.var >= 0) return Rel{};
            return Rel{std::max(a.var, b.var), add(a.lo, b.lo), add(a.hi, b.hi)};
        }
        case Op::Sub: {
            const Rel a = rel(I.operands[0], at), b = rel(I.operands[1], at);
            if (b.var >= 0) return Rel{};
            return Rel{a.var, add(a.lo, neg(b.hi)), add(a.hi, neg(b.lo))};
        }
        case Op::Neg: {
            const Rel a = rel(I.operands[0], at);
            if (a.var >= 0) return Rel{};
            return Rel{-1, neg(a.hi), neg(a.lo)};
        }
        case Op::Select: {
            const Rel a = rel(I.operands[1], at), b = rel(I.operands[2], at);
            if (!sameVar(a, b)) return Rel{};
            return Rel{a.var, minAny(a.lo, b.lo), maxAny(a.hi, b.hi)};
        }
        case Op::Call: {
            // NaN passes min / max / clamp (GLSL order): filtered reads check NaN positions per
            // pixel, so the bound only has to hold for numbers.
            const auto fn = static_cast<BuiltinFn>(I.imm);
            if (fn != BuiltinFn::Min && fn != BuiltinFn::Max && fn != BuiltinFn::Clamp) return Rel{};
            return minMaxClamp(fn, I, at);
        }
        case Op::Phi: {
            // Joins only (no real loop counters).
            const Block& B = f_.blocks[I.block];
            for (BlockId p : B.preds)
                if (dominates(I.block, p)) return Rel{};
            std::optional<Rel> r;
            for (ValueId o : I.operands) {
                const Rel a = rel(o, at);
                if (r && a.var != r->var) return Rel{};
                r = r ? Rel{r->var, minAny(r->lo, a.lo), maxAny(r->hi, a.hi)} : a;
            }
            return r ? *r : Rel{};
        }
        default: return Rel{};
        }
    }

    // An element of a local array: any value stored into it (every element starts with a store),
    // each as seen where it is stored. Arrays are per pixel, so a value relative to x stays
    // relative to the same x.
    Rel stored(std::int32_t array) {
        std::optional<Rel> r;
        for (ValueId s = 0; s < f_.insts.size(); ++s) {
            const Inst& S = f_[s];
            if (S.op != Op::Store || S.imm != array) continue;
            const Rel a = rel(S.operands[1], S.block);
            if (r && a.var != r->var) return Rel{};
            r = r ? Rel{r->var, minAny(r->lo, a.lo), maxAny(r->hi, a.hi)} : a;
        }
        return r ? *r : Rel{};
    }

    Rel phi(ValueId v, BlockId at) {
        const Inst& I = f_[v];
        const BlockId b = I.block;
        const Block& B = f_.blocks[b];
        bool header = false;
        for (BlockId p : B.preds) header = header || dominates(b, p);
        if (!header) {  // a join: the union
            std::optional<Rel> r;
            for (ValueId o : I.operands) {
                const Rel a = rel(o, at);
                if (r && a.var != r->var) return Rel{};
                r = r ? Rel{r->var, minAny(r->lo, a.lo), maxAny(r->hi, a.hi)} : a;
            }
            return r ? *r : Rel{};
        }
        // A loop counter: [init, back] with back = v +- constant, tested against a bound in the header.
        if (I.operands.size() != 2) return Rel{};
        const bool firstIsBack = dominates(b, B.preds[0]);
        if (firstIsBack == dominates(b, B.preds[1])) return Rel{};
        const ValueId init = I.operands[firstIsBack ? 1 : 0], back = I.operands[firstIsBack ? 0 : 1];
        const Inst& Bk = f_[back];
        // The step: back = v + d with d in [dlo, dhi], constants, through adds and subtracts of
        // constants and joins in the body (2026-11-29: counters changed in the body too, e.g.
        // `if (c) i += 2;` before the loop's ++i). All steps go one way.
        const auto steps = stepsFrom(back, v, b, 0);
        if (!steps || Bk.block == b) return Rel{};
        const auto [dlo, dhi] = *steps;
        if (dlo > (1 << 20) || dhi < -(1 << 20) || (dlo <= 0 && dhi >= 0)) return Rel{};
        const std::optional<std::int64_t> step = dlo > 0 ? dhi : dlo;  // the largest step: what leaving can add
        // The header's test: `v rel k`, and which branch stays in the loop.
        const Inst& T = f_.terminator(b);
        if (T.op != Op::CondBr) return Rel{};
        const Inst& C = f_[T.operands[0]];
        Op rel0 = C.op;
        if (rel0 != Op::Lt && rel0 != Op::Le && rel0 != Op::Gt && rel0 != Op::Ge) return Rel{};
        ValueId k;
        if (C.operands[0] == v) {
            k = C.operands[1];
        } else if (C.operands[1] == v) {  // k rel v  ==  v rel' k
            k = C.operands[0];
            rel0 = rel0 == Op::Lt ? Op::Gt : rel0 == Op::Le ? Op::Ge : rel0 == Op::Gt ? Op::Lt : Op::Le;
        } else {
            return Rel{};
        }
        // The increment must happen only after the test passed: its block is dominated by the
        // successor that stays in the loop (and isn't the header).
        BlockId stay;
        if (T.target[0] != b && dominates(T.target[0], Bk.block)) {
            stay = T.target[0];  // stays when the test is true
        } else if (T.target[1] != b && dominates(T.target[1], Bk.block)) {
            stay = T.target[1];
            rel0 = rel0 == Op::Lt ? Op::Ge : rel0 == Op::Le ? Op::Gt : rel0 == Op::Gt ? Op::Le : Op::Lt;  // stays when false
        } else {
            return Rel{};
        }
        const Rel ri = rel(init, at), rk = rel(k, at);
        if (ri.var != rk.var) return Rel{};
        // Inside the body (blocks the staying edge dominates), v passed the test this iteration.
        const bool inBody = dominates(stay, at);
        const int s = cst(*step);
        if (*step > 0 && (rel0 == Op::Lt || rel0 == Op::Le)) {
            const int last = rel0 == Op::Lt ? add(rk.hi, cst(-1)) : rk.hi;  // the largest value that passes
            if (inBody) return Rel{ri.var, ri.lo, last};
            return Rel{ri.var, ri.lo, maxAny(ri.hi, add(last, s))};
        }
        if (*step < 0 && (rel0 == Op::Gt || rel0 == Op::Ge)) {
            const int last = rel0 == Op::Gt ? add(rk.lo, cst(1)) : rk.lo;  // the smallest value that passes
            if (inBody) return Rel{ri.var, last, ri.hi};
            return Rel{ri.var, minAny(ri.lo, add(last, s)), ri.hi};
        }
        return Rel{};
    }

public:
    // A block in a cycle (it can reach itself).
    bool inLoop(BlockId b) const {
        std::vector<bool> seen(f_.blocks.size(), false);
        std::vector<BlockId> todo;
        auto succ = [&](BlockId x) {
            const Inst& t = f_.terminator(x);
            if (t.op == Op::Br) todo.push_back(t.target[0]);
            else if (t.op == Op::CondBr) todo.push_back(t.target[0]), todo.push_back(t.target[1]);
        };
        succ(b);
        while (!todo.empty()) {
            const BlockId x = todo.back();
            todo.pop_back();
            if (x == b) return true;
            if (seen[x]) continue;
            seen[x] = true;
            succ(x);
        }
        return false;
    }

private:
    // An int that is a constant, or a select between such (cond ? 2 : 4), as [min, max].
    std::optional<std::pair<std::int64_t, std::int64_t>> constSpan(ValueId k, int depth) const {
        if (const auto c = constInt(k)) {
            if (*c > (1 << 20) || *c < -(1 << 20)) return std::nullopt;
            return std::pair<std::int64_t, std::int64_t>{*c, *c};
        }
        const Inst& I = f_[k];
        if (I.op != Op::Select || depth > 8) return std::nullopt;
        const auto a = constSpan(I.operands[1], depth + 1), b = constSpan(I.operands[2], depth + 1);
        if (!a || !b) return std::nullopt;
        return std::pair<std::int64_t, std::int64_t>{std::min(a->first, b->first), std::max(a->second, b->second)};
    }
    // back - v as a constant interval, if back is v plus or minus constants through adds,
    // subtracts and joins (phis of the loop's body, not its header).
    std::optional<std::pair<std::int64_t, std::int64_t>> stepsFrom(ValueId back, ValueId v, BlockId header, int depth) const {
        if (back == v) return std::pair<std::int64_t, std::int64_t>{0, 0};
        if (depth > 32) return std::nullopt;
        const Inst& I = f_[back];
        auto shifted = [&](ValueId a, ValueId k, int sign) -> std::optional<std::pair<std::int64_t, std::int64_t>> {
            const auto c = constSpan(k, 0);
            if (!c) return std::nullopt;
            const auto r = stepsFrom(a, v, header, depth + 1);
            if (!r) return std::nullopt;
            const std::int64_t lo = sign > 0 ? c->first : -c->second, hi = sign > 0 ? c->second : -c->first;
            return std::pair<std::int64_t, std::int64_t>{r->first + lo, r->second + hi};
        };
        switch (I.op) {
        case Op::Add:
            if (auto r = shifted(I.operands[0], I.operands[1], 1)) return r;
            return shifted(I.operands[1], I.operands[0], 1);
        case Op::Sub: return shifted(I.operands[0], I.operands[1], -1);
        case Op::Phi: {
            if (I.block == header) return std::nullopt;
            for (BlockId p : f_.blocks[I.block].preds)
                if (dominates(I.block, p)) return std::nullopt;  // another loop's header
            std::optional<std::pair<std::int64_t, std::int64_t>> r;
            for (ValueId o : I.operands) {
                const auto a = stepsFrom(o, v, header, depth + 1);
                if (!a) return std::nullopt;
                r = r ? std::pair<std::int64_t, std::int64_t>{std::min(r->first, a->first), std::max(r->second, a->second)} : *a;
            }
            return r;
        }
        default: return std::nullopt;
        }
    }

    const Function& f_;
    std::vector<BlockId> idom_;
    std::map<std::pair<ValueId, BlockId>, Rel> memo_;
    std::set<std::pair<ValueId, BlockId>> busy_;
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
            ref.inLoop = ra.inLoop(I.block);
            Rel rx = ra.rel(I.operands[0], I.block), ry = ra.rel(I.operands[1], I.block);
            if (rx.var != static_cast<int>(BuiltinVar::X) || ry.var != static_cast<int>(BuiltinVar::Y)) continue;
            if (rx.lo == kInf || rx.hi == kInf || ry.lo == kInf || ry.hi == kInf) continue;  // unbounded on a side
            const auto df = I.operands.size() > 2 ? offsetFrom(f, I.operands[2], BuiltinVar::Frame) : std::optional<int>(0);
            if (!df) continue;
            if (ref.filter != Filter::None) {
                // p in [x + lo, x + hi]: the taps of an interpolating filter of radius r are
                // floor(p - 0.5) - r + 1 .. floor(p - 0.5) + r, so [lo - r, hi + r - 1]; impulse
                // floor(p): [lo, hi]. One more pixel each side for rounding.
                const int r = filterRadius(ref.filter);
                const std::int64_t below = ref.filter == Filter::Impulse ? 1 : r + 1, above = ref.filter == Filter::Impulse ? 1 : r;
                rx = Rel{rx.var, ra.addConst(rx.lo, -below), ra.addConst(rx.hi, above)};
                ry = Rel{ry.var, ra.addConst(ry.lo, -below), ra.addConst(ry.hi, above)};
            }
            ref.frameOffset = *df;
            ref.dxLo = ra.copy(rx.lo, ref.bounds);
            ref.dxHi = ra.copy(rx.hi, ref.bounds);
            ref.dyLo = ra.copy(ry.lo, ref.bounds);
            ref.dyHi = ra.copy(ry.hi, ref.bounds);
            if (ref.bounds.size() > 4096) {  // shared subtrees copied out: give up rather than grow
                ref.bounds.clear();
                ref.dxLo = ref.dxHi = ref.dyLo = ref.dyHi = -1;
            }
        }
}

namespace {

// A rough cost per instruction (components count): what hoisting saves per pixel and iteration.
int hoistCost(const Function& f, const Inst& I) {
    const int n = std::max(1, I.type.components());
    switch (I.op) {
    case Op::Call: {
        const auto fn = static_cast<BuiltinFn>(I.imm);
        switch (fn) {
        case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: case BuiltinFn::Exp: case BuiltinFn::Log:
        case BuiltinFn::Pow: case BuiltinFn::Atan2: case BuiltinFn::Noise: case BuiltinFn::Fbm: case BuiltinFn::ColorCall:
        case BuiltinFn::PathDraw: case BuiltinFn::PathFill: case BuiltinFn::PathDistance: case BuiltinFn::PathAt:
        case BuiltinFn::PathTangent: case BuiltinFn::PathLength: case BuiltinFn::PathShapes:
        case BuiltinFn::Inverse:
            return 25 * n;
        case BuiltinFn::Sqrt: case BuiltinFn::Normalize: case BuiltinFn::Length: return 8 * n;
        default: return 2 * n;
        }
    }
    case Op::Div: case Op::Mod: return 8 * n;
    case Op::MatMat: return f[I.operands[0]].type.rows * n;
    case Op::MatVec: case Op::VecMat: return 2 * f[I.operands[1]].type.components() * n;
    case Op::Uniform: return 0;  // a load either way
    default: return n;
    }
}

}  // namespace

void analyzeHoisting(Function& f) {
    f.hoisted.clear();
    const std::size_t nb = f.blocks.size();
    if (nb == 0) return;
    const std::vector<BlockId> idom = dominators(f);
    auto dominates = [&](BlockId a, BlockId b) {
        for (;;) {
            if (b == a) return true;
            if (b == 0 || idom[b] == kNone) return false;
            b = idom[b];
        }
    };
    // Natural loops (header -> body blocks).
    std::vector<Loop> loops;
    for (BlockId b = 0; b < nb; ++b)
        for (BlockId h : f.successors(b)) {
            if (!dominates(h, b)) continue;
            auto it = std::find_if(loops.begin(), loops.end(), [&](const Loop& l) { return l.header == h; });
            if (it == loops.end()) {
                loops.push_back({h, std::vector<bool>(nb, false)});
                it = loops.end() - 1;
                it->body[h] = true;
            }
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
    // What the JIT computes once per call: entry-block uniform values (and constants).
    // ... and values computable from those alone (pure, uniform, no phi or read on the way: a
    // loop bound `frame + n` recomputed in the header); the JIT computes them in its prologue.
    std::vector<signed char> computable(f.insts.size(), -1);
    std::function<bool(ValueId)> inPrologue = [&](ValueId v) -> bool {
        if (computable[v] >= 0) return computable[v] != 0;
        const Inst& I = f[v];
        bool ok = I.uniform && I.op != Op::Phi && !isTerminator(I.op) && I.op != Op::Sample && I.op != Op::Splat && I.op != Op::Reduce;
        if (ok && I.block != 0)
            for (ValueId o : I.operands) ok = ok && inPrologue(o);
        computable[v] = ok ? 1 : 0;
        return ok;
    };
    auto constInt = [&](ValueId v) -> std::optional<std::int64_t> {
        const Inst& I = f[v];
        if (I.op != Op::Const || I.type != Type::intType()) return std::nullopt;
        return static_cast<std::int64_t>(f.constants[static_cast<std::size_t>(I.imm)]);
    };
    // Uses, to find roots.
    std::vector<std::vector<ValueId>> users(f.insts.size());
    for (ValueId v = 0; v < f.insts.size(); ++v)
        for (ValueId o : f[v].operands) users[o].push_back(v);

    for (std::size_t li = 0; li < loops.size(); ++li) {
        const Loop& L = loops[li];
        const BlockId h = L.header;
        const Block& H = f.blocks[h];
        // The counter: a uniform int header phi (init from outside, back = phi +- 1 inside).
        const Inst& T = f.terminator(h);
        if (T.op != Op::CondBr) continue;
        for (ValueId p : H.insts) {
            const Inst& P = f[p];
            if (P.op != Op::Phi || !P.uniform || P.type != Type::intType() || P.operands.size() != 2 || H.preds.size() != 2) continue;
            const int backSlot = L.body[H.preds[0]] ? 0 : 1;
            if (L.body[H.preds[1 - backSlot]] || !L.body[H.preds[backSlot]]) continue;
            const ValueId init = P.operands[static_cast<std::size_t>(1 - backSlot)], back = P.operands[static_cast<std::size_t>(backSlot)];
            if (!inPrologue(init)) continue;
            const Inst& Bk = f[back];
            std::optional<std::int64_t> step;
            if (Bk.op == Op::Add && Bk.operands[0] == p) step = constInt(Bk.operands[1]);
            else if (Bk.op == Op::Add && Bk.operands[1] == p) step = constInt(Bk.operands[0]);
            else if (Bk.op == Op::Sub && Bk.operands[0] == p) {
                step = constInt(Bk.operands[1]);
                if (step) step = -*step;
            }
            // Any nonzero constant step up to 2^16: the table has at most 8192 rows, so
            // iteration * step stays inside the int range and (counter - init) / step is exact.
            if (!step || *step == 0 || *step > 65536 || *step < -65536) continue;
            // The header's test: cmp(p, bound) or cmp(bound, p), bound computed once per call.
            const Inst& C = f[T.operands[0]];
            if (C.op != Op::Lt && C.op != Op::Le && C.op != Op::Gt && C.op != Op::Ge && C.op != Op::Ne) continue;
            if (C.block != h) continue;
            const bool left = C.operands[0] == p;
            if (!left && C.operands[1] != p) continue;
            const ValueId bound = C.operands[left ? 1 : 0];
            if (!inPrologue(bound)) continue;
            const bool stayTrue = L.body[T.target[0]] && T.target[0] != h;
            const bool stayFalse = L.body[T.target[1]] && T.target[1] != h;
            if (stayTrue == stayFalse) continue;
            const BlockId stay = stayTrue ? T.target[0] : T.target[1];
            // Hoistable: in this loop, nested loops included (2026-12-07: work that depends only on
            // this counter is the same in every iteration of an inner loop; anything depending on
            // an inner counter isn't, as that counter is no operand allowed here), past the test
            // (blocks the staying edge dominates), uniform, pure, operands hoistable / the counter /
            // computed once.
            std::vector<char> hoist(f.insts.size(), 0);
            std::vector<ValueId> insts;
            for (BlockId b = 0; b < nb; ++b) {  // RPO: definitions before uses
                if (!L.body[b] || b == h || !dominates(stay, b)) continue;
                for (ValueId v : f.blocks[b].insts) {
                    const Inst& I = f[v];
                    if (!I.uniform || v == back || I.op == Op::Phi || I.op == Op::Sample || I.op == Op::Splat || I.op == Op::Reduce || isTerminator(I.op)) continue;
                    if (I.op == Op::Const || I.op == Op::Builtin) continue;
                    bool ok = true;
                    for (ValueId o : I.operands) ok = ok && (o == p || hoist[o] || inPrologue(o));
                    if (!ok) continue;
                    hoist[v] = 1;
                    insts.push_back(v);
                }
            }
            if (insts.empty()) continue;
            // Roots: hoisted values used by anything that isn't hoisted (or by phis).
            std::vector<ValueId> roots;
            int saved = 0, rootComps = 0;
            for (ValueId v : insts) {
                saved += hoistCost(f, f[v]);
                bool root = false;
                for (ValueId u : users[v]) root = root || !hoist[u];
                if (root) {
                    roots.push_back(v);
                    rootComps += f[v].type.components();
                }
            }
            // Worth it: the work saved clearly exceeds the loads (one per root component).
            if (roots.empty() || saved < 2 * rootComps + 16 || rootComps > 64) continue;
            HoistedLoop hl;
            hl.header = h;
            hl.counter = p;
            hl.init = init;
            hl.bound = bound;
            hl.test = T.operands[0];
            hl.step = static_cast<int>(*step);
            hl.stayOn = stayTrue;
            hl.insts = std::move(insts);
            hl.roots = std::move(roots);
            f.hoisted.push_back(std::move(hl));
            break;  // one counter per loop
        }
    }
}

}  // namespace tc::expr

