#pragma once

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

// How a program reads one input, for the node's region-of-interest and frame requests.
struct InputAccess {
    bool read = false;  // the program reads this input at all
    // All reads are at (x + dx, y + dy) with constant offsets; the offsets' range. Otherwise the
    // reads can land anywhere and the node must request the input's whole RoD.
    bool roiBounded = true;
    int dxMin = 0, dxMax = 0, dyMin = 0, dyMax = 0;
    // All reads are at frame + constant (no frame argument = + 0); those offsets, sorted.
    // Otherwise the node must request its frame window.
    bool framesBounded = true;
    std::vector<int> frameOffsets;
    SourceLoc unboundedFrameAt;  // the first read whose frame isn't frame + constant
};

std::vector<InputAccess> analyzeAccess(const ir::Function& f, int numInputs);

}  // namespace tc::expr
