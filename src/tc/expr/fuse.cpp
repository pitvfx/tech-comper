#include "tc/expr/fuse.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>

#include "tc/expr/analysis.h"

namespace tc::expr {

using ir::BlockId;
using ir::Inst;
using ir::Op;
using ir::ValueId;

namespace {

// `v` is the built-in frame plus a constant int (or a min / max of such): that constant.
std::optional<int> frameOffsetOf(const ir::Function& f, ValueId v) {
    const Inst& I = f[v];
    if (I.op == Op::Builtin && I.imm == static_cast<int>(BuiltinVar::Frame)) return 0;
    if (I.op == Op::Call && I.type == Type::intType() && I.operands.size() == 2 &&
        (static_cast<BuiltinFn>(I.imm) == BuiltinFn::Min || static_cast<BuiltinFn>(I.imm) == BuiltinFn::Max)) {
        const auto a = frameOffsetOf(f, I.operands[0]), b = frameOffsetOf(f, I.operands[1]);
        if (!a || !b) return std::nullopt;
        return static_cast<BuiltinFn>(I.imm) == BuiltinFn::Min ? std::min(*a, *b) : std::max(*a, *b);
    }
    if ((I.op != Op::Add && I.op != Op::Sub) || I.type != Type::intType()) return std::nullopt;
    auto isFrame = [&](ValueId x) { return f[x].op == Op::Builtin && f[x].imm == static_cast<int>(BuiltinVar::Frame); };
    auto constInt = [&](ValueId x) -> std::optional<int> {
        if (f[x].op != Op::Const || f[x].type != Type::intType()) return std::nullopt;
        return static_cast<int>(f.constants[static_cast<std::size_t>(f[x].imm)]);
    };
    if (isFrame(I.operands[0]))
        if (auto c = constInt(I.operands[1])) return I.op == Op::Add ? *c : -*c;
    if (I.op == Op::Add && isFrame(I.operands[1]))
        if (auto c = constInt(I.operands[0])) return *c;
    return std::nullopt;
}

}  // namespace

std::shared_ptr<Program> fuse(const Program& reader, int slot, const FuseUpstream& up, const std::vector<std::string>& extra) {
    return fuse(reader, slot, std::vector<FuseCopy>{{0, up}}, extra);
}

std::shared_ptr<Program> fuse(const Program& reader, int slot, const std::vector<FuseCopy>& copies, const std::vector<std::string>& extra) {
    const ir::Function& fr = reader.function;
    const HostInterface& hr = reader.host;
    if (hr.kind != KernelKind::Gather || fr.blocks.empty() || !fr.blocks[0].preds.empty() || slot < 0 || slot >= hr.numInputs() || copies.empty())
        return nullptr;
    for (std::size_t k = 0; k < copies.size(); ++k) {
        const FuseCopy& c = copies[k];
        const ir::Function& fu = c.up.program->function;
        if (c.up.program->host.kind != KernelKind::Gather || !fu.arrays.empty() || fu.blocks.empty() || !fu.blocks[0].preds.empty() ||
            c.up.clamps.size() != fu.outputs.size())
            return nullptr;
        for (std::size_t j = 0; j < k; ++j)
            if (copies[j].frameOffset == c.frameOffset) return nullptr;
    }
    // Input 0's channels pass through from the copy at the reader's frame, whose inputs come first.
    if (slot == 0 && copies[0].frameOffset != 0) return nullptr;
    // Every read of the slot must be at the frame of one copy.
    std::vector<int> copyOf(fr.insts.size(), -1);
    for (ValueId v = 0; v < fr.insts.size(); ++v) {
        const Inst& I = fr.insts[v];
        if (I.op != Op::Sample || fr.samples[static_cast<std::size_t>(I.imm)].input != slot) continue;
        const auto o = I.operands.size() > 2 ? frameOffsetOf(fr, I.operands[2]) : std::optional<int>(0);
        if (!o) return nullptr;
        const auto it = std::find_if(copies.begin(), copies.end(), [&](const FuseCopy& c) { return c.frameOffset == *o; });
        if (it == copies.end()) return nullptr;
        copyOf[v] = static_cast<int>(it - copies.begin());
    }

    const int nR = hr.numInputs();
    std::vector<int> inputBase(copies.size());
    int nU = 0;
    for (std::size_t k = 0; k < copies.size(); ++k) {
        inputBase[k] = nU;
        nU += copies[k].up.program->host.numInputs();
    }
    auto mapR = [&](int i) { return slot == 0 ? (i == 0 ? -1 : nU + i - 1) : i; };
    auto mapU = [&](std::size_t k, int i) { return (slot == 0 ? 0 : nR) + inputBase[k] + i; };

    auto p = std::make_shared<Program>();
    p->host.kind = KernelKind::Gather;
    ir::Function& m = p->function;
    if (slot != 0) p->host.inputs = hr.inputs;
    for (const FuseCopy& c : copies) {
        const auto& in = c.up.program->host.inputs;
        p->host.inputs.insert(p->host.inputs.end(), in.begin(), in.end());
        for (const std::string& n : in) m.inputNames.push_back(n);
    }
    if (slot == 0)
        for (int i = 1; i < nR; ++i) p->host.inputs.push_back(hr.inputs[static_cast<std::size_t>(i)]);
    p->host.uniforms = hr.uniforms;
    m.uniformNames = fr.uniformNames;
    std::vector<std::int32_t> uniformBase(copies.size());
    for (std::size_t k = 0; k < copies.size(); ++k) {
        const HostInterface& hu = copies[k].up.program->host;
        uniformBase[k] = static_cast<std::int32_t>(p->host.uniforms.size());
        p->host.uniforms.insert(p->host.uniforms.end(), hu.uniforms.begin(), hu.uniforms.end());
        for (const std::string& n : copies[k].up.program->function.uniformNames) m.uniformNames.push_back("up." + n);
    }
    m.arrays = fr.arrays;

    // Each copy: its blocks, then its join; then the reader's blocks. A copy's join leads to the
    // next copy's entry (the last one's to the reader's).
    auto add = [&](Inst I, BlockId b) {
        I.block = b;
        const ValueId v = static_cast<ValueId>(m.insts.size());
        m.insts.push_back(std::move(I));
        return v;
    };
    auto atEntry = [&](BlockId entry, Inst I) {
        const ValueId v = add(std::move(I), entry);
        m.blocks[entry].insts.insert(m.blocks[entry].insts.begin(), v);
        return v;
    };
    auto constant = [&](BlockId entry, double value, Type t) {
        Inst I;
        I.op = Op::Const;
        I.type = t;
        I.imm = static_cast<std::int32_t>(m.constants.size());
        m.constants.push_back(value);
        return atEntry(entry, std::move(I));
    };
    struct Spliced {
        BlockId entry = 0, join = 0;
        ValueId frame = ir::kNone;  // the copy's frame (frame + offset), or kNone at offset 0
        std::map<std::string, ValueId> value;
    };
    std::vector<Spliced> sp(copies.size());
    for (std::size_t k = 0; k < copies.size(); ++k) {
        const ir::Function& fu = copies[k].up.program->function;
        const ValueId vBase = static_cast<ValueId>(m.insts.size());
        const BlockId bBase = static_cast<BlockId>(m.blocks.size());
        const std::int32_t cBase = static_cast<std::int32_t>(m.constants.size());
        const std::int32_t sBase = static_cast<std::int32_t>(m.samples.size());
        m.constants.insert(m.constants.end(), fu.constants.begin(), fu.constants.end());
        for (const ir::SampleRef& s : fu.samples) {
            ir::SampleRef c{s.input, s.channels, s.filter};
            c.input = mapU(k, s.input);
            m.samples.push_back(c);
        }
        for (const ir::Block& b : fu.blocks) {
            ir::Block nb;
            for (ValueId v : b.insts) nb.insts.push_back(v + vBase);
            for (BlockId pb : b.preds) nb.preds.push_back(pb + bBase);
            m.blocks.push_back(std::move(nb));
        }
        for (Inst I : fu.insts) {
            for (ValueId& o : I.operands) o += vBase;
            for (BlockId& t : I.target)
                if (t != ir::kNone) t += bBase;
            if (I.block != ir::kNone) I.block += bBase;
            if (I.op == Op::Const) I.imm += cBase;
            if (I.op == Op::Uniform) I.imm += uniformBase[k];
            if (I.op == Op::Sample) I.imm += sBase;
            m.insts.push_back(std::move(I));
        }
        Spliced& s = sp[k];
        s.entry = bBase;
        s.join = static_cast<BlockId>(m.blocks.size());
        m.blocks.emplace_back();
        if (k > 0) {  // the previous join leads here
            m.blocks[s.entry].preds.push_back(sp[k - 1].join);
        }
        const int offset = copies[k].frameOffset;
        if (offset != 0) {
            // The copy runs at frame + offset: its frame built-ins become that, and its reads at
            // the kernel's frame (no frame operand) read at it.
            Inst fb;
            fb.op = Op::Builtin;
            fb.type = Type::intType();
            fb.imm = static_cast<std::int32_t>(BuiltinVar::Frame);
            const ValueId c = constant(s.entry, static_cast<double>(offset), Type::intType());
            const ValueId frame = atEntry(s.entry, std::move(fb));
            Inst sum;
            sum.op = Op::Add;
            sum.type = Type::intType();
            sum.operands = {frame, c};
            s.frame = add(std::move(sum), s.entry);
            // After the built-in and the constant (both at the front).
            auto& list = m.blocks[s.entry].insts;
            list.insert(list.begin() + 2, s.frame);
            for (ValueId v = vBase; v < vBase + fu.insts.size(); ++v) {
                Inst& I = m.insts[v];
                if (I.op == Op::Builtin && I.imm == static_cast<std::int32_t>(BuiltinVar::Frame)) {
                    I.op = Op::Add;
                    I.imm = 0;
                    I.operands = {frame, c};
                } else if (I.op == Op::Sample && I.operands.size() == 2) {
                    I.operands.push_back(s.frame);
                }
            }
        }
        // Its returns jump to its join; its outputs meet there (a phi per channel when there are several).
        std::vector<std::vector<ValueId>> rets;
        for (BlockId b = s.entry; b < s.join; ++b) {
            Inst& t = m.insts[m.blocks[b].insts.back()];
            if (t.op != Op::Ret) continue;
            rets.push_back(t.operands);
            t.op = Op::Br;
            t.operands.clear();
            t.type = Type::voidType();
            t.target[0] = s.join;
            m.blocks[s.join].preds.push_back(b);
        }
        if (rets.empty()) return nullptr;
        std::vector<ValueId> outs(fu.outputs.size());
        for (std::size_t c = 0; c < outs.size(); ++c) {
            if (rets.size() == 1) {
                outs[c] = rets[0][c];
                continue;
            }
            Inst phi;
            phi.op = Op::Phi;
            phi.type = Type::floatType();
            for (const auto& r : rets) phi.operands.push_back(r[c]);
            outs[c] = add(std::move(phi), s.join);
            m.blocks[s.join].insts.push_back(outs[c]);
        }
        // Each channel the reader takes from this copy, computed once in its join.
        const FuseUpstream& up = copies[k].up;
        const int nUk = up.program->host.numInputs();
        ValueId xv = ir::kNone, yv = ir::kNone;
        auto channel = [&](const std::string& name) {
            if (auto it = s.value.find(name); it != s.value.end()) return;
            ValueId v;
            const auto o = std::find(fu.outputs.begin(), fu.outputs.end(), name);
            if (o != fu.outputs.end()) {
                const std::size_t c = static_cast<std::size_t>(o - fu.outputs.begin());
                v = outs[c];
                const auto [lo, hi] = up.clamps[c];
                auto clampTo = [&](float bound, bool low) {
                    const ValueId b = constant(0, static_cast<double>(bound), Type::floatType());
                    Inst test;
                    test.op = Op::Lt;
                    test.type = Type::boolType();
                    test.operands = low ? std::vector<ValueId>{v, b} : std::vector<ValueId>{b, v};
                    const ValueId t = add(std::move(test), s.join);
                    m.blocks[s.join].insts.push_back(t);
                    Inst sel;
                    sel.op = Op::Select;
                    sel.type = Type::floatType();
                    sel.operands = {t, b, v};
                    v = add(std::move(sel), s.join);
                    m.blocks[s.join].insts.push_back(v);
                };
                if (std::isfinite(lo)) clampTo(lo, true);
                if (std::isfinite(hi)) clampTo(hi, false);
            } else if (up.passInput >= 0 && up.passInput < nUk) {  // passed through from its first input
                auto builtin = [&](BuiltinVar which) {
                    Inst I;
                    I.op = Op::Builtin;
                    I.type = Type::intType();
                    I.imm = static_cast<std::int32_t>(which);
                    const ValueId b = add(std::move(I), s.join);
                    m.blocks[s.join].insts.push_back(b);
                    return b;
                };
                if (xv == ir::kNone) xv = builtin(BuiltinVar::X), yv = builtin(BuiltinVar::Y);
                ir::SampleRef r;
                r.input = mapU(k, up.passInput);
                r.channels = {name};
                Inst I;
                I.op = Op::Sample;
                I.type = Type::floatType();
                I.imm = static_cast<std::int32_t>(m.samples.size());
                I.operands = {xv, yv};
                if (s.frame != ir::kNone) I.operands.push_back(s.frame);
                m.samples.push_back(std::move(r));
                v = add(std::move(I), s.join);
                m.blocks[s.join].insts.push_back(v);
            } else {
                v = constant(0, 0.0, Type::floatType());
            }
            s.value[name] = v;
        };
        for (ValueId v = 0; v < fr.insts.size(); ++v)
            if (copyOf[v] == static_cast<int>(k))
                for (const std::string& c : fr.samples[static_cast<std::size_t>(fr.insts[v].imm)].channels) channel(c);
        if (k == 0)
            for (const std::string& c : extra) channel(c);
    }

    // The reader.
    const ValueId valueBase = static_cast<ValueId>(m.insts.size());
    const BlockId blockBase = static_cast<BlockId>(m.blocks.size());
    const std::int32_t constBase = static_cast<std::int32_t>(m.constants.size());
    m.constants.insert(m.constants.end(), fr.constants.begin(), fr.constants.end());
    std::vector<std::int32_t> siteR(fr.samples.size(), -1);
    for (std::size_t i = 0; i < fr.samples.size(); ++i) {
        const ir::SampleRef& s = fr.samples[i];
        if (s.input == slot) continue;
        ir::SampleRef c{s.input, s.channels, s.filter};
        c.input = mapR(s.input);
        siteR[i] = static_cast<std::int32_t>(m.samples.size());
        m.samples.push_back(c);
    }
    for (const ir::Block& b : fr.blocks) {
        ir::Block nb;
        for (ValueId v : b.insts) nb.insts.push_back(v + valueBase);
        for (BlockId pb : b.preds) nb.preds.push_back(pb + blockBase);
        m.blocks.push_back(std::move(nb));
    }
    m.blocks[blockBase].preds.push_back(sp.back().join);
    for (ValueId v = 0; v < fr.insts.size(); ++v) {
        Inst I = fr.insts[v];
        for (ValueId& o : I.operands) o += valueBase;
        for (BlockId& t : I.target)
            if (t != ir::kNone) t += blockBase;
        if (I.block != ir::kNone) I.block += blockBase;
        if (I.op == Op::Const) I.imm += constBase;
        if (I.op == Op::Sample) {
            if (copyOf[v] >= 0) {
                const ir::SampleRef& s = fr.samples[static_cast<std::size_t>(I.imm)];
                const Spliced& c = sp[static_cast<std::size_t>(copyOf[v])];
                I.op = Op::Construct;
                I.imm = 0;
                I.operands.clear();
                for (const std::string& ch : s.channels) I.operands.push_back(c.value.at(ch));
            } else {
                I.imm = siteR[static_cast<std::size_t>(I.imm)];
            }
        } else if (I.op == Op::Ret) {
            for (const std::string& c : extra) I.operands.push_back(sp[0].value.at(c));
        }
        m.insts.push_back(std::move(I));
    }
    // Each join branches on: to the next copy, the last to the reader.
    for (std::size_t k = 0; k < sp.size(); ++k) {
        Inst br;
        br.op = Op::Br;
        br.type = Type::voidType();
        br.target[0] = k + 1 < sp.size() ? sp[k + 1].entry : blockBase;
        m.blocks[sp[k].join].insts.push_back(add(std::move(br), sp[k].join));
    }
    for (Inst& I : m.insts) I.uniform = false;
    m.outputs = fr.outputs;
    m.outputs.insert(m.outputs.end(), extra.begin(), extra.end());
    return p;
}

void finishFused(Program& p, const std::string& key, bool jit) {
    analyzeUniformity(p.function);
    analyzeRanges(p.function);
    analyzeHoisting(p.function);
    p.access = analyzeAccess(p.function, p.host.numInputs());
    p.interp = prepareInterpreter(p.function, p.host);
    for (const ir::Inst& I : p.function.insts)
        if (I.op == ir::Op::Builtin && (I.imm == int(BuiltinVar::FormatWidth) || I.imm == int(BuiltinVar::FormatHeight))) p.usesFormat = true;
#if defined(TC_HAS_JIT)
    if (jit) p.jit = jitCompile(p.function, key);
#else
    (void)jit;
    (void)key;
#endif
}

}  // namespace tc::expr
