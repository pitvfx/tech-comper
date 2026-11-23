#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "tc/core/box.h"
#include "tc/expr/ir.h"
#include "tc/image/image_buffer.h"
#include "tc/image/tile_view.h"

namespace tc::expr {

// Uniform values in HostInterface::uniforms order: for each, components * max(arrayLength, 1)
// numbers (row-major for matrices). Ints and floats are stored exactly as doubles.
using UniformValues = std::vector<std::vector<double>>;

// One input's views, at the frames listed (frames[i] is the frame of views[i]).
struct InputFrames {
    std::span<const image::TileView> views;
    std::span<const int> frames;
};

struct ExecContext {
    int frame = 0;  // the frame being rendered (the `frame` built-in)
    int width = 0;  // `width`, `height` built-ins
    int height = 0;
    std::span<const InputFrames> inputs;  // one per input
    const UniformValues* uniforms = nullptr;
};

// The interpreter's flattened form of a Function: every value gets fixed register slots (one per
// component), instructions refer to slots, and each control-flow edge carries its phi copies.
// Built once per compile; immutable, so one Program can run on many threads.
struct InterpCode {
    struct Operand {
        std::uint32_t slot;
        std::uint8_t comps;
        Scalar kind;
    };
    struct Instr {
        ir::Op op;
        Scalar kind;  // result component kind
        std::uint8_t comps;
        std::int32_t imm;
        std::uint32_t dst;
        std::uint32_t firstOperand, numOperands;  // into operands
        std::uint32_t edge[2];                     // terminators: into edges
    };
    struct Copy {
        std::uint32_t dst, src, comps;
    };
    struct Edge {
        std::uint32_t block;
        std::uint32_t firstCopy, numCopies;  // into copies: the target's phis for this edge
    };
    struct BlockCode {
        std::uint32_t first, count;  // instructions (no phis; terminator last)
    };

    std::vector<Instr> instrs;
    std::vector<Operand> operands;
    std::vector<Copy> copies;
    std::vector<Edge> edges;
    std::vector<BlockCode> blocks;
    // The entry block's uniform instructions run once per call (the "prologue": constants,
    // uniforms, values computed from them). They are placed first, at instrs[0, prologueCount),
    // and blocks[0] covers only the entry block's per-pixel instructions after them.
    std::uint32_t prologueCount = 0;
    std::uint32_t numSlots = 0;
    std::uint32_t maxCopyComps = 0;
    std::vector<ir::SampleRef> samples;
    std::vector<double> constants;
};

InterpCode prepareInterpreter(const ir::Function& f);

// Runs the kernel for each pixel of `box`, writing channels 0-3 of `out` (rgba). `out` must
// cover `box`. Defined behaviour everywhere: int division by zero gives 0, float -> int
// conversion saturates (NaN -> 0), positions outside an input clamp to its edge, frames the
// node didn't request and channels an input lacks read 0, array indices clamp.
void interpret(const InterpCode& code, const ExecContext& ctx, const core::Box2i& box, image::ImageBuffer& out);

}  // namespace tc::expr
