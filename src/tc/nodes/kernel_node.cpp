#include "tc/nodes/kernel_node.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

#include "tc/expr/host.h"

namespace tc::nodes {

namespace {

bool isIdentifier(std::string_view s) {
    if (s.empty() || std::isdigit(static_cast<unsigned char>(s[0]))) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

bool reservedName(std::string_view s, int numInputs) {
    static constexpr std::string_view keywords[] = {"if", "else", "for", "while", "break", "continue", "return", "let", "true", "false", "param"};
    for (std::string_view k : keywords)
        if (s == k) return true;
    for (std::string_view k : expr::kBuiltinVarNames)
        if (s == k) return true;
    for (std::string_view k : expr::kBuiltinFnNames)
        if (s == k) return true;
    if (expr::parseTypeName(s)) return true;
    if (expr::parseFilter(s)) return true;
    if (s == "splat") return true;
    for (int i = 0; i < numInputs; ++i)
        if (s == expr::inputName(i)) return true;
    return false;
}

std::size_t valueCount(const expr::UniformDecl& d) {
    return static_cast<std::size_t>(d.type.components()) * static_cast<std::size_t>(std::max(d.arrayLength, 1));
}

}  // namespace

int KernelNode::kernelFrame(const graph::RenderContext& ctx) { return static_cast<int>(std::lround(ctx.frame)); }

KernelNode::KernelNode(int numInputs, expr::KernelKind kind) : ViewNode(numInputs) {
    host_.numInputs = numInputs;
    host_.kind = kind;
}

void KernelNode::declareUniform(const std::string& name, expr::Type type, int arrayLength) {
    if (!isIdentifier(name) || reservedName(name, host_.numInputs))
        throw std::invalid_argument("Kernel node: '" + name + "' can't be used as a uniform name");
    if (type.isVoid() || type.scalar == expr::Scalar::UntypedReal || arrayLength < 0)
        throw std::invalid_argument("Kernel node: invalid type for uniform '" + name + "'");
    const expr::UniformDecl decl{name, type, arrayLength};
    auto it = std::find_if(host_.uniforms.begin(), host_.uniforms.end(), [&](const auto& u) { return u.name == name; });
    if (it == host_.uniforms.end()) {
        host_.uniforms.push_back(decl);
        uniforms_.emplace_back(valueCount(decl), 0.0);
    } else {
        *it = decl;
        uniforms_[static_cast<std::size_t>(it - host_.uniforms.begin())].assign(valueCount(decl), 0.0);
    }
    if (!source_.empty()) recompile();
}

void KernelNode::setUniform(std::string_view name, std::vector<double> values) {
    auto it = std::find_if(host_.uniforms.begin(), host_.uniforms.end(), [&](const auto& u) { return u.name == name; });
    if (it == host_.uniforms.end())
        throw std::invalid_argument("Kernel node: no uniform '" + std::string(name) + "' is declared");
    if (values.size() != valueCount(*it))
        throw std::invalid_argument("Kernel node: uniform '" + std::string(name) + "' needs " +
                                    std::to_string(valueCount(*it)) + " values, got " + std::to_string(values.size()));
    uniforms_[static_cast<std::size_t>(it - host_.uniforms.begin())] = std::move(values);
}

const expr::Diagnostics& KernelNode::setSource(std::string source) {
    source_ = std::move(source);
    recompile();
    return diags_;
}

void KernelNode::setFrameWindow(int first, int last) {
    windowSet_ = true;
    windowFirst_ = std::min(first, last);
    windowLast_ = std::max(first, last);
    if (!source_.empty()) recompile();  // the frame-window warning depends on it
}

graph::Knob* KernelNode::knob(std::string_view name) {
    for (auto& k : knobs_)
        if (k->name() == name) return k.get();
    return nullptr;
}

const graph::Knob* KernelNode::knob(std::string_view name) const {
    return const_cast<KernelNode*>(this)->knob(name);
}

graph::Knob& KernelNode::knobOrThrow(std::string_view name) {
    if (graph::Knob* k = knob(name)) return *k;
    std::string have;
    for (const auto& k : knobs_) have += (have.empty() ? "" : ", ") + k->name();
    throw std::invalid_argument("Kernel node: no param '" + std::string(name) + "'" +
                                (have.empty() ? std::string(" (the script declares none)") : " (params: " + have + ")"));
}

void KernelNode::setParam(std::string_view name, const std::vector<double>& values) {
    knobOrThrow(name).setValues(values);
}

void KernelNode::setParamKey(std::string_view name, double frame, const std::vector<double>& values, graph::Interp interp) {
    knobOrThrow(name).setKeys(frame, values, interp);
}

void KernelNode::rebuildKnobs() {
    std::vector<std::unique_ptr<graph::Knob>> next;
    for (const expr::ParamInfo& p : program_->params) {
        const graph::KnobKind kind = p.type.scalar == expr::Scalar::Bool  ? graph::KnobKind::Bool
                                     : p.type.scalar == expr::Scalar::Int ? graph::KnobKind::Int
                                                                          : graph::KnobKind::Real;
        auto old = std::find_if(knobs_.begin(), knobs_.end(), [&](const auto& k) { return k && k->name() == p.name; });
        // Keep what the artist set; an untouched knob follows the script's (possibly new) default.
        if (old != knobs_.end() && (*old)->kind() == kind && static_cast<std::size_t>((*old)->components()) == p.defaults.size() &&
            !(*old)->isDefault())
            next.push_back(std::move(*old));
        else
            next.push_back(std::make_unique<graph::Knob>(p.name, kind, p.defaults));
    }
    knobs_ = std::move(next);
}

void KernelNode::recompile() {
    expr::CompileResult r = expr::compile(source_, host_);
    program_ = std::move(r.program);
    diags_ = std::move(r.diagnostics);
    if (program_) rebuildKnobs();
    if (!program_ || windowSet_) return;
    for (int i = 0; i < host_.numInputs; ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        if (a.read && !a.framesBounded)
            diags_.warning(a.unboundedFrameAt, "the frame of this " + expr::inputName(i) +
                                                   "(...) read is computed, so the node can't tell which frames to load; "
                                                   "set a frame window, or frames other than the current one read 0");
    }
}

std::vector<std::string> KernelNode::passThroughChannels(const graph::RenderContext& ctx) const {
    std::vector<std::string> out;
    if (!program_ || host_.kind != expr::KernelKind::Gather || inputCount() == 0 || !input(0)) return out;
    const auto& written = program_->function.outputs;
    for (const std::string& c : input(0)->getChannels(ctx))
        if (std::find(written.begin(), written.end(), c) == written.end()) out.push_back(c);
    return out;
}

core::Box2i KernelNode::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return input(0) ? input(0)->getRegionOfDefinition(ctx) : core::Box2i{};
}

std::vector<core::Box2i> KernelNode::getRegionsOfInterest(const graph::RenderContext& ctx,
                                                          const core::Box2i& outRoi) const {
    std::vector<core::Box2i> rois(static_cast<std::size_t>(inputCount()));
    if (!program_) return rois;
    // Pass-through channels are copied from A at each output pixel.
    const bool passThrough = !passThroughChannels(ctx).empty();
    for (int i = 0; i < inputCount(); ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        const bool copy = i == 0 && passThrough;
        if (!input(i) || (!a.read && !copy)) continue;
        const core::Box2i rod = input(i)->getRegionOfDefinition(ctx);
        if (!a.read) {
            rois[static_cast<std::size_t>(i)] = outRoi.intersect(rod);
            continue;
        }
        if (!a.roiBounded || rod.empty()) {
            rois[static_cast<std::size_t>(i)] = rod;
            continue;
        }
        // Reads at x + dx, y + dy, each clamped into the RoD (the edge rule). Clamping is
        // monotonic, so clamping the box's corners bounds every clamped read.
        const core::Box2i r{outRoi.x1 + a.dxMin, outRoi.y1 + a.dyMin, outRoi.x2 + a.dxMax, outRoi.y2 + a.dyMax};
        core::Box2i roi{std::clamp(r.x1, rod.x1, rod.x2 - 1), std::clamp(r.y1, rod.y1, rod.y2 - 1),
                        std::clamp(r.x2 - 1, rod.x1, rod.x2 - 1) + 1, std::clamp(r.y2 - 1, rod.y1, rod.y2 - 1) + 1};
        if (copy) roi = roi.unite(outRoi.intersect(rod));
        rois[static_cast<std::size_t>(i)] = roi;
    }
    return rois;
}

std::vector<std::vector<int>> KernelNode::framesFor(const graph::RenderContext& ctx) const {
    std::vector<std::vector<int>> frames(static_cast<std::size_t>(inputCount()));
    if (!program_) return frames;
    const int f0 = kernelFrame(ctx);
    const bool passThrough = !passThroughChannels(ctx).empty();
    for (int i = 0; i < inputCount(); ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        const bool copy = i == 0 && passThrough;
        if (!a.read && !copy) continue;
        std::vector<int> offsets = a.read ? a.frameOffsets : std::vector<int>{};
        if (copy) offsets.push_back(0);
        if (a.read && !a.framesBounded && windowSet_)
            for (int o = windowFirst_; o <= windowLast_; ++o) offsets.push_back(o);
        std::sort(offsets.begin(), offsets.end());
        offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
        for (int o : offsets) frames[static_cast<std::size_t>(i)].push_back(f0 + o);
    }
    return frames;
}

std::optional<graph::FramesNeeded> KernelNode::getFramesNeeded(const graph::RenderContext& ctx) const {
    graph::FramesNeeded out;
    for (const auto& list : framesFor(ctx)) out.emplace_back(list.begin(), list.end());
    return out;
}

void KernelNode::hashParams(core::Hasher& h, const graph::RenderContext& ctx) const {
    h.add(host_.kind);
    h.add(std::string_view(source_));
    h.add(host_.uniforms.size());
    for (std::size_t u = 0; u < host_.uniforms.size(); ++u) {
        const expr::UniformDecl& d = host_.uniforms[u];
        h.add(std::string_view(d.name)).add(d.type.scalar).add(d.type.rows).add(d.type.cols).add(d.arrayLength);
        h.add(uniforms_[u].size());
        if (!uniforms_[u].empty()) h.add(uniforms_[u].data(), uniforms_[u].size() * sizeof(double));
    }
    h.add(knobs_.size());
    for (const auto& k : knobs_) {
        h.add(std::string_view(k->name())).add(k->components());
        for (int i = 0; i < k->components(); ++i) h.add(k->value(ctx.frame, i));
    }
    h.add(windowSet_).add(windowFirst_).add(windowLast_);
}

KernelNode::CallSetup::CallSetup(const KernelNode& node, const graph::RenderContext& ctx,
                                 std::span<const image::TileView> views)
    : frames(node.framesFor(ctx)), inputs(frames.size()) {
    std::size_t next = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        inputs[i].views = views.subspan(next, frames[i].size());
        inputs[i].frames = frames[i];
        next += frames[i].size();
    }
    const core::Box2i rod = node.input(0) ? node.input(0)->getRegionOfDefinition(ctx) : core::Box2i{};
    exec.frame = kernelFrame(ctx);
    exec.width = rod.width();
    exec.height = rod.height();
    exec.inputs = inputs;
    exec.uniforms = &node.uniforms_;
    if (node.program_ && !node.program_->params.empty()) {
        uniforms = node.uniforms_;
        uniforms.resize(node.program_->host.uniforms.size());
        for (std::size_t k = 0; k < node.program_->params.size() && k < node.knobs_.size(); ++k) {
            const graph::Knob& knob = *node.knobs_[k];
            std::vector<double>& dst = uniforms[static_cast<std::size_t>(node.program_->params[k].uniform)];
            dst.resize(static_cast<std::size_t>(knob.components()));
            knob.values(ctx.frame, dst);
        }
        exec.uniforms = &uniforms;
    }
}

}  // namespace tc::nodes
