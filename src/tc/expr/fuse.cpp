#include "tc/expr/fuse.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "tc/expr/analysis.h"

namespace tc::expr {

using ir::BlockId;
using ir::Inst;
using ir::Op;
using ir::ValueId;

std::shared_ptr<Program> fuse(const Program& reader, int slot, const FuseUpstream& up, const std::vector<std::string>& extra) {
    const ir::Function& fr = reader.function;
    const ir::Function& fu = up.program->function;
    const HostInterface& hr = reader.host;
    const HostInterface& hu = up.program->host;
    if (hr.kind != KernelKind::Gather || hu.kind != KernelKind::Gather || !fu.arrays.empty() || fr.blocks.empty() || fu.blocks.empty() ||
        !fr.blocks[0].preds.empty() || slot < 0 || slot >= hr.numInputs() || up.clamps.size() != fu.outputs.size())
        return nullptr;
    const int nR = hr.numInputs(), nU = hu.numInputs();
    auto mapR = [&](int i) { return slot == 0 ? (i == 0 ? -1 : nU + i - 1) : i; };
    auto mapU = [&](int i) { return slot == 0 ? i : nR + i; };

    auto p = std::make_shared<Program>();
    p->host.kind = KernelKind::Gather;
    if (slot == 0) {
        p->host.inputs = hu.inputs;
        for (int i = 1; i < nR; ++i) p->host.inputs.push_back(hr.inputs[static_cast<std::size_t>(i)]);
    } else {
        p->host.inputs = hr.inputs;
        p->host.inputs.insert(p->host.inputs.end(), hu.inputs.begin(), hu.inputs.end());
    }
    p->host.uniforms = hr.uniforms;
    p->host.uniforms.insert(p->host.uniforms.end(), hu.uniforms.begin(), hu.uniforms.end());
    const std::int32_t uniformBase = static_cast<std::int32_t>(hr.uniforms.size());

    ir::Function& m = p->function;
    m.arrays = fr.arrays;
    m.constants = fu.constants;
    const std::int32_t constBase = static_cast<std::int32_t>(m.constants.size());
    m.constants.insert(m.constants.end(), fr.constants.begin(), fr.constants.end());
    for (const std::string& n : hu.inputs) m.inputNames.push_back(n);
    m.uniformNames = fr.uniformNames;
    for (const std::string& n : fu.uniformNames) m.uniformNames.push_back("up." + n);

    // Sample sites: up's, then the reader's that stay (reads of `slot` are replaced).
    std::vector<std::int32_t> siteR(fr.samples.size(), -1);
    for (const ir::SampleRef& s : fu.samples) {
        ir::SampleRef c{s.input, s.channels, s.filter};
        c.input = mapU(s.input);
        m.samples.push_back(c);
    }
    for (std::size_t i = 0; i < fr.samples.size(); ++i) {
        const ir::SampleRef& s = fr.samples[i];
        if (s.input == slot) continue;
        ir::SampleRef c{s.input, s.channels, s.filter};
        c.input = mapR(s.input);
        siteR[i] = static_cast<std::int32_t>(m.samples.size());
        m.samples.push_back(c);
    }

    // Values: up's (ids as they are), the reader's (+ valueBase), then new ones. Blocks: up's,
    // the join, the reader's (+ blockBase).
    const ValueId valueBase = static_cast<ValueId>(fu.insts.size());
    const BlockId join = static_cast<BlockId>(fu.blocks.size());
    const BlockId blockBase = join + 1;
    m.insts = fu.insts;
    m.blocks = fu.blocks;
    m.blocks.emplace_back();  // the join
    for (const ir::Block& b : fr.blocks) {
        ir::Block nb;
        for (ValueId v : b.insts) nb.insts.push_back(v + valueBase);
        for (BlockId pb : b.preds) nb.preds.push_back(pb + blockBase);
        m.blocks.push_back(std::move(nb));
    }
    m.blocks[blockBase].preds.push_back(join);
    for (Inst I : fr.insts) {
        for (ValueId& o : I.operands) o += valueBase;
        for (BlockId& t : I.target)
            if (t != ir::kNone) t += blockBase;
        if (I.block != ir::kNone) I.block += blockBase;
        if (I.op == Op::Const) I.imm += constBase;
        m.insts.push_back(std::move(I));
    }
    for (Inst& I : m.insts) {
        I.uniform = false;
        if (&I - m.insts.data() < static_cast<std::ptrdiff_t>(valueBase) && I.op == Op::Uniform) I.imm += uniformBase;
        if (I.op == Op::Sample) {
            const bool fromUp = &I - m.insts.data() < static_cast<std::ptrdiff_t>(valueBase);
            if (!fromUp) {
                const std::int32_t s = siteR[static_cast<std::size_t>(I.imm)];
                if (s >= 0) I.imm = s;
            }
        }
    }

    auto add = [&](Inst I, BlockId b) {
        I.block = b;
        const ValueId v = static_cast<ValueId>(m.insts.size());
        m.insts.push_back(std::move(I));
        return v;
    };
    auto constant = [&](float value) {  // in the entry block
        Inst I;
        I.op = Op::Const;
        I.type = Type::floatType();
        I.imm = static_cast<std::int32_t>(m.constants.size());
        m.constants.push_back(static_cast<double>(value));
        const ValueId v = add(std::move(I), 0);
        m.blocks[0].insts.insert(m.blocks[0].insts.begin(), v);
        return v;
    };

    // up's returns jump to the join; its outputs meet there (a phi per channel when there are several).
    std::vector<std::vector<ValueId>> rets;  // per return: one value per up output
    for (BlockId b = 0; b < join; ++b) {
        Inst& t = m.insts[m.blocks[b].insts.back()];
        if (t.op != Op::Ret) continue;
        rets.push_back(t.operands);
        t.op = Op::Br;
        t.operands.clear();
        t.type = Type::voidType();
        t.target[0] = join;
        m.blocks[join].preds.push_back(b);
    }
    if (rets.empty()) return nullptr;  // no way out (can't happen for a gather)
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
        outs[c] = add(std::move(phi), join);
        m.blocks[join].insts.push_back(outs[c]);
    }
    // Each channel the reader takes from up, computed once in the join.
    std::map<std::string, ValueId> value;
    ValueId xv = ir::kNone, yv = ir::kNone;
    auto channel = [&](const std::string& name) {
        if (auto it = value.find(name); it != value.end()) return it->second;
        ValueId v;
        const auto o = std::find(fu.outputs.begin(), fu.outputs.end(), name);
        if (o != fu.outputs.end()) {
            const std::size_t c = static_cast<std::size_t>(o - fu.outputs.begin());
            v = outs[c];
            const auto [lo, hi] = up.clamps[c];
            auto clampTo = [&](float bound, bool low) {
                const ValueId b = constant(bound);
                Inst test;
                test.op = Op::Lt;
                test.type = Type::boolType();
                test.operands = low ? std::vector<ValueId>{v, b} : std::vector<ValueId>{b, v};
                const ValueId t = add(std::move(test), join);
                m.blocks[join].insts.push_back(t);
                Inst sel;
                sel.op = Op::Select;
                sel.type = Type::floatType();
                sel.operands = {t, b, v};
                v = add(std::move(sel), join);
                m.blocks[join].insts.push_back(v);
            };
            if (std::isfinite(lo)) clampTo(lo, true);
            if (std::isfinite(hi)) clampTo(hi, false);
        } else if (up.passInput >= 0 && up.passInput < nU) {  // passed through from up's first input
            auto builtin = [&](BuiltinVar which) {
                Inst I;
                I.op = Op::Builtin;
                I.type = Type::intType();
                I.imm = static_cast<std::int32_t>(which);
                const ValueId b = add(std::move(I), join);
                m.blocks[join].insts.push_back(b);
                return b;
            };
            if (xv == ir::kNone) xv = builtin(BuiltinVar::X), yv = builtin(BuiltinVar::Y);
            ir::SampleRef s;
            s.input = mapU(up.passInput);
            s.channels = {name};
            Inst I;
            I.op = Op::Sample;
            I.type = Type::floatType();
            I.imm = static_cast<std::int32_t>(m.samples.size());
            I.operands = {xv, yv};
            m.samples.push_back(std::move(s));
            v = add(std::move(I), join);
            m.blocks[join].insts.push_back(v);
        } else {
            v = constant(0.0f);
        }
        value[name] = v;
        return v;
    };
    // Every channel first (all in the join, before its branch), then the reads become them.
    for (const ir::SampleRef& s : fr.samples)
        if (s.input == slot)
            for (const std::string& c : s.channels) channel(c);
    for (const std::string& c : extra) channel(c);
    {
        Inst br;
        br.op = Op::Br;
        br.type = Type::voidType();
        br.target[0] = blockBase;
        m.blocks[join].insts.push_back(add(std::move(br), join));
    }
    for (ValueId v = valueBase; v < valueBase + fr.insts.size(); ++v) {
        Inst& I = m.insts[v];
        if (I.op == Op::Sample && fr.samples[static_cast<std::size_t>(fr.insts[v - valueBase].imm)].input == slot) {
            const ir::SampleRef& s = fr.samples[static_cast<std::size_t>(fr.insts[v - valueBase].imm)];
            I.op = Op::Construct;
            I.imm = 0;
            I.operands.clear();
            for (const std::string& c : s.channels) I.operands.push_back(value.at(c));
        } else if (I.op == Op::Ret) {
            for (const std::string& c : extra) I.operands.push_back(value.at(c));
        }
    }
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
