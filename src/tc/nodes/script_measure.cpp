// Script's output params: what the evaluator needs to measure a script (graph::Measurable).
#include <algorithm>

#include "tc/graph/knob.h"
#include "tc/nodes/script.h"

namespace tc::nodes {

// What the values depend on among the knobs: those the measure block's kernel reads.
void Script::rebuildOutputs() {
    outputs_.clear();
    measureUse_ = {};
    readsOwnOutputs_ = false;
    if (!program_ || !program_->measure) return;
    for (const expr::OutputInfo& o : program_->outputParams) {
        graph::NodeOutput n;
        n.name = o.name;
        n.label = o.label;
        n.tooltip = o.tooltip;
        n.typeName = expr::typeName(o.type);
        n.components = o.type.components();
        n.integer = o.type.scalar == expr::Scalar::Int;
        n.hidden = o.hidden;
        n.first = o.firstSlot;
        outputs_.push_back(std::move(n));
        for (const expr::ir::Inst& I : program_->function.insts)
            if (I.op == expr::ir::Op::Uniform && I.imm == o.uniform) readsOwnOutputs_ = true;
    }
    const expr::Program& m = *program_->measure;
    std::vector<bool> used(m.host.uniforms.size(), false);
    for (const expr::ir::Inst& I : m.function.insts) {
        if (I.op == expr::ir::Op::Uniform) used[static_cast<std::size_t>(I.imm)] = true;
        if (I.op == expr::ir::Op::Call &&
            (I.imm >= static_cast<int>(expr::BuiltinFn::PathDraw) || I.imm == static_cast<int>(expr::BuiltinFn::ColorCall)))
            measureUse_.text = true;
    }
    for (const expr::ir::SampleRef& s : m.function.samples)
        for (const std::string& c : s.channels)
            if (c.rfind(expr::kChannelParamPrefix, 0) == 0) measureUse_.text = true;
    auto useName = [&](const std::string& name) {
        for (std::size_t u = 0; u < used.size(); ++u)
            if (m.host.uniforms[u].name == name) used[u] = true;
    };
    for (const expr::InputAccess& a : m.access)
        for (const auto& r : a.frameRefs) used[static_cast<std::size_t>(r.uniform)] = true;
    for (const auto& r : m.frameRadius)
        if (!r.param.empty()) useName(r.param);
    // A param's uniforms follow one another (cameras and circles have several).
    for (std::size_t p = 0; p < program_->params.size(); ++p) {
        const expr::ParamInfo& info = program_->params[p];
        if (info.uniform < 0) continue;
        const std::size_t n = info.camera ? 4 : info.circle ? 3 : 1;
        for (std::size_t k = 0; k < n; ++k)
            if (used[static_cast<std::size_t>(info.uniform) + k]) {
                measureUse_.params.push_back(static_cast<int>(p));
                break;
            }
    }
    const expr::ParamFrames& pf = m.paramFrames;
    for (std::size_t k = 0; k < pf.params.size(); ++k) {
        const expr::ParamInfo& info = program_->params[static_cast<std::size_t>(pf.params[k])];
        const std::size_t n = info.camera ? 4 : info.circle ? 3 : 1;
        for (std::size_t j = 0; j < n; ++j)
            if (used[static_cast<std::size_t>(pf.tableUniforms[k]) + j]) {
                measureUse_.tables.push_back(pf.params[k]);
                break;
            }
    }
}

bool Script::measures(const graph::RenderContext&) const { return program_ && program_->measure && !disabled_ && !hasMissingInputs(); }

void Script::hashMeasure(core::Hasher& h, const graph::RenderContext& ctx) const {
    h.add(std::string_view(source_));
    hashHostUniforms(h);
    for (int i = 0; i < inputCount(); ++i) h.add(input(i) != nullptr);
    h.add(getFormat(ctx)).add(windowSet_).add(windowFirst_).add(windowLast_);
    auto values = [&](int p, double frame) {
        const graph::Knob& k = *knobs_[static_cast<std::size_t>(p)];
        for (int i = 0; i < k.components(); ++i) h.add(k.value(frame, i));
    };
    for (int p : measureUse_.params) values(p, ctx.frame);
    if (!measureUse_.tables.empty()) {
        const auto [first, last] = paramFrameRange(ctx);
        h.add(first).add(last);
        for (int p : measureUse_.tables)
            for (int f = first; f <= last; ++f) values(p, f);
    }
    if (measureUse_.text) {
        h.add(std::string_view(color::Config::current()->id()));
        for (const auto& k : knobs_)
            if (k->kind() == graph::KnobKind::Text || k->kind() == graph::KnobKind::Path) hashKnob(h, *k, ctx.frame);
    }
}

graph::FramesNeeded Script::measureFrames(const graph::RenderContext& ctx) const {
    graph::FramesNeeded out(static_cast<std::size_t>(inputCount()));
    for (int i = 0; i < graphInputs() && i < inputCount(); ++i) {
        const std::vector<int> f = inputFramesFor(ctx, *program_->measure, i, false);
        out[static_cast<std::size_t>(i)].assign(f.begin(), f.end());
    }
    return out;
}

std::vector<core::Box2i> Script::measureRegions(const graph::RenderContext& ctx, const core::Box2i& box) const {
    std::vector<core::Box2i> rois(static_cast<std::size_t>(inputCount()));
    for (int i = 0; i < graphInputs() && i < inputCount(); ++i)
        if (input(i) && program_->measure->access[static_cast<std::size_t>(i)].read)
            rois[static_cast<std::size_t>(i)] = readRegionOf(ctx, *program_->measure, i, box, input(i)->getRegionOfDefinition(ctx), false);
    return rois;
}

std::vector<image::ChannelSet> Script::measureChannels(const graph::RenderContext&) const {
    std::vector<image::ChannelSet> out(static_cast<std::size_t>(inputCount()));
    for (const expr::ir::SampleRef& s : program_->measure->function.samples)
        if (s.input >= 0 && s.input < graphInputs() && s.input < inputCount())
            for (const std::string& c : s.channels) out[static_cast<std::size_t>(s.input)].insert(readChannel(c));
    return out;
}

void Script::measurePiece(const graph::RenderContext& ctx, std::span<const image::TileView> inputs, const core::Box2i& piece,
                          std::span<core::MeasureSlot> slots) const {
    std::vector<std::vector<int>> frames;
    for (const auto& list : measureFrames(ctx)) {
        frames.emplace_back();
        for (double f : list) frames.back().push_back(static_cast<int>(f));
    }
    const CallSetup call(*this, ctx, inputs, std::move(frames), false);
    expr::executeMeasure(*program_->measure, call.exec, piece, slots, backend_);
}

graph::MeasureValues Script::finishMeasure(std::span<const std::vector<core::MeasureSlot>> pieces) const {
    graph::MeasureValues out(static_cast<std::size_t>(program_->measureSlots()), 0.0);
    for (const expr::OutputInfo& o : program_->outputParams) {
        const bool isInt = o.type.scalar == expr::Scalar::Int;
        for (int c = 0; c < o.type.components(); ++c) {
            const std::size_t s = static_cast<std::size_t>(o.firstSlot + c);
            core::MeasureSlot total;
            for (const auto& p : pieces) core::merge(total, p[s], o.reduction, isInt);
            out[s] = core::finish(total, isInt, o.type.scalar == expr::Scalar::Float);
        }
    }
    return out;
}

}  // namespace tc::nodes
