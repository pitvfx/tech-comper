#pragma once

#include <array>
#include <memory>
#include <map>
#include <optional>
#include <utility>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tc/color/color.h"
#include "tc/expr/compile.h"
#include "tc/expr/path.h"
#include "tc/graph/knob.h"
#include "tc/graph/measure.h"
#include "tc/graph/node.h"

namespace tc::nodes {

// The node that runs an artist-written script (tc::expr DSL). The script declares its inputs
// (`input plate;`, `input depthPass;`) and reads them at any position and frame:
// `plate(x + 1, y, frame - 1).rgb`, `plate(px, py, frame, cubic).rgb`, `in` (= the first input at
// (x, y)). The first input sets the image size and the channels that pass through.
//
// Gather (the script sets `out`, or returns): runs per output pixel. `out` has any channels
// (`out.rgb = ...`, `out.depth.Z = ...`); each starts at the first input's value. The output channels are
// the first input's plus any new ones the script writes; unwritten ones pass through from A.
//
// Scatter (the script calls write(px, py[, z], value[, weight][, filter])): runs per source pixel
// (the first input's RoD) and accumulates writes. Output: rgba plus "write.weight" (the summed weight, 0 =
// hole) and "write.depth" (nearest depth of depth-tested writes, +inf where none). Mode Normalized
// gives sum(w * v) / sum(w) where |sum(w)| > 1e-6 (else 0); Additive gives sum(w * v). Filters
// with negative lobes (cubic, lanczos...) are fine additively; normalised, they ring near holes.
// Depth-tested writes use a soft z-buffer: only writes within depthTolerance (relative, default
// 2%) of the nearest depth on a pixel accumulate, so the script runs twice. Accumulation is in
// double in a fixed order, so the result is deterministic; any output pixel can depend on any
// source pixel, so a scatter renders its whole image at once (rendersWholeImage).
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
// Inputs are required unless declared `optional input`: while a required one isn't connected the
// image is empty (missingInputs() says which). Without inputs, or with an optional first input
// unconnected, the image is the format box (setFormat): `out = 1.0` is a constant colour.
//
// `frame` in the kernel is the rendered frame rounded to an int; `width`/`height` are the RoD's
// size. Kernels run as machine code when the JIT is built in (TC_ENABLE_JIT), else on the
// interpreter; both give identical pixels.
class Script final : public graph::ViewNode, public graph::Measurable {
public:
    enum class Mode { Normalized, Additive };

    // No inputs until a script declares them (`input plate;`): the node's input slots follow the
    // script's declarations, in order, after each successful compile.
    Script();

    // The declared inputs, in slot order.
    std::vector<std::string> inputNames() const;
    // Connect by slot or by name. Connections follow names across script edits (reordering keeps
    // them, renaming or removing an input drops its connection). Before any script compiles, a
    // connection by name is remembered and made when the first script that compiles declares it.
    // Otherwise they throw for a slot or name the script doesn't declare.
    void setInput(int i, const graph::Node* node) override;
    void setInput(std::string_view name, const graph::Node* node);
    // The declared input's name ("plate"; an input array's elements "plates[0]", ...).
    std::string inputLabel(int i) const override;
    std::string inputTitle(int i) const override;
    std::string inputTooltip(int i) const override;
    // An input array (`input plates[];`) has a slot per element up to the last one connected,
    // plus one free slot after them: connecting it adds the next. Connecting or disconnecting
    // the last element recompiles the script (plates.length is a constant in it). A label
    // "plates[k]" past the end grows the array to reach it.
    int inputIndex(std::string_view label) override;
    // Required inputs (declared without `optional`) that aren't connected, and a required input
    // array with no element connected ("plates[]"). The node's image is then empty.
    std::vector<std::string> missingInputs() const override;

    std::string_view typeName() const override { return "Script"; }

    // The image when the first input isn't connected: its own format, or (empty, the default)
    // the scene format of the graph it is in (Graph::format; none outside a graph: nothing renders).
    void setFormat(core::Box2i format) {
        aboutToChange();
        format_ = format;
    }
    core::Box2i format() const { return format_; }
    // format(), else the graph's scene format.
    core::Box2i effectiveFormat() const;

    // Scatter scripts: how writes resolve, and the relative depth tolerance (a depth-tested write
    // counts if z <= zNearest + tolerance * |zNearest|; throws std::invalid_argument if negative or
    // not finite).
    void setMode(Mode mode) {
        aboutToChange();
        mode_ = mode;
    }
    Mode mode() const { return mode_; }
    void setDepthTolerance(double tolerance);
    double depthTolerance() const { return depthTolerance_; }
    // Output clamps, applied to the channels the script writes (channels passed through from the
    // first input are left alone): black clamps rgb below at 0, white above at 1 (both off by
    // default); alpha clamps rgba.alpha to [0, 1] (on by default: a matte outside 0..1 is rarely
    // wanted). NaN stays NaN. Scatters clamp the resolved rgba (not write.weight / write.depth).
    // Setters notify the graph when the value changes.
    void setClampBlack(bool on);
    void setClampWhite(bool on);
    void setClampAlpha(bool on);
    bool clampBlack() const { return clampBlack_; }
    bool clampWhite() const { return clampWhite_; }
    bool clampAlpha() const { return clampAlpha_; }
    // Disabled (Nuke's disable switch): the first input passes through unchanged (isIdentity);
    // without one, black rgba over the format. The script and knobs stay; required inputs may be
    // left unconnected. Hashed; notifies (undoable).
    bool disabled() const { return disabled_; }
    void setDisabled(bool on);
    std::optional<int> isIdentity(const graph::RenderContext&) const override;
    // True when the compiled script writes with write().
    bool isScatter() const { return program_ && program_->host.kind == expr::KernelKind::Splat; }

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
    // frame, and notifies the graph. Throws std::invalid_argument for an unknown param or a
    // wrong count. (Editing a knob() directly doesn't notify: call notifyChanged() after.)
    void setParam(std::string_view name, const std::vector<double>& values);
    void setParamKey(std::string_view name, double frame, const std::vector<double>& values,
                     graph::Interp interp = graph::Interp::Smooth);
    // A colorspace param's value (`param colorspace src;`): a colorspace's name (empty: the
    // default, or the working space). Throws std::invalid_argument for other params.
    void setParamText(std::string_view name, std::string text);
    // A path param's points (graph::kPathComponents numbers each, constant: no animation) and,
    // if given, whether it is closed. Throws unless it is a path param and the count fits.
    // shapes: how the points form shapes (their counts must add up); without, one shape.
    void setParamPath(std::string_view name, std::span<const double> points, std::optional<bool> closed = std::nullopt,
                      const std::vector<graph::PathShape>* shapes = nullptr);
    // A knob expression (graph/knob_expr.h) on component `component` of param `name` (-1: every
    // component), or none (empty text). Checked: the syntax, that every referenced node and param
    // exists (and the component), and that it makes no cycle through other expressions. Returns
    // an error message (nothing changes), empty on success. Notifies (undoable).
    std::string setParamExpression(std::string_view name, int component, const std::string& text);

    // What is wrong with the params' measured references now (one message per component, for a
    // UI): checked when they are set, but a script edit or a scene file can break them. Such a
    // param has its own value.
    std::vector<std::string> referenceErrors() const;

    // graph::Node: knob lookups and renames for knob expressions.
    const graph::Knob* findKnob(std::string_view name) const override { return knob(name); }
    int knobCount() const override { return static_cast<int>(knobs_.size()); }
    const graph::Knob* knobAt(int i) const override { return knobs_.at(static_cast<std::size_t>(i)).get(); }
    bool knobChoosesFrames(const graph::Knob& k) const override;
    bool referencesNode(std::string_view node) const override;
    void renameReferences(std::string_view from, std::string_view to) override;

    // Compiles. On errors the node renders black; the diagnostics say why (line:col).
    const expr::Diagnostics& setSource(std::string source);
    // Frames, relative to the current one, that reads with a computed frame may need
    // (e.g. -10, 10 for a loop over frame - 10 .. frame + 10).
    void setFrameWindow(int first, int last);
    // No frame window (the default).
    void clearFrameWindow();
    // The frame window, if one was set.
    std::optional<std::pair<int, int>> frameWindow() const {
        if (!windowSet_) return std::nullopt;
        return std::make_pair(windowFirst_, windowLast_);
    }
    // Which backend runs the kernel (default Auto: the JIT when available). Not part of the cache
    // key: both backends produce identical pixels. For tests and benchmarks.
    void setBackend(expr::Backend backend) {
        aboutToChange();
        backend_ = backend;
    }

    const std::string& source() const { return source_; }
    // The macro this node is (scene::MacroLibrary's name), empty for a plain script. The app hides
    // a macro node's code; scenes save the name next to the code and load the macro's file when
    // found. Not hashed: the code is. Notifies the graph when it changes.
    const std::string& macro() const { return macro_; }
    void setMacro(std::string name);
    // What scripts compile against: the declared uniforms and predeclared inputs (an editor checks
    // text with it before applying).
    const expr::HostInterface& hostInterface() const { return host_; }
    const expr::Diagnostics& diagnostics() const { return diags_; }
    bool ok() const { return program_ != nullptr; }
    const expr::Program* program() const { return program_.get(); }

    // The first input's RoD (the format without a connected first input).
    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    std::vector<core::Box2i> getRegionsOfInterest(const graph::RenderContext& ctx,
                                                  const core::Box2i& outRoi) const override;
    std::optional<graph::FramesNeeded> getFramesNeeded(const graph::RenderContext& ctx) const override;
    image::ChannelSet getChannels(const graph::RenderContext& ctx) const override;
    // A gather computes every channel the script writes at once (one kernel call): asked for one of
    // them, it renders all of them; channels it passes through are copied one by one. A scatter
    // renders every channel (a whole image).
    image::ChannelSet channelsToRender(const graph::RenderContext& ctx, const image::ChannelSet& missing) const override;
    // A gather reads the channels its reads name (when it runs the kernel) and the passed-through
    // channels asked for from the first input; a scatter, every channel.
    std::vector<image::ChannelSet> getChannelsNeeded(const graph::RenderContext& ctx, const image::ChannelSet& channels) const override;
    // Gathers that compiled write every output channel at every pixel (the kernel, or the
    // pass-through copy, which clears what it can't copy).
    bool writesEveryPixel(const graph::RenderContext&) const override { return program_ && !disabled_ && !isScatter(); }
    // The first input's format, or setFormat's without one.
    core::Box2i getFormat(const graph::RenderContext& ctx) const override;
    bool rendersWholeImage() const override { return !disabled_ && isScatter(); }
    // Gathers compute each pixel on its own, so they render sampled (scatters can't).
    bool rendersSampled(const graph::RenderContext&) const override { return program_ && !disabled_ && !isScatter(); }
    // Exact reads at (x, y) only (at any constant frame offset), or none: the passed-through copy
    // reads there too.
    bool readsAtSamples(const graph::RenderContext& ctx, int input) const override;
    void renderSampledViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                            image::ImageBuffer& out, const core::Box2i& region, int step) const override;
    // A compiled gather whose kernel is cheap per pixel (no loops, no noise, colour or path calls,
    // a few dozen operations).
    bool fusable(const graph::RenderContext&) const override {
        return program_ && !disabled_ && !isScatter() && cheap_ && !channelReads_ && program_->feedback < 0 && !readsOwnOutputs() && !hasMeasuredKnob();
    }
    // A `param channel`'s channel: its knob's text (a link's: the linked one's), else its default.
    std::string channelOf(std::string_view param) const;
    // `feedback prev start 1001;`: its reads end with the node itself (read index inputCount()).
    bool readsItself() const override { return program_ && !disabled_ && !isScatter() && program_->feedback >= 0; }
    int readsItselfDepth() const override;
    // The source, every uniform declaration and value, every knob's value at the frame, the frame
    // window, the format, the clamps and the scatter settings.
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override;
    void renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                         image::ImageBuffer& out, const core::Box2i& region) const override;
    // Output params (`output int whites;` and a `measure` block): graph::Measurable, in
    // script_measure.cpp. Null for a script without any.
    const graph::Measurable* measurable() const override { return outputs_.empty() ? nullptr : this; }
    const std::vector<graph::NodeOutput>& outputs() const override { return outputs_; }
    std::vector<double> ownOutputFrames(const graph::RenderContext& ctx) const override;
    bool measures(const graph::RenderContext& ctx) const override;
    void hashMeasure(core::Hasher& h, const graph::RenderContext& ctx) const override;
    graph::FramesNeeded measureFrames(const graph::RenderContext& ctx) const override;
    std::vector<core::Box2i> measureRegions(const graph::RenderContext& ctx, const core::Box2i& box) const override;
    std::vector<image::ChannelSet> measureChannels(const graph::RenderContext& ctx) const override;
    void measurePiece(const graph::RenderContext& ctx, std::span<const image::TileView> inputs, const core::Box2i& piece,
                      std::span<core::MeasureSlot> slots) const override;
    graph::MeasureValues finishMeasure(std::span<const std::vector<core::MeasureSlot>> pieces) const override;

    // One kernel for a fused chain (2026-12-09): the fused Scripts this gather reads at its own
    // pixels (and theirs, recursively) merged into its kernel (expr::fuse), compiled once per chain
    // of scripts (knob values are uniforms) and cached for the process. Null while the merged kernel
    // compiles (in the background, FusedKernels::Background) or when the chain can't be merged.
    std::shared_ptr<const void> prepareFused(const graph::RenderContext& ctx, const graph::ViewNode::FusedReads& reads,
                                             const image::ChannelSet& channels, int step) const override;
    void renderFused(const graph::RenderContext& ctx, const void* prepared, image::ImageBuffer& out, const core::Box2i& region,
                     int step) const override;
    // How merged chain kernels compile: Background (default: renders go node by node until the
    // kernel is ready), Now (the first render compiles it: tests), Off (never merged: A/B). The
    // environment's TC_FUSE_KERNELS=off|now sets the start value.
    enum class FusedKernels { Off, Background, Now };
    static void setFusedKernels(FusedKernels mode);
    static FusedKernels fusedKernels();
    // Blocks until background compiles of merged kernels are done (tests, benchmarks).
    static void waitForFusedKernels();
    // Merged kernels compiled so far in this process (tests).
    static int fusedKernelCompiles();

private:
    struct FusePlan;
    struct FusedCall;
    // Describes this node with the fused reads merged in (renderFused), wanting `needed` from it.
    bool describeFused(const graph::RenderContext& ctx, const graph::ViewNode::FusedReads& reads, const image::ChannelSet& needed,
                       FusePlan& plan) const;
    // The uniform values of a kernel call at ctx: the host's, the knobs', param@(f) tables, and for
    // the pixel kernel (not the measure block's) the node's own outputs, measured if needed.
    expr::UniformValues callUniforms(const graph::RenderContext& ctx, bool pixels = true) const;
    // Writes the pass-through channels `pass` of `region` from `view` (null: 0), as renderGather does.
    static void copyPassThrough(const image::TileView* view, const std::vector<std::string>& pass, image::ImageBuffer& out,
                                const core::Box2i& region, int step);
    // The inputs and context of one kernel call, from the views the evaluator passed.
    struct CallSetup {
        CallSetup(const Script& node, const graph::RenderContext& ctx, std::span<const image::TileView> views)
            : CallSetup(node, ctx, views, node.framesFor(ctx), true) {}
        // readFrames: the frames per read; pixels: the pixel kernel (else the measure block's).
        CallSetup(const Script& node, const graph::RenderContext& ctx, std::span<const image::TileView> views,
                  std::vector<std::vector<int>> readFrames, bool pixels);
        std::vector<std::vector<int>> frames;
        std::vector<expr::InputFrames> inputs;
        expr::UniformValues uniforms;  // the host's values, then the knobs' at the frame (if any)
        // Colour functions: a processor per colour site (kept alive for the call) and the working
        // space's XYZ matrices, from color::Config::current().
        std::vector<color::Processor> colorProcessors;
        std::vector<const void*> colorProcs;
        std::array<double, 18> colorMatrix{};
        // Paths: each site's data at the frame (kept alive for the call).
        std::vector<std::shared_ptr<const expr::PathData>> pathData;
        std::vector<const void*> pathPtrs;
        // `param channel` reads: each placeholder and the channel picked (ExecContext::channelParams).
        std::vector<std::pair<std::string, std::string>> channelParams;
        expr::ExecContext exec;
    };
    // A colorspace param's colorspace: its knob's text, else the script's default, else the
    // working space.
    std::string colorspaceOf(int param) const;
    // A `param display`'s display and view (its knob's "display\nview"; empty parts: the config's defaults).
    std::pair<std::string, std::string> displayOf(int param) const;

    static int kernelFrame(const graph::RenderContext& ctx);
    // The host's uniform values, then the knobs' at ctx's frame (param@(f) tables not included).
    expr::UniformValues uniformsAt(const graph::RenderContext& ctx) const;
    // The clamp for an output channel the script writes ([-inf, inf]: none).
    std::pair<float, float> clampRange(std::string_view channel) const;
    // Gather kernels: the first input's channels the script doesn't write. They pass through unchanged
    // (copied from A at the kernel's frame), so the node needs A there over the output region.
    std::vector<std::string> passThroughChannels(const graph::RenderContext& ctx) const;
    image::ChannelSet channelsOf(const graph::RenderContext& ctx) const;  // getChannels without the memo
    // Absolute frames [first, last] the param@(f) tables cover at ctx (program_ must use them).
    std::pair<int, int> paramFrameRange(const graph::RenderContext& ctx) const;

    // step > 1: out and region are in sample units (renderSampledViews).
    void renderGather(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                      image::ImageBuffer& out, const core::Box2i& region, int step = 1) const;
    void renderScatter(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                       image::ImageBuffer& out) const;
    const graph::Node* firstInput() const { return inputCount() > 0 ? input(0) : nullptr; }
    // The compiled program's inputs (the node's slots, less an input array's free slot).
    int programInputs() const { return program_ ? program_->host.numInputs() : 0; }
    // The kernel's inputs that are graph inputs: all but the feedback (the last kernel input).
    int graphInputs() const { return programInputs() - (program_ && program_->feedback >= 0 ? 1 : 0); }
    // The read index (graph inputs, then the node itself) of kernel input k.
    int readOf(int k) const { return program_ && k == program_->feedback ? inputCount() : k; }
    int readCount() const { return inputCount() + (readsItself() ? 1 : 0); }
    int feedbackStart(const graph::RenderContext& ctx) const;
    bool hasMissingInputs() const;
    // An input array element's label -> its array's name and index ("plates[3]" -> ("plates", 3)).
    std::optional<std::pair<std::string, int>> arrayElement(std::string_view label) const;
    // Sets the arrays' lengths (recompiling once) when connections need others; true if they changed.
    bool resizeArrays(const std::map<std::string, int>& lengths);
    void syncArrayLength();
    bool fixedArrayLength_ = false;  // resizeArrays: compile with host_.inputArrayLengths as they are
    void recompile();
    void recompileImpl();
    void rebuildKnobs();
    void rebuildInputs();
    std::string setTextLink(graph::Knob& k, const std::string& text);
    graph::Knob& knobOrThrow(std::string_view name);
    // Frames (absolute) each input is read at, in the order the evaluator passes views.
    // The declared frame radius of input `input` at ctx (`frames r`), or -1.
    int frameRadius(const graph::RenderContext& ctx, const expr::Program& program, int input) const;
    // The frames kernel `program` (program_, or its measure block) reads input i at; copy: also the
    // current one, for the passed-through channels.
    std::vector<int> inputFramesFor(const graph::RenderContext& ctx, const expr::Program& program, int i, bool copy) const;
    // The region of kernel input i (an image with bounds rod) that `program` reads for outRoi.
    core::Box2i readRegionOf(const graph::RenderContext& ctx, const expr::Program& program, int i, const core::Box2i& outRoi,
                             const core::Box2i& rod, bool copy) const;
    // A read's channel, a `param channel`'s placeholder resolved to the channel picked.
    std::string readChannel(const std::string& c) const;
    void hashHostUniforms(core::Hasher& h) const;
    void hashKnob(core::Hasher& h, const graph::Knob& k, const graph::RenderContext& ctx) const;
    void hashKnobValue(core::Hasher& h, const graph::Knob& k, double frame, const graph::RenderContext& ctx) const;
    // Where knob k's expression finds measured outputs: nowhere for one that chooses frames.
    const graph::RenderContext* knobContext(const graph::Knob& k, const graph::RenderContext& ctx) const {
        return knobChoosesFrames(k) ? nullptr : &ctx;
    }
    bool hasMeasuredKnob() const;
    void rebuildOutputs();
    std::vector<std::vector<int>> framesFor(const graph::RenderContext& ctx) const;

    std::string source_;
    expr::HostInterface host_;
    expr::UniformValues uniforms_;  // host-declared uniforms only
    struct Slot {
        std::string name;
        const graph::Node* node = nullptr;
    };
    std::vector<Slot> slots_;  // the declared inputs and what they are connected to
    std::vector<std::pair<std::string, const graph::Node*>> pending_;  // by name, before a compile
    std::vector<std::unique_ptr<graph::Knob>> knobs_;  // parallel to program_->params once compiled
    bool windowSet_ = false;
    int windowFirst_ = 0, windowLast_ = 0;
    expr::Diagnostics diags_;
    expr::Backend backend_ = expr::Backend::Auto;
    std::shared_ptr<const expr::Program> program_;
    std::vector<graph::NodeOutput> outputs_;  // program_'s
    std::vector<std::string> frameKnobs_;  // the params that choose frames (knobChoosesFrames)
    // What the pixel kernel reads of them: a value at the current frame, and entries of
    // Program::outputReads.
    bool readsCurrentOutputs_ = false;
    std::vector<int> outputReads_;
    bool readsOwnOutputs() const { return (readsCurrentOutputs_ || !outputReads_.empty()) && !disabled_; }
    int outputFramesRadius(const expr::OutputInfo& o, const graph::RenderContext& ctx) const;  // `frames N`
    int outputReadFrame(const expr::OutputRead& r, const graph::RenderContext& ctx) const;     // a formula's
    // The params the measure block's values depend on (hashMeasure): at the frame, over the
    // param@(f) tables' frames, and whether text, path and colour matter.
    struct MeasureUse {
        std::vector<int> params, tables;
        bool text = false;
    } measureUse_;
    bool cheap_ = false;  // program_'s kernel is cheap per pixel (fusable)
    core::Box2i format_;
    Mode mode_ = Mode::Normalized;
    double depthTolerance_ = 0.02;
    bool clampBlack_ = false;
    std::string macro_;
    bool clampWhite_ = false;
    bool clampAlpha_ = true;
    bool disabled_ = false;
    bool channelReads_ = false;  // a read names a `param channel` (not merged into fused kernels)
};

}  // namespace tc::nodes
