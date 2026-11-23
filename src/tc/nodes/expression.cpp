#include "tc/nodes/expression.h"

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
    static constexpr std::string_view keywords[] = {"if", "else", "for", "while", "break", "continue", "return", "let", "true", "false"};
    for (std::string_view k : keywords)
        if (s == k) return true;
    for (std::string_view k : expr::kBuiltinVarNames)
        if (s == k) return true;
    for (std::string_view k : expr::kBuiltinFnNames)
        if (s == k) return true;
    if (expr::parseTypeName(s)) return true;
    if (expr::parseFilter(s)) return true;
    for (int i = 0; i < numInputs; ++i)
        if (s == expr::inputName(i)) return true;
    return false;
}

std::size_t valueCount(const expr::UniformDecl& d) {
    return static_cast<std::size_t>(d.type.components()) * static_cast<std::size_t>(std::max(d.arrayLength, 1));
}

// The rendered frame as the kernel sees it.
int kernelFrame(const graph::RenderContext& ctx) { return static_cast<int>(std::lround(ctx.frame)); }

}  // namespace

Expression::Expression(int numInputs) : ViewNode(numInputs) { host_.numInputs = numInputs; }

void Expression::declareUniform(const std::string& name, expr::Type type, int arrayLength) {
    if (!isIdentifier(name) || reservedName(name, host_.numInputs))
        throw std::invalid_argument("Expression: '" + name + "' can't be used as a uniform name");
    if (type.isVoid() || type.scalar == expr::Scalar::UntypedReal || arrayLength < 0)
        throw std::invalid_argument("Expression: invalid type for uniform '" + name + "'");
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

void Expression::setUniform(std::string_view name, std::vector<double> values) {
    auto it = std::find_if(host_.uniforms.begin(), host_.uniforms.end(), [&](const auto& u) { return u.name == name; });
    if (it == host_.uniforms.end())
        throw std::invalid_argument("Expression: no uniform '" + std::string(name) + "' is declared");
    if (values.size() != valueCount(*it))
        throw std::invalid_argument("Expression: uniform '" + std::string(name) + "' needs " +
                                    std::to_string(valueCount(*it)) + " values, got " + std::to_string(values.size()));
    uniforms_[static_cast<std::size_t>(it - host_.uniforms.begin())] = std::move(values);
}

const expr::Diagnostics& Expression::setSource(std::string source) {
    source_ = std::move(source);
    recompile();
    return diags_;
}

void Expression::setFrameWindow(int first, int last) {
    windowSet_ = true;
    windowFirst_ = std::min(first, last);
    windowLast_ = std::max(first, last);
    if (!source_.empty()) recompile();  // the frame-window warning depends on it
}

void Expression::recompile() {
    expr::CompileResult r = expr::compile(source_, host_);
    program_ = std::move(r.program);
    diags_ = std::move(r.diagnostics);
    if (!program_ || windowSet_) return;
    for (int i = 0; i < host_.numInputs; ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        if (a.read && !a.framesBounded)
            diags_.warning(a.unboundedFrameAt, "the frame of this " + expr::inputName(i) +
                                                   "(...) read is computed, so the node can't tell which frames to load; "
                                                   "set a frame window, or frames other than the current one read 0");
    }
}

core::Box2i Expression::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return input(0) ? input(0)->getRegionOfDefinition(ctx) : core::Box2i{};
}

std::vector<core::Box2i> Expression::getRegionsOfInterest(const graph::RenderContext& ctx,
                                                          const core::Box2i& outRoi) const {
    std::vector<core::Box2i> rois(static_cast<std::size_t>(inputCount()));
    if (!program_) return rois;
    for (int i = 0; i < inputCount(); ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        if (!input(i) || !a.read) continue;
        const core::Box2i rod = input(i)->getRegionOfDefinition(ctx);
        if (!a.roiBounded || rod.empty()) {
            rois[static_cast<std::size_t>(i)] = rod;
            continue;
        }
        // Reads at x + dx, y + dy, each clamped into the RoD (the edge rule). Clamping is
        // monotonic, so clamping the box's corners bounds every clamped read.
        const core::Box2i r{outRoi.x1 + a.dxMin, outRoi.y1 + a.dyMin, outRoi.x2 + a.dxMax, outRoi.y2 + a.dyMax};
        rois[static_cast<std::size_t>(i)] = {std::clamp(r.x1, rod.x1, rod.x2 - 1), std::clamp(r.y1, rod.y1, rod.y2 - 1),
                                             std::clamp(r.x2 - 1, rod.x1, rod.x2 - 1) + 1,
                                             std::clamp(r.y2 - 1, rod.y1, rod.y2 - 1) + 1};
    }
    return rois;
}

std::vector<std::vector<int>> Expression::framesFor(const graph::RenderContext& ctx) const {
    std::vector<std::vector<int>> frames(static_cast<std::size_t>(inputCount()));
    if (!program_) return frames;
    const int f0 = kernelFrame(ctx);
    for (int i = 0; i < inputCount(); ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        if (!a.read) continue;
        std::vector<int> offsets = a.frameOffsets;
        if (!a.framesBounded && windowSet_)
            for (int o = windowFirst_; o <= windowLast_; ++o) offsets.push_back(o);
        std::sort(offsets.begin(), offsets.end());
        offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
        for (int o : offsets) frames[static_cast<std::size_t>(i)].push_back(f0 + o);
    }
    return frames;
}

std::optional<graph::FramesNeeded> Expression::getFramesNeeded(const graph::RenderContext& ctx) const {
    graph::FramesNeeded out;
    for (const auto& list : framesFor(ctx)) out.emplace_back(list.begin(), list.end());
    return out;
}

void Expression::hashParams(core::Hasher& h, const graph::RenderContext&) const {
    h.add(std::string_view(source_));
    h.add(host_.uniforms.size());
    for (std::size_t u = 0; u < host_.uniforms.size(); ++u) {
        const expr::UniformDecl& d = host_.uniforms[u];
        h.add(std::string_view(d.name)).add(d.type.scalar).add(d.type.rows).add(d.type.cols).add(d.arrayLength);
        h.add(uniforms_[u].size());
        if (!uniforms_[u].empty()) h.add(uniforms_[u].data(), uniforms_[u].size() * sizeof(double));
    }
    h.add(windowSet_).add(windowFirst_).add(windowLast_);
}

void Expression::renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                                 image::ImageBuffer& out) const {
    if (!program_) return;  // compile error: black (out starts zeroed)
    const std::vector<std::vector<int>> frames = framesFor(ctx);
    std::vector<expr::InputFrames> in(frames.size());
    std::size_t next = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        in[i].views = inputs.subspan(next, frames[i].size());
        in[i].frames = frames[i];
        next += frames[i].size();
    }
    const core::Box2i rod = getRegionOfDefinition(ctx);
    expr::ExecContext ec;
    ec.frame = kernelFrame(ctx);
    ec.width = rod.width();
    ec.height = rod.height();
    ec.inputs = in;
    ec.uniforms = &uniforms_;
    expr::execute(*program_, ec, out.bounds(), out, backend_);
}

}  // namespace tc::nodes
