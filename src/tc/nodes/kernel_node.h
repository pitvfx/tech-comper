#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/graph/node.h"

namespace tc::nodes {

// What every node running an artist-written kernel (tc::expr DSL) shares: the source and its
// compiled program, uniforms, the frame window, the backend, and the input requests worked out
// from the program. Inputs are named A, B, ... and can be read at any position and frame:
// `A(x + 1, y, frame - 1).rgb`, `A(px, py, frame, cubic).rgb`.
//
// Region and frame requests: reads at constant offsets from x, y and frame request exactly those;
// data-dependent positions request the input's whole RoD, and data-dependent frames request the
// frame window (setFrameWindow). Reads outside what was requested follow the language's edge
// rules: positions clamp to the input's edge, other frames read 0.
//
// `frame` in the kernel is the rendered frame rounded to an int; `width`/`height` are input A's
// RoD size. Kernels run as machine code when the JIT is built in (TC_ENABLE_JIT), else on the
// interpreter; both give identical pixels. Subclasses: Expression (gather), Splat (scatter).
class KernelNode : public graph::ViewNode {
public:
    // Declares a read-only value the kernel can use by name (arrays: name[i]). Its value starts at
    // 0. Recompiles if a source is set. Throws std::invalid_argument for names the kernel can't
    // use (not an identifier, or a built-in, type, function, filter or input name).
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

    // Input A's RoD.
    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    std::vector<core::Box2i> getRegionsOfInterest(const graph::RenderContext& ctx,
                                                  const core::Box2i& outRoi) const override;
    std::optional<graph::FramesNeeded> getFramesNeeded(const graph::RenderContext& ctx) const override;
    // The kernel kind, source, every uniform declaration and value, and the frame window.
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override;

protected:
    KernelNode(int numInputs, expr::KernelKind kind);

    // The inputs and context of one kernel call, from the views the evaluator passed.
    struct CallSetup {
        CallSetup(const KernelNode& node, const graph::RenderContext& ctx, std::span<const image::TileView> views);
        std::vector<std::vector<int>> frames;
        std::vector<expr::InputFrames> inputs;
        expr::ExecContext exec;
    };

    static int kernelFrame(const graph::RenderContext& ctx);

    expr::Backend backend_ = expr::Backend::Auto;
    std::shared_ptr<const expr::Program> program_;

private:
    void recompile();
    // Frames (absolute) each input is read at, in the order the evaluator passes views.
    std::vector<std::vector<int>> framesFor(const graph::RenderContext& ctx) const;

    std::string source_;
    expr::HostInterface host_;
    expr::UniformValues uniforms_;
    bool windowSet_ = false;
    int windowFirst_ = 0, windowLast_ = 0;
    expr::Diagnostics diags_;
};

}  // namespace tc::nodes
