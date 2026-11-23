#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/graph/node.h"

namespace tc::nodes {

// Runs an artist-written kernel (tc::expr DSL) for every pixel. Inputs are named A, B, ... and can
// be read at any position and frame: `A(x + 1, y, frame - 1).rgb`. The kernel returns the rgba
// output as a vec4.
//
// Region and frame requests come from the compiled program: reads at constant offsets from
// x, y and frame request exactly those; data-dependent positions request the input's whole RoD,
// and data-dependent frames request the node's frame window (setFrameWindow). Reads outside what
// was requested follow the language's edge rules: positions clamp to the input's edge, other
// frames read 0.
//
// `frame` in the kernel is the rendered frame rounded to an int; `width`/`height` are input A's
// RoD size. Kernels run as machine code when the JIT is built in (TC_ENABLE_JIT), else on the
// interpreter; both give identical pixels.
class Expression final : public graph::ViewNode {
public:
    explicit Expression(int numInputs = 1);

    std::string_view typeName() const override { return "Expression"; }

    // Declares a read-only value the kernel can use by name (arrays: name[i]). Its value starts at
    // 0. Recompiles if a source is set. Throws std::invalid_argument for names the kernel can't
    // use (not an identifier, or a built-in, type, function or input name).
    void declareUniform(const std::string& name, expr::Type type, int arrayLength = 0);
    // components * max(arrayLength, 1) numbers, row-major for matrices. Throws
    // std::invalid_argument for an undeclared name or a wrong count.
    void setUniform(std::string_view name, std::vector<double> values);

    // Compiles. On errors the node renders black; the diagnostics say why (line:col).
    const expr::Diagnostics& setSource(std::string source);
    // Frames, relative to the current one, that reads with a computed frame may need
    // (e.g. -10, 10 for a loop over frame - 10 .. frame + 10).
    void setFrameWindow(int first, int last);
    // Which backend runs the kernel (default Auto: the JIT when available). Not part of the cache
    // key: both backends produce identical pixels. For tests and benchmarks.
    void setBackend(expr::Backend backend) { backend_ = backend; }

    const std::string& source() const { return source_; }
    const expr::Diagnostics& diagnostics() const { return diags_; }
    bool ok() const { return program_ != nullptr; }
    const expr::Program* program() const { return program_.get(); }

    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    image::ChannelSet getChannels(const graph::RenderContext&) const override { return image::rgbaChannels(); }
    std::vector<core::Box2i> getRegionsOfInterest(const graph::RenderContext& ctx,
                                                  const core::Box2i& outRoi) const override;
    std::optional<graph::FramesNeeded> getFramesNeeded(const graph::RenderContext& ctx) const override;
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override;
    void renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                         image::ImageBuffer& out) const override;

private:
    void recompile();
    // Frames (absolute) each input is read at, in the order the evaluator passes views.
    std::vector<std::vector<int>> framesFor(const graph::RenderContext& ctx) const;

    std::string source_;
    expr::HostInterface host_;
    expr::UniformValues uniforms_;
    bool windowSet_ = false;
    int windowFirst_ = 0, windowLast_ = 0;
    expr::Backend backend_ = expr::Backend::Auto;
    std::shared_ptr<const expr::Program> program_;
    expr::Diagnostics diags_;
};

}  // namespace tc::nodes
