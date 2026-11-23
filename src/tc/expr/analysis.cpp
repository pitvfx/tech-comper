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

}  // namespace tc::expr
