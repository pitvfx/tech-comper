#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "tc/expr/diagnostic.h"
#include "tc/expr/filters.h"
#include "tc/expr/types.h"

// Typed SSA IR of an expression kernel. Owned by the project and independent of LLVM, so the
// interpreter (reference/debug backend) and the JIT (later) share it.
//
// A Function is a list of basic blocks; blocks list their instructions by id. Every value is
// defined once (SSA); values that merge at control-flow joins go through Phi instructions, whose
// operands are parallel to the block's predecessors. Operands of an instruction have exactly the
// types it needs: sema inserted all conversions.
namespace tc::expr::ir {

using ValueId = std::uint32_t;
using BlockId = std::uint32_t;
inline constexpr std::uint32_t kNone = ~0u;

enum class Op : std::uint8_t {
    Const,      // imm = index of the first component in Function::constants
    Builtin,    // imm = BuiltinVar (x, y, frame, width, height)
    Uniform,    // imm = uniform index; operands: [] or [index] for arrays (index clamps)
    Sample,     // imm = index into Function::samples; operands: [x, y] or [x, y, frame]
    Neg, Not,
    Add, Sub, Mul, Div, Mod,  // componentwise; operands have the result type
    Eq, Ne, Lt, Le, Gt, Ge,   // scalar operands of one type -> bool
    Select,                   // [cond, a, b]
    Convert,                  // [v]: componentwise kind change, or scalar -> vector/matrix splat
    Construct,                // components of all operands, in order
    Extract,                  // [v]: swizzle, imm = packSwizzle(...)
    Insert,                   // [v, scalar]: v with component imm replaced
    MatVec, VecMat, MatMat,   // row-major mat3 products
    Call,                     // imm = BuiltinFn
    Splat,                    // [px, py, weight (double), z (double), one double per Function::outputs channel],
                              // imm = Filter | kSplatDepth (depth-tested): a side effect
    Reduce,                   // [value (a scalar)]: adds to measure slot imm >> 2 with core::Reduction imm & 3:
                              // a side effect (measure kernels only)
    Load,                     // [index]: element index (clamped) of local array imm (Function::arrays)
    Store,                    // [index, value]: sets element index (clamped) of local array imm: a side effect
    Phi,                      // one operand per predecessor of the block, in Block::preds order
    Br,                       // -> target[0]
    CondBr,                   // [cond] -> target[0] if true, target[1] if false
    Ret,                      // gather: one float per Function::outputs channel; splat: []
};

const char* opName(Op op);
inline bool isTerminator(Op op) { return op == Op::Br || op == Op::CondBr || op == Op::Ret; }

// Swizzle packing for Extract: bits 0-2 count, then 2 bits per component index.
inline std::int32_t packSwizzle(const std::vector<int>& comps) {
    std::int32_t v = static_cast<std::int32_t>(comps.size());
    for (std::size_t i = 0; i < comps.size(); ++i) v |= comps[i] << (3 + 2 * i);
    return v;
}
inline int swizzleCount(std::int32_t packed) { return packed & 7; }
inline int swizzleIndex(std::int32_t packed, int i) { return (packed >> (3 + 2 * i)) & 3; }

// Op::Splat's imm: the filter, plus this bit for depth-tested writes.
inline constexpr std::int32_t kSplatDepth = 1 << 16;
inline constexpr std::int32_t splatFilter(std::int32_t imm) { return imm & (kSplatDepth - 1); }

struct Inst {
    Op op = Op::Const;
    Type type;  // result type; void for terminators
    std::int32_t imm = 0;
    std::vector<ValueId> operands;
    BlockId target[2] = {kNone, kNone};
    BlockId block = kNone;
    SourceLoc loc;
    bool uniform = false;  // same value for every pixel of a call (set by analyzeUniformity)
};

struct Block {
    std::vector<ValueId> insts;  // phis first, terminator last
    std::vector<BlockId> preds;
};

// A bound of an int value, evaluated once per kernel call: constants, int uniforms (knobs), the
// built-ins frame, width and height, and sums, negations, constant multiples, quotients by
// constants (truncated, as int division), minima and maxima of those. Nodes are stored in SampleRef::bounds; a, b index that vector. Real values (filtered
// reads' positions) are bounded by integers: UniformFloor / UniformCeil are floor / ceil of a
// float or double uniform's component (a knob; NaN or infinite: no bound this call).
struct BoundExpr {
    enum class Kind : std::uint8_t { Const, Uniform, Frame, Width, Height, Add, Neg, Mul, Min, Max, UniformFloor, UniformCeil, Div };
    Kind kind = Kind::Const;
    std::int64_t c = 0;  // Const: the value; Uniform*: its index; Mul: the factor (times a); Div: the divisor (a / c, truncated)
    int a = -1, b = -1;
    std::int16_t comp = 0;  // UniformFloor / Ceil: the component
    bool dbl = false;       // UniformFloor / Ceil: a double uniform (else float)
};

// One input read site: which input and channels (resolved to view channel indices at render time).
struct SampleRef {
    int input = 0;
    std::vector<std::string> channels;
    Filter filter = Filter::None;  // None: exact read at int positions; else filtered at real positions
    // Set by analyzeRanges for exact reads at (x + dx, y + dy, frame + frameOffset) whose offsets
    // are proven to lie in [dxLo, dxHi] x [dyLo, dyHi] (inclusive; indices into bounds, evaluated per
    // call: loops over constants or knobs) with a constant frameOffset. -1: not proven. Filtered
    // reads: the pixels every tap may read (the position's range widened by the filter's radius,
    // plus a pixel of margin for rounding); the JIT still checks each footprint against the window.
    std::vector<BoundExpr> bounds;
    int dxLo = -1, dxHi = -1, dyLo = -1, dyHi = -1;
    int frameOffset = 0;
    bool inLoop = false;  // the read is in a loop (analyzeRanges): it may run many times per pixel
    bool bounded() const { return dxLo >= 0; }
};

// Values a bound reads, as one kernel call sees them.
struct BoundContext {
    int frame = 0, width = 0, height = 0;
    // The call's int uniform values (null or shorter: 0, as the kernel reads them).
    const void* const* uniforms = nullptr;
    const std::int32_t* uniformLength = nullptr;
    std::size_t numUniforms = 0;
};
// Evaluates bounds[e]; nullopt if any step leaves +-2^30 (the bound is then not used).
std::optional<std::int64_t> evaluate(const std::vector<BoundExpr>& bounds, int e, const BoundContext& ctx);

// A loop whose uniform per-iteration work (values that depend only on its uniform counter and on
// values the call computes once) the JIT computes once per call, before the pixel loop, into a
// table indexed by the iteration (analyzeHoisting). The counter starts at `init` (an entry-block
// uniform, or computable from those: the JIT computes such values in its prologue), steps by `step`
// (a nonzero constant, |step| <= 2^16) and stays in the loop while `cmp(counter, bound)` (or, when
// !counterLeft, `cmp(bound, counter)`) is `stayOn`.
struct HoistedLoop {
    BlockId header = kNone;
    ValueId counter = kNone, init = kNone, bound = kNone, test = kNone;
    int step = 1;
    bool stayOn = true;
    // Hoisted instructions, in an order where operands come first; roots are those used by code
    // that stays in the loop (their values are what the table holds).
    std::vector<ValueId> insts, roots;
};

// A local array (`float v[9];`): per pixel storage the code loads and stores elements of.
struct LocalArray {
    Type type;  // the element's
    int length = 0;
};

struct Function {
    std::vector<LocalArray> arrays;    // Op::Load / Op::Store imm
    std::vector<HoistedLoop> hoisted;  // analyzeHoisting
    std::vector<Inst> insts;
    std::vector<Block> blocks;  // blocks[0] is the entry; after lowering, in reverse post-order
    std::vector<double> constants;  // component values (ints and floats stored exactly)
    std::vector<SampleRef> samples;
    std::vector<std::string> uniformNames;  // for printing
    std::vector<std::string> inputNames;    // for printing
    // Gather kernels: the channels the kernel writes, in Ret operand order (one float each).
    std::vector<std::string> outputs;

    const Inst& operator[](ValueId v) const { return insts[v]; }
    Inst& operator[](ValueId v) { return insts[v]; }
    const Inst& terminator(BlockId b) const { return insts[blocks[b].insts.back()]; }
    std::vector<BlockId> successors(BlockId b) const;
};

// Text form for tests and debugging, one instruction per line:
//   b1:  ; preds b0
//     %7:double = mul %5, %6
//     %9:int = phi [%3, b0], [%12, b4]   ; varying
std::string print(const Function& f);

// How a threaded scatter of `f` records its writes (SplatSink::layout): 0 = SplatRecord (36
// bytes: float positions, no depth), when every write is float without a depth test; 1 =
// SplatRecordD (56 bytes: double positions and depth). Generated code and the recorder agree.
inline int splatRecordLayout(const Function& f) {
    for (const Inst& I : f.insts)
        if (I.op == Op::Splat && ((I.imm & kSplatDepth) != 0 || f[I.operands[0]].type.scalar == Scalar::Double)) return 1;
    return 0;
}

}  // namespace tc::expr::ir
