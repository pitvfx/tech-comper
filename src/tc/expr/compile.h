#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tc/expr/analysis.h"
#include "tc/expr/ast.h"
#include "tc/expr/diagnostic.h"
#include "tc/expr/host.h"
#include "tc/expr/interpreter.h"
#include "tc/expr/ir.h"
#include "tc/expr/output_frames.h"
#include "tc/expr/jit.h"
#include "tc/expr/kernel_args.h"

namespace tc::expr {

// A knob the script declares: `param vec2 pos = vec2(1.0, 2.0);`. Its uniform is
// host.uniforms[uniform] in the compiled program (after the host's own uniforms).
struct ParamInfo {
    std::string name;
    Type type;
    int arrayLength = 0;          // 0 = not an array
    std::vector<double> defaults;  // components * max(arrayLength, 1) numbers, row-major for matrices
    int uniform = 0;
    SourceLoc loc;  // the name in the source
    // UI hints from the declaration: a slider range, a label (empty: none).
    bool hasRange = false;
    double rangeLo = 0.0, rangeHi = 1.0;
    std::string label;
    bool color = false, hidden = false;  // `color` (vec3 / vec4), `hidden` (no row in the panel)
    std::string tooltip;
    // `param choice fit {"Min", "Max"} = 1;`: an int param, the options' texts (empty: not a choice).
    std::vector<std::string> choices;
    // `param camera cam;` (camera.h): defaults are the knob's kCameraComponents numbers, and
    // `uniform` is the first of the four uniforms the node derives from them per frame
    // (cameraUniforms: rotation, position, focal, haperture, as "cam.rotation", ...). `type` is unused.
    bool camera = false;
    // `param circle c;` (circle.h): defaults are the knob's kCircleComponents numbers, and `uniform`
    // is the first of its three uniforms (c.center, c.radius, c.rotation). `type` is unused.
    bool circle = false;
    // `param colorspace src = "ACEScg";`: a text knob, no uniform (uniform = -1); defaultText
    // empty = the working space. Colour sites name it (ColorSite::fromParam / toParam).
    bool colorspace = false;
    std::string defaultText;
    // `param display dv;` (also colorspace: a text knob): "display\nview", empty = the config's defaults.
    bool display = false;
    // `param channel ch = "rgba.alpha" from matte;` (also colorspace: a text knob): a channel's
    // name (defaultText "rgba.alpha" without a default); reads name "@ch:ch" until the node puts the
    // picked channel there per call. channelFrom: the input whose channels the panel lists.
    bool channel = false;
    std::string channelFrom;
    // `param path p;`: a path knob (kPathComponents numbers per point), no uniform (uniform = -1);
    // the node builds its PathData per call (ExecContext::paths, by Program::paths site).
    bool path = false;
};

// `output float level;`: a value the script's measure block computes per frame from every pixel. To
// the pixel kernel it is host.uniforms[uniform] (param = false).
struct OutputInfo {
    std::string name;
    Type type;
    core::Reduction reduction = core::Reduction::Sum;
    int uniform = -1;
    int firstSlot = 0;  // its first component among every output's components, in declaration order
    std::string label, tooltip;
    bool hidden = false;
    int framesConstant = -1;  // `frames N` (-1: none), or an int param's name
    std::string framesParam;
    SourceLoc loc;
};

// `param@(f)` reads: the host fills, per call, the first frame of the tables (host uniform
// frame0Uniform, an int) and one table per param over consecutive frames from it (tableUniforms[k]
// for params[k], an index into Program::params; a camera has four consecutive tables from there, one
// per member, a circle three). Frames outside the table read its nearest end.
// Exact offsets from `frame` span [minOffset, maxOffset]; `computed` frames need the node's frame
// window.
inline constexpr int kMaxParamFrames = 65536;
struct ParamFrames {
    std::vector<int> params;
    std::vector<int> tableUniforms;
    int frame0Uniform = -1;
    int minOffset = 0, maxOffset = 0;  // valid when `exact`
    bool exact = false, computed = false;
    SourceLoc computedAt;
    bool used() const { return !params.empty(); }
};

// A compiled kernel. Immutable and thread-safe: share it between tiles and threads.
struct Program {
    HostInterface host;             // the host's uniforms, then one per param
    std::vector<ParamInfo> params;  // in declaration order
    std::vector<OutputInfo> outputParams;
    std::vector<OutputRead> outputReads;  // `level@(f)`: values the node measures at other frames
    ParamFrames paramFrames;
    ir::Function function;
    std::vector<InputAccess> access;  // per input
    // Path sites: per site (KernelArgs::paths index), the index of its `param path` in `params`.
    std::vector<int> paths;
    // Per input: `frames r` (its reads' frames clamped to [frame - r, frame + r], so the node loads
    // those): a constant (>= 0), or an int param's name; -1 and empty: none.
    struct FrameRadius {
        int constant = -1;
        std::string param;
    };
    std::vector<FrameRadius> frameRadius;
    // `feedback prev start 1001;` (2026-12-10): its input slot (host.feedback, the last) and start
    // frame (a constant, or an int param's name). Its reads are all at frame - k, k >= 1 (checked).
    int feedback = -1;
    FrameRadius feedbackStart;  // constant: the frame (any int) when param is empty
    // Per input: may it stay unconnected? The script's `optional input`s, array elements and the
    // host's own inputs; plain `input`s are required.
    std::vector<bool> inputOptional;
    // The script's input arrays (`input plates[];`), in declaration order: an array's elements are
    // inputs first .. first + length - 1 (named "plates[0]", ...); `optional` = it may be empty.
    struct InputArray {
        std::string name;
        int first = 0, length = 0;
        bool optional = false;
    };
    std::vector<InputArray> inputArrays;
    // UI hints of the script's inputs (`input plate "Plate" tooltip "...";`), by declared name (an
    // input array's name for all its elements); only inputs with a label or tooltip.
    struct InputHint {
        std::string name, label, tooltip;
    };
    std::vector<InputHint> inputHints;
    const InputHint* inputHint(std::string_view name) const {
        for (const InputHint& h : inputHints)
            if (h.name == name) return &h;
        return nullptr;
    }
    const InputArray* inputArray(std::string_view name) const {
        for (const InputArray& a : inputArrays)
            if (a.name == name) return &a;
        return nullptr;
    }
    // connected(...) reads: the host fills uniform `uniform` (int) with 1 where input first + k is
    // connected. An array's uniform has length + 2 elements, 0 at both ends (indices clamp, so
    // connected(plates[i]) for i out of range reads 0): element k + 1 is input first + k.
    struct ConnectedUniform {
        int uniform = -1, first = 0, count = 1;
        bool array = false;
    };
    std::vector<ConnectedUniform> connected;
    // The script's own functions: name and signature ("float luma(vec3 c)"), in definition order.
    std::vector<std::pair<std::string, std::string>> functions;
    // color_transform / color_display calls (sites, in order): the host prepares a processor per
    // site per call (ExecContext::colorProcs). Param indices are into `params`.
    std::vector<ColorSite> colorSites;
    // A CIE shorthand reads the working space's XYZ matrix (ExecContext::colorMatrix).
    bool usesColorMatrix = false;
    bool usesColor() const { return usesColorMatrix || !colorSites.empty(); }
    // The kernel reads format_width / format_height (directly, or through project / unproject):
    // the host hashes its format, which otherwise doesn't change pixels.
    bool usesFormat = false;
    // The script's measure block as a kernel of its own (host.kind Measure, the same uniforms,
    // inputs and sites): null without outputs. Run by executeMeasure.
    std::shared_ptr<const Program> measure;
    // Components of all its outputs together (MeasureSlots of a call).
    int measureSlots() const { return outputParams.empty() ? 0 : outputParams.back().firstSlot + outputParams.back().type.components(); }
    InterpCode interp;
    // The program's source and host interface as one string (equal keys mean equal IR): what the
    // JIT caches it by, and what fused kernels (fuse.h) are named by.
    std::string key;
    std::shared_ptr<const JitKernel> jit;  // null without the JIT (or if it failed: then a warning says so)
    // A scatter that uses `out` (Ast::splatUsesOut): its writes also add the source's other
    // channels (the node's pass channels). Without it, scatters add rgba only, as before.
    bool splatMovesPixel = false;
    bool splatUsesDepth = false;           // a splat kernel with depth-tested splats: runs in two passes
};

struct CompileOptions {
    bool jit = true;  // also compile machine code, when the JIT is built in
};

struct CompileResult {
    std::shared_ptr<const Program> program;  // null if there were errors
    Diagnostics diagnostics;                 // errors and warnings, in source order of discovery
    bool ok() const { return program != nullptr; }
};

// Source -> tokens -> AST -> checked AST -> SSA IR (+ uniformity and access analysis) -> interpreter
// code and, with the JIT, machine code (cached per source + host interface for the process).
CompileResult compile(std::string_view source, const HostInterface& host, const CompileOptions& options = {});

// The offsets every read of `input` lies in, [dxLo, dxHi] x [dyLo, dyHi] as Box2i{dxLo, dyLo,
// dxHi + 1, dyHi + 1}, for inputs whose reads all have proven ranges (InputAccess::sitesBounded),
// evaluated with the program's uniform values (`uniforms`, as a kernel call gets them) and the
// built-ins; nullopt otherwise.
std::optional<core::Box2i> readOffsets(const Program& program, int input, const UniformValues& uniforms, int frame, int width,
                                       int height);

enum class Backend {
    Auto,         // the JIT when the program has machine code, else the interpreter
    Interpreter,  // always the interpreter (reference)
    Jit,          // machine code; throws std::runtime_error if the program has none
};

// Runs the program over `box`, writing the channels it writes (program.function.outputs) into the
// channels of `out` with the same names (`out` must cover `box` and have every one of them). Both backends give identical results.
// step > 1 runs only pixels (box.x1 + i * step, box.y1 + j * step) (box.x1, box.y1 multiples of
// step), each with its own x and y, into `out` in sample units: pixel (x, y) goes to out's
// (x / step, y / step), so `out` must cover that box. Each pixel gets the value a step-1 run gives it.
void execute(const Program& program, const ExecContext& ctx, const core::Box2i& box, image::ImageBuffer& out,
             Backend backend = Backend::Auto, int step = 1);

// Runs a measure kernel (Program::measure) over every pixel of `box`, rows bottom to top, adding to
// `slots` (measureSlots() of them). core::merge puts together what several boxes gave.
void executeMeasure(const Program& measure, const ExecContext& ctx, const core::Box2i& box, std::span<core::MeasureSlot> slots,
                    Backend backend = Backend::Auto);

// Runs `body(i)` for i in [0, n), possibly in parallel (the caller's thread pool).
using ParallelFor = std::function<void(int n, const std::function<void(int)>& body)>;

// Runs a splat kernel (HostInterface::kind == Splat) for each source pixel of `box`, in row-major
// order, accumulating into `target`. Kernels with depth-tested splats run twice: a depth pass
// filling target.zNear (which must then be given; it is reset to +inf here), then the accumulate
// pass. Both backends give identical accumulators.
//
// With `parallel`, the work is spread over threads with the same result, bit for bit, for any
// thread count: bands of kSplatBandRows source rows run the kernel in parallel and record their
// writes (binned by kSplatBin-square output blocks), then each block replays the records that
// touch it, band by band in source order, so every accumulator sees its contributions in the
// serial order.
// Sources are processed kSplatChunkRows rows at a time to bound the records' memory.
inline constexpr int kSplatBandRows = 16;
inline constexpr int kSplatBin = 64;  // replay unit: kSplatBin x kSplatBin output pixels
inline constexpr int kSplatChunkRows = 256;
inline constexpr std::size_t kSplatPoolBytes = std::size_t(256) << 20;  // local replay's record buffers kept across renders
// With target.resolve (local replay), the whole source is recorded first (bands in parallel), then
// every block replays its records into a buffer of its own, both passes for depth-tested splats,
// and is resolved: no accumulator planes over the target (the same bits). Without `parallel` it
// runs the same steps on the calling thread.
// Without `parallel` (and resolve) the source runs serially in bands of kSplatChunkRows rows (the same order,
// the same bits), calling `checkpoint` before each (a cancel check: it may throw).
void executeSplat(const Program& program, const ExecContext& ctx, const core::Box2i& box, const SplatTarget& target,
                  Backend backend = Backend::Auto, const ParallelFor& parallel = {}, const std::function<void()>& checkpoint = {});

}  // namespace tc::expr
