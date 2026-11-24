#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/graph/knob.h"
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
// Knobs: the script declares them (`param float gain = 1.0;`, `param vec2 pos;`), and the node
// keeps one graph::Knob per param, constant or animated. Each render evaluates them at its frame.
// Recompiling keeps a knob that was set (or animated) as long as a param with the same name and
// shape is still declared; untouched knobs take the new default. A script that fails to compile
// leaves the knobs as they were.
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

    // The script's knobs, in declaration order (empty until a script compiles).
    std::span<const std::unique_ptr<graph::Knob>> knobs() const { return knobs_; }
    // The knob of param `name`, or null.
    graph::Knob* knob(std::string_view name);
    const graph::Knob* knob(std::string_view name) const;
    // Sets every component of a param to a constant (removing its animation), or keys it at a
    // frame. Throws std::invalid_argument for an unknown param or a wrong count.
    void setParam(std::string_view name, const std::vector<double>& values);
    void setParamKey(std::string_view name, double frame, const std::vector<double>& values,
                     graph::Interp interp = graph::Interp::Smooth);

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
    // The kernel kind, source, every uniform declaration and value, every knob's value at the
    // frame, and the frame window.
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override;

protected:
    KernelNode(int numInputs, expr::KernelKind kind);

    // The inputs and context of one kernel call, from the views the evaluator passed.
    struct CallSetup {
        CallSetup(const KernelNode& node, const graph::RenderContext& ctx, std::span<const image::TileView> views);
        std::vector<std::vector<int>> frames;
        std::vector<expr::InputFrames> inputs;
        expr::UniformValues uniforms;  // the host's values, then the knobs' at the frame (if any)
        expr::ExecContext exec;
    };

    static int kernelFrame(const graph::RenderContext& ctx);
    // Gather kernels: input A's channels the script doesn't write. They pass through unchanged
    // (copied from A at the kernel's frame), so the node needs A there over the output region.
    std::vector<std::string> passThroughChannels(const graph::RenderContext& ctx) const;

    expr::Backend backend_ = expr::Backend::Auto;
    std::shared_ptr<const expr::Program> program_;

private:
    void recompile();
    void rebuildKnobs();
    graph::Knob& knobOrThrow(std::string_view name);
    // Frames (absolute) each input is read at, in the order the evaluator passes views.
    std::vector<std::vector<int>> framesFor(const graph::RenderContext& ctx) const;

    std::string source_;
    expr::HostInterface host_;
    expr::UniformValues uniforms_;  // host-declared uniforms only
    std::vector<std::unique_ptr<graph::Knob>> knobs_;  // parallel to program_->params once compiled
    bool windowSet_ = false;
    int windowFirst_ = 0, windowLast_ = 0;
    expr::Diagnostics diags_;
};

}  // namespace tc::nodes
