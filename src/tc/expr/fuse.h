#pragma once

#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "tc/expr/compile.h"

// One kernel for a fused chain (2026-12-09): a gather that reads one of its inputs only at its own
// pixel, at its own frame, from another gather (the evaluator fuses such cheap inputs strip by
// strip) can run the upstream's code itself instead of reading its pixels from a strip buffer.
// fuse() splices the upstream's IR in front of the reader's: the upstream's returns go to a join
// block that computes each channel the reader takes from it (the upstream's output with its node's
// clamps, else the input its channels pass through from at the pixel, else 0), and the reader's reads of that
// input become those values. The same operations in the same order as node by node, so the same
// bits on both backends.
namespace tc::expr {

// The upstream of a fusion: its program (possibly fused itself) and, per output channel
// (function.outputs order), the clamp its node applies after the kernel ([lo, hi]; infinities:
// none), as clampRow does: v = v < lo ? lo : v; v = hi < v ? hi : v.
struct FuseUpstream {
    std::shared_ptr<const Program> program;
    std::vector<std::pair<float, float>> clamps;
    // The input its other channels pass through from (an Expression's first input), or -1 (none:
    // they read 0).
    int passInput = 0;
};

// Merges `up` into `reader`'s input `slot` (the reader's reads of that input must all be exact,
// at (x, y) and its own frame: the caller checks). Inputs of the result: with slot 0, up's inputs
// then the reader's others (so input 0 is still the one channels pass through from); else the
// reader's (slot left unread) then up's. Uniforms: the reader's then up's. Outputs: the reader's,
// then `extra` (channels of the upstream at the pixel the caller also wants written: slot 0's
// channels the reader passes through). null when the programs can't be merged (a scatter, local
// arrays upstream, a reader whose entry block is a loop header). The result has only `host` and
// `function` set: finishFused() completes the last one.
std::shared_ptr<Program> fuse(const Program& reader, int slot, const FuseUpstream& up, const std::vector<std::string>& extra);

// The same for a reader that reads `slot` at several frames (each read exact at (x, y) and at
// frame + c): one copy of the upstream per frame offset, run at frame + offset (its frame built-in
// and the frame its reads default to shifted; its uniforms are its own, evaluated at that frame by
// the caller). Inputs and uniforms of the copies follow one another in `copies` order. With slot 0
// the first copy must be at offset 0 (channels pass through from it). null when a read of the slot
// is at a frame no copy has.
struct FuseCopy {
    int frameOffset = 0;
    FuseUpstream up;
};
std::shared_ptr<Program> fuse(const Program& reader, int slot, const std::vector<FuseCopy>& copies, const std::vector<std::string>& extra);

// Runs the analyses on a fuse() result and prepares the interpreter and (with `jit`) machine
// code, cached by `key` (which must name the programs and settings merged).
void finishFused(Program& p, const std::string& key, bool jit);

}  // namespace tc::expr
