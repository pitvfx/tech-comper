#include "tc/expr/interpreter.h"

#include <stdexcept>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

#include "tc/expr/host.h"
#include "tc/expr/color_math.h"
#include "tc/expr/matrix.h"
#include "tc/expr/noise.h"
#include "tc/expr/own_math.h"
#include "tc/expr/path.h"

namespace tc::expr {

using ir::Op;

namespace {

// The DSL's own math (own_math.h, as the JIT), floats and doubles.
inline float mathSin(float x) { return ownSinF(x); }
inline float mathCos(float x) { return ownCosF(x); }
inline float mathTan(float x) { return ownTanF(x); }
inline float mathExp(float x) { return ownExpF(x); }
inline float mathLog(float x) { return ownLogF(x); }
inline float mathPow(float x, float y) { return ownPowF(x, y); }
inline float mathAtan2(float y, float x) { return ownAtan2F(y, x); }
inline double mathSin(double x) { return ownSinD(x); }
inline double mathCos(double x) { return ownCosD(x); }
inline double mathTan(double x) { return ownTanD(x); }
inline double mathExp(double x) { return ownExpD(x); }
inline double mathLog(double x) { return ownLogD(x); }
inline double mathPow(double x, double y) { return ownPowD(x, y); }
inline double mathAtan2(double y, double x) { return ownAtan2D(y, x); }

// One component of a value. Floats stay floats (float math is done in float, never promoted).
union Slot {
    std::int32_t i;
    float f;
    double d;
};

template <class T> T get(const Slot& s);
template <> inline std::int32_t get(const Slot& s) { return s.i; }
template <> inline float get(const Slot& s) { return s.f; }
template <> inline double get(const Slot& s) { return s.d; }
inline void put(Slot& s, std::int32_t v) { s.i = v; }
inline void put(Slot& s, float v) { s.f = v; }
inline void put(Slot& s, double v) { s.d = v; }

// Saturating real -> int (C++ leaves out-of-range conversion undefined).
template <class R>
std::int32_t toInt(R v) {
    if (!(v == v)) return 0;  // NaN
    if (v >= static_cast<R>(2147483647.0)) return std::numeric_limits<std::int32_t>::max();
    if (v <= static_cast<R>(-2147483648.0)) return std::numeric_limits<std::int32_t>::min();
    return static_cast<std::int32_t>(v);
}

Slot convertComponent(Slot s, Scalar from, Scalar to) {
    Slot r{};
    double v = 0;
    switch (from) {
    case Scalar::Bool:
    case Scalar::Int: v = s.i; break;
    case Scalar::Float: v = s.f; break;
    case Scalar::Double: v = s.d; break;
    default: break;
    }
    switch (to) {
    case Scalar::Bool: r.i = v != 0; break;
    case Scalar::Int:
        if (from == Scalar::Float) r.i = toInt(s.f);
        else if (from == Scalar::Double) r.i = toInt(s.d);
        else r.i = s.i;
        break;
    case Scalar::Float: r.f = from == Scalar::Float ? s.f : static_cast<float>(v); break;
    case Scalar::Double: r.d = v; break;  // exact from int, float and double
    default: break;
    }
    return r;
}

// Integer arithmetic wraps (two's complement) instead of being undefined on overflow.
inline std::int32_t wrapAdd(std::int32_t a, std::int32_t b) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) + static_cast<std::uint32_t>(b)); }
inline std::int32_t wrapSub(std::int32_t a, std::int32_t b) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) - static_cast<std::uint32_t>(b)); }
inline std::int32_t wrapMul(std::int32_t a, std::int32_t b) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) * static_cast<std::uint32_t>(b)); }
inline std::int32_t safeDiv(std::int32_t a, std::int32_t b) {
    if (b == 0) return 0;
    if (b == -1) return wrapSub(0, a);  // INT_MIN / -1
    return a / b;
}
inline std::int32_t safeMod(std::int32_t a, std::int32_t b) { return (b == 0 || b == -1) ? 0 : a % b; }

template <class T>
void arith(Op op, Slot* d, const Slot* a, const Slot* b, int n) {
    for (int i = 0; i < n; ++i) {
        const T x = get<T>(a[i]), y = get<T>(b[i]);
        T r{};
        if constexpr (std::is_same_v<T, std::int32_t>) {
            switch (op) {
            case Op::Add: r = wrapAdd(x, y); break;
            case Op::Sub: r = wrapSub(x, y); break;
            case Op::Mul: r = wrapMul(x, y); break;
            case Op::Div: r = safeDiv(x, y); break;
            case Op::Mod: r = safeMod(x, y); break;
            default: break;
            }
        } else {
            switch (op) {
            case Op::Add: r = x + y; break;
            case Op::Sub: r = x - y; break;
            case Op::Mul: r = x * y; break;
            case Op::Div: r = x / y; break;
            default: break;
            }
        }
        put(d[i], r);
    }
}

template <class T>
bool compare(Op op, const Slot& a, const Slot& b) {
    const T x = get<T>(a), y = get<T>(b);
    switch (op) {
    case Op::Eq: return x == y;
    case Op::Ne: return x != y;
    case Op::Lt: return x < y;
    case Op::Le: return x <= y;
    case Op::Gt: return x > y;
    case Op::Ge: return x >= y;
    default: return false;
    }
}

// Row-major N x N products (N = 3 or 4), summed left to right: ((a0*b0 + a1*b1) + a2*b2) + ...
template <class T>
void matvec(Slot* d, const Slot* m, const Slot* v, int n) {
    for (int r = 0; r < n; ++r) {
        T s = get<T>(m[r * n]) * get<T>(v[0]);
        for (int k = 1; k < n; ++k) s = s + get<T>(m[r * n + k]) * get<T>(v[k]);
        put(d[r], s);
    }
}
template <class T>
void vecmat(Slot* d, const Slot* v, const Slot* m, int n) {
    for (int c = 0; c < n; ++c) {
        T s = get<T>(v[0]) * get<T>(m[c]);
        for (int k = 1; k < n; ++k) s = s + get<T>(v[k]) * get<T>(m[k * n + c]);
        put(d[c], s);
    }
}
template <class T>
void matmat(Slot* d, const Slot* a, const Slot* b, int n) {
    for (int r = 0; r < n; ++r)
        for (int c = 0; c < n; ++c) {
            T s = get<T>(a[r * n]) * get<T>(b[c]);
            for (int k = 1; k < n; ++k) s = s + get<T>(a[r * n + k]) * get<T>(b[k * n + c]);
            put(d[r * n + c], s);
        }
}
int matrixSize(int comps) { return comps == 16 ? 4 : 3; }

template <class T>
T dotN(const Slot* a, const Slot* b, int n) {
    T s = get<T>(a[0]) * get<T>(b[0]);
    for (int i = 1; i < n; ++i) s = s + get<T>(a[i]) * get<T>(b[i]);
    return s;
}

template <class T>
void call(BuiltinFn fn, Slot* d, const Slot* const* args, int n, int argComps) {
    const Slot *a = args[0], *b = args[1], *c = args[2];
    using std::sqrt;
    switch (fn) {
    case BuiltinFn::Dot: put(d[0], dotN<T>(a, b, argComps)); return;
    case BuiltinFn::Length: put(d[0], static_cast<T>(sqrt(dotN<T>(a, a, argComps)))); return;
    case BuiltinFn::Normalize: {
        const T len = static_cast<T>(sqrt(dotN<T>(a, a, argComps)));
        for (int i = 0; i < n; ++i) put(d[i], get<T>(a[i]) / len);
        return;
    }
    case BuiltinFn::Cross: {
        const T a0 = get<T>(a[0]), a1 = get<T>(a[1]), a2 = get<T>(a[2]);
        const T b0 = get<T>(b[0]), b1 = get<T>(b[1]), b2 = get<T>(b[2]);
        put(d[0], a1 * b2 - a2 * b1);
        put(d[1], a2 * b0 - a0 * b2);
        put(d[2], a0 * b1 - a1 * b0);
        return;
    }
    case BuiltinFn::Transpose: {
        const int m = matrixSize(n);
        for (int r = 0; r < m; ++r)
            for (int k = 0; k < m; ++k) d[r * m + k] = a[k * m + r];
        return;
    }
    case BuiltinFn::Inverse:
        if constexpr (std::is_floating_point_v<T>) {
            T m[16];
            for (int i = 0; i < n; ++i) m[i] = get<T>(a[i]);
            if constexpr (std::is_same_v<T, float>) inverseF(m, matrixSize(n));
            else inverseD(m, matrixSize(n));
            for (int i = 0; i < n; ++i) put(d[i], m[i]);
        }
        return;
    default: break;
    }
    for (int i = 0; i < n; ++i) {
        const T x = get<T>(a[i]);
        T r{};
        if constexpr (std::is_same_v<T, std::int32_t>) {
            switch (fn) {
            case BuiltinFn::Abs: r = x < 0 ? wrapSub(0, x) : x; break;
            case BuiltinFn::Min: r = std::min(x, get<T>(b[i])); break;
            case BuiltinFn::Max: r = std::max(x, get<T>(b[i])); break;
            case BuiltinFn::Clamp: r = std::min(std::max(x, get<T>(b[i])), get<T>(c[i])); break;
            case BuiltinFn::Sign: r = x > 0 ? 1 : (x < 0 ? -1 : 0); break;
            case BuiltinFn::Mod: {  // floored: the sign of y (y = 0 gives 0, as %)
                const T y = get<T>(b[i]);
                r = safeMod(x, y);
                if (r != 0 && (r < 0) != (y < 0)) r = wrapAdd(r, y);
                break;
            }
            default: break;
            }
        } else {
            switch (fn) {
            case BuiltinFn::Sin: r = mathSin(x); break;
            case BuiltinFn::Cos: r = mathCos(x); break;
            case BuiltinFn::Tan: r = mathTan(x); break;
            case BuiltinFn::Sqrt: r = std::sqrt(x); break;
            case BuiltinFn::Exp: r = mathExp(x); break;
            case BuiltinFn::Log: r = mathLog(x); break;
            case BuiltinFn::Floor: r = std::floor(x); break;
            case BuiltinFn::Ceil: r = std::ceil(x); break;
            case BuiltinFn::Abs: r = std::fabs(x); break;
            case BuiltinFn::Atan2: r = mathAtan2(x, get<T>(b[i])); break;
            case BuiltinFn::Pow: r = mathPow(x, get<T>(b[i])); break;
            // GLSL semantics: min(x, y) = y < x ? y : x, clamp = min(max(x, lo), hi).
            case BuiltinFn::Min: r = get<T>(b[i]) < x ? get<T>(b[i]) : x; break;
            case BuiltinFn::Max: r = x < get<T>(b[i]) ? get<T>(b[i]) : x; break;
            case BuiltinFn::Clamp: {
                const T lo = x < get<T>(b[i]) ? get<T>(b[i]) : x;
                r = get<T>(c[i]) < lo ? get<T>(c[i]) : lo;
                break;
            }
            // GLSL definitions, in this exact order (the JIT matches them).
            case BuiltinFn::Fract: r = x - std::floor(x); break;
            case BuiltinFn::Sign: r = x > T(0) ? T(1) : (x < T(0) ? T(-1) : T(0)); break;
            case BuiltinFn::Step: r = get<T>(b[i]) < x ? T(0) : T(1); break;  // step(edge, v)
            case BuiltinFn::Mod: {
                const T y = get<T>(b[i]);
                r = x - y * std::floor(x / y);
                break;
            }
            case BuiltinFn::Lerp:
            case BuiltinFn::Mix: r = x + (get<T>(b[i]) - x) * get<T>(c[i]); break;
            case BuiltinFn::Smoothstep: {  // smoothstep(e0, e1, v); e0 == e1 is step(e1, v)
                const T e1 = get<T>(b[i]), v = get<T>(c[i]);
                if (x == e1) {
                    r = v < e1 ? T(0) : T(1);
                    break;
                }
                T t = (v - x) / (e1 - x);
                t = t < T(0) ? T(0) : t;
                t = T(1) < t ? T(1) : t;
                r = t * t * (T(3) - T(2) * t);
                break;
            }
            case BuiltinFn::Lerp5: {  // lerp(a, b, c, d, t) = b + (t - a) * (d - b) / (c - a); a == c gives b
                const T b0 = get<T>(b[i]), c0 = get<T>(c[i]), d0 = get<T>(args[3][i]), t = get<T>(args[4][i]);
                r = x == c0 ? b0 : b0 + (t - x) * (d0 - b0) / (c0 - x);
                break;
            }
            case BuiltinFn::Fit: {  // fit(v, lo, hi, nlo, nhi): v clamped into [lo, hi] (either order), mapped
                const T lo = get<T>(b[i]), hi = get<T>(c[i]), nlo = get<T>(args[3][i]), nhi = get<T>(args[4][i]);
                const T mn = hi < lo ? hi : lo, mx = lo < hi ? hi : lo;
                T v = x < mn ? mn : x;
                v = mx < v ? mx : v;
                r = lo == hi ? nlo : nlo + (v - lo) * (nhi - nlo) / (hi - lo);
                break;
            }
            default: break;
            }
        }
        put(d[i], r);
    }
}

// Dispatch on the component kind.
template <class F>
void byKind(Scalar k, F&& f) {
    switch (k) {
    case Scalar::Bool:
    case Scalar::Int: f(std::int32_t{}); break;
    case Scalar::Float: f(float{}); break;
    case Scalar::Double: f(double{}); break;
    default: break;
    }
}

}  // namespace

InterpCode prepareInterpreter(const ir::Function& f, const HostInterface& host) {
    InterpCode c;
    c.samples = f.samples;
    c.outputs = f.outputs;
    c.uniforms = host.uniforms;
    c.constants = f.constants;

    // Register slots: one per component of every value.
    std::vector<std::uint32_t> slot(f.insts.size(), 0);
    for (ir::ValueId v = 0; v < f.insts.size(); ++v) {
        slot[v] = c.numSlots;
        if (!f[v].type.isVoid()) c.numSlots += static_cast<std::uint32_t>(f[v].type.components());
    }
    for (const ir::LocalArray& a : f.arrays) {
        const auto comps = static_cast<std::uint32_t>(a.type.components());
        c.arrays.push_back({c.numSlots, static_cast<std::uint32_t>(a.length), comps});
        c.numSlots += static_cast<std::uint32_t>(a.length) * comps;
    }

    auto addInstr = [&](ir::ValueId v) {
        const ir::Inst& I = f[v];
        InterpCode::Instr in{};
        in.op = I.op;
        in.kind = I.type.scalar;
        in.comps = static_cast<std::uint8_t>(I.type.isVoid() ? 0 : I.type.components());
        in.imm = I.imm;
        in.dst = slot[v];
        in.firstOperand = static_cast<std::uint32_t>(c.operands.size());
        in.numOperands = static_cast<std::uint32_t>(I.operands.size());
        in.edge[0] = in.edge[1] = ir::kNone;
        for (ir::ValueId o : I.operands)
            c.operands.push_back({slot[o], static_cast<std::uint8_t>(f[o].type.components()), f[o].type.scalar});
        c.instrs.push_back(in);
        return c.instrs.size() - 1;
    };

    // Prologue: the entry block's uniform, non-phi, non-terminator instructions.
    std::vector<bool> inPrologue(f.insts.size(), false);
    if (!f.blocks.empty())
        for (ir::ValueId v : f.blocks[0].insts) {
            const ir::Inst& I = f[v];
            if (I.uniform && !ir::isTerminator(I.op) && I.op != Op::Phi) {
                inPrologue[v] = true;
                addInstr(v);
            }
        }
    c.prologueCount = static_cast<std::uint32_t>(c.instrs.size());

    // Blocks: per-pixel instructions; terminators get their edges (with phi copies) below.
    std::vector<std::size_t> terminatorOf(f.blocks.size());
    for (ir::BlockId b = 0; b < f.blocks.size(); ++b) {
        InterpCode::BlockCode bc{static_cast<std::uint32_t>(c.instrs.size()), 0};
        for (ir::ValueId v : f.blocks[b].insts) {
            if (inPrologue[v] || f[v].op == Op::Phi) continue;
            const std::size_t i = addInstr(v);
            if (ir::isTerminator(f[v].op)) terminatorOf[b] = i;
        }
        bc.count = static_cast<std::uint32_t>(c.instrs.size()) - bc.first;
        c.blocks.push_back(bc);
    }
    for (ir::BlockId b = 0; b < f.blocks.size(); ++b) {
        const ir::Inst& T = f.terminator(b);
        for (int k = 0; k < 2; ++k) {
            const ir::BlockId to = T.target[k];
            if (to == ir::kNone) continue;
            const auto& preds = f.blocks[to].preds;
            const std::size_t predIndex = static_cast<std::size_t>(std::find(preds.begin(), preds.end(), b) - preds.begin());
            InterpCode::Edge e{to, static_cast<std::uint32_t>(c.copies.size()), 0};
            std::uint32_t comps = 0;
            for (ir::ValueId v : f.blocks[to].insts) {
                if (f[v].op != Op::Phi) continue;
                const ir::ValueId src = f[v].operands[predIndex];
                const auto n = static_cast<std::uint32_t>(f[v].type.components());
                c.copies.push_back({slot[v], slot[src], n});
                comps += n;
            }
            e.numCopies = static_cast<std::uint32_t>(c.copies.size()) - e.firstCopy;
            c.maxCopyComps = std::max(c.maxCopyComps, comps);
            c.instrs[terminatorOf[b]].edge[k] = static_cast<std::uint32_t>(c.edges.size());
            c.edges.push_back(e);
        }
    }
    return c;
}

namespace {

// Per-call state: registers, and the call's KernelArgs (shared with the JIT).
class Machine {
public:
    Machine(const InterpCode& code, const KernelArgs& args) : c_(code), a_(args), regs_(code.numSlots), tmp_(code.maxCopyComps) {}

    void run() {
        x_ = a_.x1;
        y_ = a_.y1;
        for (std::uint32_t i = 0; i < c_.prologueCount; ++i) exec(c_.instrs[i]);
        const int s = a_.step;
        for (int y = a_.y1; y < a_.y2; y += s)
            for (int x = a_.x1; x < a_.x2; x += s) {
                x_ = x;
                y_ = y;
                const InterpCode::Instr& ret = pixel();
                if (ret.numOperands == 0) continue;  // splat kernel: nothing to write
                const std::int64_t o = std::int64_t((y - a_.outY1) / s) * a_.outStride + (x - a_.outX1) / s;
                for (std::uint32_t k = 0; k < ret.numOperands && k < std::uint32_t(a_.numOut); ++k)
                    if (a_.out[k]) a_.out[k][o] = regs_[op(ret, k).slot].f;
            }
    }

private:
    // Runs the kernel for the current pixel; returns its Ret (operands: one float per output).
    const InterpCode::Instr& pixel() {
        std::uint32_t b = 0;
        for (;;) {
            const InterpCode::BlockCode& bc = c_.blocks[b];
            const InterpCode::Instr* in = &c_.instrs[bc.first];
            const InterpCode::Instr* end = in + bc.count - 1;  // the terminator
            for (; in != end; ++in) exec(*in);
            const InterpCode::Instr& t = *end;
            if (t.op == Op::Ret) return t;
            const std::uint32_t k = (t.op == Op::CondBr && regs_[op(t, 0).slot].i == 0) ? 1 : 0;
            b = follow(c_.edges[t.edge[k]]);
        }
    }

    // Phi copies of an edge, as a parallel copy (a phi may read another phi of the same block).
    std::uint32_t follow(const InterpCode::Edge& e) {
        Slot* t = tmp_.data();
        for (std::uint32_t i = 0; i < e.numCopies; ++i) {
            const auto& cp = c_.copies[e.firstCopy + i];
            std::memcpy(t, &regs_[cp.src], cp.comps * sizeof(Slot));
            t += cp.comps;
        }
        t = tmp_.data();
        for (std::uint32_t i = 0; i < e.numCopies; ++i) {
            const auto& cp = c_.copies[e.firstCopy + i];
            std::memcpy(&regs_[cp.dst], t, cp.comps * sizeof(Slot));
            t += cp.comps;
        }
        return e.block;
    }

    const InterpCode::Operand& op(const InterpCode::Instr& in, std::uint32_t i) const { return c_.operands[in.firstOperand + i]; }
    Slot* reg(const InterpCode::Operand& o) { return &regs_[o.slot]; }

    void loadNumbers(Slot* d, const double* src, int n, Scalar k) {
        for (int i = 0; i < n; ++i) {
            switch (k) {
            case Scalar::Bool:
            case Scalar::Int: d[i].i = static_cast<std::int32_t>(src[i]); break;
            case Scalar::Float: d[i].f = static_cast<float>(src[i]); break;
            case Scalar::Double: d[i].d = src[i]; break;
            default: break;
            }
        }
    }

    void exec(const InterpCode::Instr& in) {
        Slot* d = &regs_[in.dst];
        const int n = in.comps;
        switch (in.op) {
        case Op::Const: loadNumbers(d, &c_.constants[static_cast<std::size_t>(in.imm)], n, in.kind); return;
        case Op::Builtin:
            switch (static_cast<BuiltinVar>(in.imm)) {
            case BuiltinVar::X: d->i = x_; return;
            case BuiltinVar::Y: d->i = y_; return;
            case BuiltinVar::Frame: d->i = a_.frame; return;
            case BuiltinVar::Width: d->i = a_.width; return;
            case BuiltinVar::Height: d->i = a_.height; return;
            case BuiltinVar::FormatWidth: d->i = a_.formatWidth; return;
            case BuiltinVar::FormatHeight: d->i = a_.formatHeight; return;
            }
            return;
        case Op::Uniform: {
            // Typed values from the call; no values (length 0) read 0, indices clamp.
            const std::size_t u = static_cast<std::size_t>(in.imm);
            const std::int32_t len = a_.uniformLength[u];
            if (len <= 0) {
                for (int i = 0; i < n; ++i) d[i].d = 0.0;  // zero bits: 0 as int, float and double
                return;
            }
            std::int32_t index = 0;
            if (in.numOperands == 1) {
                const std::int32_t i = reg(op(in, 0))->i;
                index = i < 0 ? 0 : (i >= len ? len - 1 : i);
            }
            const std::size_t first = static_cast<std::size_t>(index) * static_cast<std::size_t>(n);
            switch (in.kind) {
            case Scalar::Bool:
            case Scalar::Int: {
                const auto* p = static_cast<const std::int32_t*>(a_.uniforms[u]) + first;
                for (int i = 0; i < n; ++i) d[i].i = p[i];
                break;
            }
            case Scalar::Float: {
                const auto* p = static_cast<const float*>(a_.uniforms[u]) + first;
                for (int i = 0; i < n; ++i) d[i].f = p[i];
                break;
            }
            default: {
                const auto* p = static_cast<const double*>(a_.uniforms[u]) + first;
                for (int i = 0; i < n; ++i) d[i].d = p[i];
                break;
            }
            }
            return;
        }
        case Op::Sample: sample(in, d); return;
        case Op::Neg:
            byKind(in.kind, [&](auto t) {
                using T = decltype(t);
                for (int i = 0; i < n; ++i) {
                    if constexpr (std::is_same_v<T, std::int32_t>) put(d[i], wrapSub(0, get<T>(reg(op(in, 0))[i])));
                    else put(d[i], static_cast<T>(-get<T>(reg(op(in, 0))[i])));
                }
            });
            return;
        case Op::Not: d->i = reg(op(in, 0))->i == 0; return;
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
            byKind(in.kind, [&](auto t) { arith<decltype(t)>(in.op, d, reg(op(in, 0)), reg(op(in, 1)), n); });
            return;
        case Op::Eq:
        case Op::Ne:
        case Op::Lt:
        case Op::Le:
        case Op::Gt:
        case Op::Ge: {
            const auto& a = op(in, 0);
            byKind(a.kind, [&](auto t) { d->i = compare<decltype(t)>(in.op, *reg(a), *reg(op(in, 1))); });
            return;
        }
        case Op::Select: {
            const Slot* src = reg(op(in, reg(op(in, 0))->i ? 1 : 2));
            std::memmove(d, src, static_cast<std::size_t>(n) * sizeof(Slot));
            return;
        }
        case Op::Convert: {
            const auto& a = op(in, 0);
            const Slot* s = reg(a);
            if (a.comps == 1 && n > 1) {  // splat
                const Slot v = convertComponent(*s, a.kind, in.kind);
                for (int i = 0; i < n; ++i) d[i] = v;
            } else {
                for (int i = 0; i < n; ++i) d[i] = convertComponent(s[i], a.kind, in.kind);
            }
            return;
        }
        case Op::Construct: {
            Slot* p = d;
            for (std::uint32_t i = 0; i < in.numOperands; ++i) {
                const auto& a = op(in, i);
                std::memmove(p, reg(a), a.comps * sizeof(Slot));
                p += a.comps;
            }
            return;
        }
        case Op::Extract: {
            const Slot* s = reg(op(in, 0));
            Slot tmp[4];
            for (int i = 0; i < ir::swizzleCount(in.imm); ++i) tmp[i] = s[ir::swizzleIndex(in.imm, i)];
            std::memcpy(d, tmp, static_cast<std::size_t>(n) * sizeof(Slot));
            return;
        }
        case Op::Insert: {
            const Slot v = *reg(op(in, 1));
            std::memmove(d, reg(op(in, 0)), static_cast<std::size_t>(n) * sizeof(Slot));
            d[in.imm] = v;
            return;
        }
        case Op::MatVec:
        case Op::VecMat:
        case Op::MatMat: {
            Slot tmp[16];  // the destination never aliases operands in SSA, but stay safe
            const int m = in.op == Op::MatMat ? matrixSize(n) : n;  // MatVec / VecMat: n = the vector's size
            byKind(in.kind, [&](auto t) {
                using T = decltype(t);
                if (in.op == Op::MatVec) matvec<T>(tmp, reg(op(in, 0)), reg(op(in, 1)), m);
                else if (in.op == Op::VecMat) vecmat<T>(tmp, reg(op(in, 0)), reg(op(in, 1)), m);
                else matmat<T>(tmp, reg(op(in, 0)), reg(op(in, 1)), m);
            });
            std::memcpy(d, tmp, static_cast<std::size_t>(n) * sizeof(Slot));
            return;
        }
        case Op::Call: {
            const auto fn = static_cast<BuiltinFn>(in.imm);
            if (fn == BuiltinFn::Random) {
                std::uint32_t h = kHashSeed;
                for (std::uint32_t k = 0; k < in.numOperands; ++k) {
                    const Slot& s = *reg(op(in, k));
                    switch (op(in, k).kind) {
                    case Scalar::Float: h = hashMix(h, std::bit_cast<std::uint32_t>(s.f)); break;
                    case Scalar::Double: {
                        const auto bits = std::bit_cast<std::uint64_t>(s.d);
                        h = hashMix(hashMix(h, std::uint32_t(bits)), std::uint32_t(bits >> 32));
                        break;
                    }
                    default: h = hashMix(h, std::uint32_t(s.i)); break;
                    }
                }
                d->f = hashToUnit(h);
                return;
            }
            if (fn >= BuiltinFn::PathDraw && fn <= BuiltinFn::PathShapes) {
                // Through path.h's entry points, as JIT code calls them.
                const std::int32_t site = reg(op(in, 0))->i;
                auto f = [&](std::uint32_t k, int c = 0) { return reg(op(in, k))[c].f; };
                switch (fn) {
                case BuiltinFn::PathDraw: d->f = pathDraw(&a_, site, f(1, 0), f(1, 1), f(2), f(3), f(4), f(5), f(6), reg(op(in, 7))->i); break;
                case BuiltinFn::PathFill: d->f = pathFill(&a_, site, f(1, 0), f(1, 1), f(2), reg(op(in, 3))->i); break;
                case BuiltinFn::PathDistance: d->f = pathDistance(&a_, site, f(1, 0), f(1, 1)); break;
                case BuiltinFn::PathLength: d->f = pathLength(&a_, site, reg(op(in, 1))->i); break;
                case BuiltinFn::PathShapes: d->i = pathShapes(&a_, site); break;
                default: {
                    float v[2];
                    (fn == BuiltinFn::PathAt ? pathAt : pathTangent)(&a_, site, f(1), reg(op(in, 2))->i, v);
                    d[0].f = v[0];
                    d[1].f = v[1];
                    break;
                }
                }
                return;
            }
            if (fn == BuiltinFn::ColorCall) {
                // Through color_math.h's entry point, as JIT code calls it.
                const auto& c = op(in, 0);
                const std::int32_t cop = reg(op(in, 1))->i, arg = reg(op(in, 2))->i;
                if (c.kind == Scalar::Double) {
                    double v[4];
                    for (int k = 0; k < c.comps; ++k) v[k] = reg(c)[k].d;
                    colorCallD(&a_, cop, arg, v);
                    for (int k = 0; k < c.comps; ++k) d[k].d = v[k];
                } else {
                    float v[4];
                    for (int k = 0; k < c.comps; ++k) v[k] = reg(c)[k].f;
                    colorCallF(&a_, cop, arg, v);
                    for (int k = 0; k < c.comps; ++k) d[k].f = v[k];
                }
                return;
            }
            if (fn == BuiltinFn::Noise || fn == BuiltinFn::Fbm) {
                const auto& p = op(in, 0);
                const std::int32_t octaves = fn == BuiltinFn::Fbm ? reg(op(in, 1))->i : 0;
                const std::int32_t seed = reg(op(in, in.numOperands - 1))->i;
                if (p.kind == Scalar::Double) {
                    double v[3];
                    for (int c = 0; c < p.comps; ++c) v[c] = reg(p)[c].d;
                    d->d = noiseD(v, p.comps, seed, octaves);
                } else {
                    float v[3];
                    for (int c = 0; c < p.comps; ++c) v[c] = reg(p)[c].f;
                    d->f = noiseF(v, p.comps, seed, octaves);
                }
                return;
            }
            const Slot* args[5] = {};
            for (std::uint32_t k = 0; k < in.numOperands && k < 5; ++k) args[k] = reg(op(in, k));
            const int argComps = op(in, 0).comps;
            Slot tmp[16];
            byKind(op(in, 0).kind, [&](auto t) { call<decltype(t)>(static_cast<BuiltinFn>(in.imm), tmp, args, n, argComps); });
            std::memcpy(d, tmp, static_cast<std::size_t>(n) * sizeof(Slot));
            return;
        }
        case Op::Load:
        case Op::Store: {
            const InterpCode::Array& a = c_.arrays[static_cast<std::size_t>(in.imm)];
            const std::int32_t i = reg(op(in, 0))->i;
            const std::uint32_t k = i < 0 ? 0u : static_cast<std::uint32_t>(i) >= a.length ? a.length - 1 : static_cast<std::uint32_t>(i);
            Slot* e = &regs_[a.base + k * a.comps];
            if (in.op == Op::Load) std::memcpy(d, e, a.comps * sizeof(Slot));
            else std::memcpy(e, reg(op(in, 1)), a.comps * sizeof(Slot));
            return;
        }
        case Op::Reduce: {
            const auto& v = op(in, 0);
            core::MeasureSlot& s = a_.measure[in.imm >> 2];
            const auto r = static_cast<core::Reduction>(in.imm & 3);
            if (v.kind == Scalar::Int) core::addInt(s, r, reg(v)->i);
            else core::addReal(s, r, v.kind == Scalar::Double ? reg(v)->d : static_cast<double>(reg(v)->f));
            return;
        }
        case Op::Splat: {
            const auto& p = op(in, 0);
            double value[kMaxSplatChannels];
            const std::uint32_t n = in.numOperands - 4;
            for (std::uint32_t i = 0; i < n; ++i) value[i] = reg(op(in, 4 + i))->d;
            const double weight = reg(op(in, 2))->d;
            const std::int32_t hasDepth = (in.imm & ir::kSplatDepth) ? 1 : 0;
            const double z = reg(op(in, 3))->d;
            const std::int32_t filter = ir::splatFilter(in.imm);
            // Through the pointers, as JIT code does: a threaded scatter swaps in its recorder.
            if (p.kind == Scalar::Double) a_.splatD(&a_, filter, reg(p)->d, reg(op(in, 1))->d, value, weight, hasDepth, z, x_, y_);
            else a_.splatF(&a_, filter, reg(p)->f, reg(op(in, 1))->f, value, weight, hasDepth, z, x_, y_);
            return;
        }
        case Op::Phi:
        case Op::Br:
        case Op::CondBr:
        case Op::Ret: return;  // handled by the block loop
        }
    }

    void sample(const InterpCode::Instr& in, Slot* d) {
        const ir::SampleRef& ref = c_.samples[static_cast<std::size_t>(in.imm)];
        const std::int32_t frame = in.numOperands > 2 ? reg(op(in, 2))->i : a_.frame;
        if (ref.filter == Filter::None) {
            float v[4];
#ifndef NDEBUG
            // A proven range must hold: the JIT reads such sites from a window without clamping.
            if (a_.windowStride && a_.windowStride[in.imm] != 0) {
                const std::int32_t* w = a_.windowBox + 4 * in.imm;
                const std::int32_t px = reg(op(in, 0))->i, py = reg(op(in, 1))->i;
                if (px < w[0] || px >= w[2] || py < w[1] || py >= w[3])
                    throw std::logic_error("interpreter: a read outside its proven window (range analysis bug)");
            }
#endif
            sampleInput(a_, in.imm, ref.input, in.comps, reg(op(in, 0))->i, reg(op(in, 1))->i, frame, v);
            for (int i = 0; i < in.comps; ++i) d[i].f = v[i];
        } else if (in.kind == Scalar::Double) {
#ifndef NDEBUG
            checkFootprint(in, ref.filter, reg(op(in, 0))->d, reg(op(in, 1))->d);
#endif
            double v[4];
            sampleFiltered(&a_, in.imm, ref.input, in.comps, reg(op(in, 0))->d, reg(op(in, 1))->d, frame,
                           static_cast<std::int32_t>(ref.filter), v);
            for (int i = 0; i < in.comps; ++i) d[i].d = v[i];
        } else {
#ifndef NDEBUG
            checkFootprint(in, ref.filter, reg(op(in, 0))->f, reg(op(in, 1))->f);
#endif
            float v[4];
            sampleFiltered(&a_, in.imm, ref.input, in.comps, reg(op(in, 0))->f, reg(op(in, 1))->f, frame,
                           static_cast<std::int32_t>(ref.filter), v);
            for (int i = 0; i < in.comps; ++i) d[i].f = v[i];
        }
    }

#ifndef NDEBUG
    // A filtered site with a window: every tap of a finite position lies in it (the ROI was made
    // from the same proven range, so a tap outside would read clamped, wrong pixels).
    template <class T>
    void checkFootprint(const InterpCode::Instr& in, Filter filter, T px, T py) const {
        if (!a_.windowStride || a_.windowStride[in.imm] == 0) return;
        if (!(std::fabs(px) < T(1e30)) || !(std::fabs(py) < T(1e30))) return;
        T w[kMaxFilterTaps];
        const std::int32_t ix0 = filterWeights(filter, px, w), iy0 = filterWeights(filter, py, w);
        const std::int32_t taps = filterTaps(filter);
        const std::int32_t* b = a_.windowBox + 4 * in.imm;
        if (ix0 < b[0] || ix0 + taps > b[2] || iy0 < b[1] || iy0 + taps > b[3])
            throw std::logic_error("interpreter: a filtered read outside its proven window (range analysis bug)");
    }
#endif

    const InterpCode& c_;
    const KernelArgs& a_;
    std::vector<Slot> regs_, tmp_;
    int x_ = 0, y_ = 0;
};

}  // namespace

void interpret(const InterpCode& code, const KernelArgs& args) { Machine(code, args).run(); }

void interpret(const InterpCode& code, const ExecContext& ctx, const core::Box2i& box, image::ImageBuffer& out) {
    if (box.empty()) return;
    const KernelCall call(code.samples, code.uniforms, ctx, box, code.outputs, &out);
    interpret(code, call.args());
    for (const core::Box2i& e : call.edges()) interpret(code, call.edgeArgs(e));
}

}  // namespace tc::expr
