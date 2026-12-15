#pragma once

#include <optional>
#include <vector>

#include "tc/expr/ir.h"

namespace tc::expr {

// Sets Inst::uniform: true if the value is the same for every pixel of one kernel call (one
// frame, one set of uniforms), false ("varying") if it can differ between pixels.
//
// Varying sources are x, y and input samples. A value is varying if an operand is, with two
// control-flow rules:
// - A phi at a join point is varying if the paths into it split at a varying branch (a varying
//   condition in a block dominated by the join's immediate dominator but not by the join).
//   Loop-header phis are exempt: every pixel still in the loop sees the same iteration, so a loop
//   counter stays uniform even when some pixels `continue` or `break`.
// - A value defined inside a loop that pixels can leave at different iterations (a varying
//   condition branching out of the loop) is varying when used after the loop.
//
// Uniform values in the entry block can be computed once per call instead of per pixel.
void analyzeUniformity(ir::Function& f);

// Proves offset ranges for exact reads at (x + dx, y + dy[, frame + c]) and stores them in their
// SampleRef (bounds, dxLo..dyHi, frameOffset). Offsets may come from loop counters: a loop phi that
// starts at init, steps by a constant and is tested against a bound in its header
// (`for (int j = -r; j <= r; ++j)`) lies in [init, bound + step] (or the mirror image), with init and
// bound any provable range: constants, int knobs, width/height/frame, and +, -, constant *, min,
// max, ?: of those. The bounds are evaluated per call; anything else stays unproven (not bounded()).
void analyzeRanges(ir::Function& f);

// Fills Function::hoisted (after analyzeUniformity): per loop with a uniform counter stepping by
// +-1 from an entry-block value and tested against an entry-block bound in its header, the uniform,
// side-effect-free instructions of its body (blocks inside the loop past the header, not in a
// nested loop) whose operands are the counter, entry-block uniforms or other such instructions,
// when they cost clearly more than the table loads replacing them (e.g. rotation(angles@(f))
// inside `for (f ...)`: sin/cos per pixel and frame become per frame).
void analyzeHoisting(ir::Function& f);

// How a program reads one input, for the node's region-of-interest and frame requests.
struct InputAccess {
    bool read = false;  // the program reads this input at all
    // All reads are at (x + dx, y + dy) with constant offsets; the offsets' range. Otherwise the
    // reads can land anywhere and the node must request the input's whole RoD.
    bool roiBounded = true;
    int dxMin = 0, dxMax = 0, dyMin = 0, dyMax = 0;
    // Every read is an exact read with proven (per-call) offset ranges (SampleRef::bounded): the
    // ROI can be evaluated per call (readOffsets) even when roiBounded is false.
    bool sitesBounded = true;
    // All reads are at frame + constant (no frame argument = + 0); those offsets, sorted.
    // Otherwise the node must request its frame window.
    bool framesBounded = true;
    std::vector<int> frameOffsets;
    SourceLoc unboundedFrameAt;  // the first read whose frame isn't frame + constant
    // Reads at a frame given by an int param (uniform index): frame + u, frame - u or u alone
    // (also either side of a `?:`). They keep framesBounded: the node loads frame +- the knob's
    // value, or the value, at each frame it renders.
    struct FrameRef {
        int uniform = -1;
        int sign = 1;           // frame + sign * u
        bool absolute = false;  // the frame is u itself
        bool operator==(const FrameRef& o) const { return uniform == o.uniform && sign == o.sign && absolute == o.absolute; }
    };
    std::vector<FrameRef> frameRefs;
};

std::vector<InputAccess> analyzeAccess(const ir::Function& f, int numInputs);

// `v` is `frame` plus a constant int: that constant (nullopt otherwise).
std::optional<int> exactFrameOffset(const ir::Function& f, ir::ValueId v);

}  // namespace tc::expr
