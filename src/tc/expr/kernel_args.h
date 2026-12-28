#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "tc/core/measure_slot.h"
#include "tc/core/box.h"
#include "tc/expr/host.h"
#include "tc/expr/ir.h"
#include "tc/image/image_buffer.h"
#include "tc/image/tile_view.h"

// Everything one kernel call needs, as plain data. Both backends read it: the interpreter through
// these structs, JIT-compiled kernels as `void kernel(const KernelArgs*)` at the fixed offsets
// asserted at the bottom. Built once per call (per tile) by KernelCall, never per pixel.
namespace tc::expr {

// Uniform values in HostInterface::uniforms order: for each, components * max(arrayLength, 1)
// numbers (row-major for matrices). Ints and floats are stored exactly as doubles.
using UniformValues = std::vector<std::vector<double>>;

// One input's views, at the frames listed (frames[i] is the frame of views[i]).
struct InputFrames {
    std::span<const image::TileView> views;
    std::span<const int> frames;
};

struct ExecContext {
    int frame = 0;  // the frame being rendered (the `frame` built-in)
    int width = 0;  // `width`, `height` built-ins
    int height = 0;
    int formatWidth = 0, formatHeight = 0;  // `format_width`, `format_height` (0: width, height)
    std::span<const InputFrames> inputs;  // one per input
    const UniformValues* uniforms = nullptr;
    // Colour functions (KernelArgs::colorProcs, colorApply, colorMatrix): set by the host.
    std::span<const void* const> colorProcs;
    void (*colorApply)(const void* proc, float* rgb) = nullptr;
    const double* colorMatrix = nullptr;
    // Path params (path.h): per path site, its PathData at this frame (null: an empty path).
    std::span<const void* const> paths;
    // `param channel` reads: (placeholder "@ch:name", the channel picked) pairs; a read naming a
    // placeholder reads the picked channel (none here: the placeholder, which no image has: 0).
    std::span<const std::pair<std::string, std::string>> channelParams;
    // The evaluator's thread count (0: unknown): windows that copy much more than the call reads
    // lose on many threads (memory-bound) and are skipped there (KernelCall::buildWindows).
    int threads = 0;
    // Optional: n pixels of planar rows in place, the same bits as colorApply per pixel (the JIT
    // converts a chunk of a row at once at top-level colour calls; without it, per pixel).
    void (*colorApplyRows)(const void* proc, float* r, float* g, float* b, std::int64_t n) = nullptr;
};

// Frame -> view lookup for one input: view index frameToView[f - frameBase] for
// 0 <= f - frameBase < frameCount; -1 (or out of range) = frame not loaded, reads 0.
struct KernelInput {
    std::int32_t frameBase = 0, frameCount = 0;
    const std::int32_t* frameToView = nullptr;
    const image::TileView::Desc* views = nullptr;
};

struct KernelArgs {
    std::int32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;  // pixels to run: x1, x1 + step, ... < x2 (rows alike)
    std::int32_t frame = 0, width = 0, height = 0;
    // Pixel step (>= 1): > 1 runs every step-th pixel only, into an output in sample units (the
    // viewer zoomed out). x1 - outX1 and y1 - outY1 are multiples of it.
    std::int32_t step = 1;
    // Output planes, one per channel the kernel writes (Function::outputs order): pixel (x, y) of
    // output k is out[k][((y - outY1) / step) * outStride + (x - outX1) / step].
    float* const* out = nullptr;
    std::int32_t numOut = 0, pad3 = 0;
    // Parallel to `channels`: the row table (TileView::rowTable) of each read channel, for JIT code.
    // A channel the view lacks gets the table of the view's channel 0 (the value is then discarded);
    // empty views and views without channels get null (they describe themselves as empty, so
    // nothing is read).
    const std::uintptr_t* const* rowTables = nullptr;
    // Threaded scatter: while recording, splatF/splatD append each write() to this SplatRecorder
    // instead of accumulating (see executeSplat).
    void* splatRecorder = nullptr;
    std::int64_t outStride = 0;
    std::int32_t outX1 = 0, outY1 = 0;
    const KernelInput* inputs = nullptr;  // [numInputs]
    std::int32_t numInputs = 0, pad1 = 0;
    // Per uniform: its values in the component type (int32 / float / double), and how many
    // elements there are (1 for a plain value, N for an array, 0 if the host gave none: reads 0).
    const void* const* uniforms = nullptr;
    const std::int32_t* uniformLength = nullptr;
    // Per sample site s and view k of its input: channel index (or -1) of each of the site's
    // channels, at channels[channelBase[s] + k * channelCount(s) + i].
    const std::int64_t* channelBase = nullptr;
    const std::int32_t* channels = nullptr;
    // kTileSize^2 zeros: the plane a missing channel reads from, so generated code can select a
    // plane pointer instead of branching (any in-tile offset is in range).
    const float* zeroPlane = nullptr;
    // The reference filtered reads (filters.h), for JIT code: a pointer, so generated code needs no
    // symbol lookup.
    void (*sampleFilteredF)(const KernelArgs*, std::int32_t, std::int32_t, std::int32_t, float, float, std::int32_t,
                            std::int32_t, float*) = nullptr;
    void (*sampleFilteredD)(const KernelArgs*, std::int32_t, std::int32_t, std::int32_t, double, double, std::int32_t,
                            std::int32_t, double*) = nullptr;
    // Splat kernels: accumulators over [accX1, accX2) x [accY1, accY2), one per value channel
    // (numValues: the kernel's out channels, Function::outputs order) then one per pass channel
    // (numPass: the source's other channels, read from passPlanes at the source pixel), and the
    // summed weight; pixel (x, y) is accum[c][(y - accY1) * accStride + (x - accX1)]. The kernel
    // writes these. Pass channel k at source pixel (x, y) is
    // passPlanes[k][(y - passY1) * passStride + (x - passX1)].
    double* const* accum = nullptr;
    double* weightAcc = nullptr;
    const float* const* passPlanes = nullptr;
    std::int32_t numValues = 0, numPass = 0;
    std::int64_t passStride = 0;
    std::int64_t accStride = 0;
    std::int32_t accX1 = 0, accY1 = 0, accX2 = 0, accY2 = 0;
    // The reference splat (filters.h), for JIT code: (args, filter, px, py, values (numValues),
    // weight, hasDepth, z, source x, source y).
    void (*splatF)(const KernelArgs*, std::int32_t, float, float, const double*, double, std::int32_t, double, std::int32_t,
                   std::int32_t) = nullptr;
    void (*splatD)(const KernelArgs*, std::int32_t, double, double, const double*, double, std::int32_t, double, std::int32_t,
                   std::int32_t) = nullptr;
    // Depth-tested splats: nearest depth per accumulator pixel (+inf = none), the relative
    // tolerance, and the pass: 0 = depth pass (find zNear), 1 = accumulate.
    double* zNear = nullptr;
    double depthTolerance = 0.0;
    std::int32_t splatPass = 1;
    std::int32_t pad2 = 0;
    // Windows: exact reads with proven offset ranges (SampleRef::bounded) whose footprint is more
    // than one pixel read from a padded copy of their input over the call's box widened by those
    // ranges, built per call with the edge rule applied (positions clamp to the view; missing
    // frames, empty views and missing channels are 0), so a read needs no clamp and no lookup:
    // pixel (x, y) of the site's channel c is the float at windowPlanes[site * 4 + c] +
    // 4 * (y * windowStride[site] + x) (the base is pixel (0, 0)'s address: only in-window
    // addresses are read). windowStride[site] == 0: no window this call (the view path). windowBox
    // holds each site's window (x1, y1, x2, y2), for checks.
    const std::intptr_t* windowPlanes = nullptr;
    const std::int64_t* windowStride = nullptr;
    const std::int32_t* windowBox = nullptr;
    // Colour functions (color_math.h): per colour site, the node's processor for this call (null:
    // the identity), and how to apply one to three floats in place; and the working space's
    // linear RGB -> CIE XYZ D65 matrix followed by its inverse (18 numbers, row-major).
    const void* const* colorProcs = nullptr;
    void (*colorApply)(const void* proc, float* rgb) = nullptr;
    const double* colorMatrix = nullptr;
    std::int32_t passX1 = 0, passY1 = 0;  // see passPlanes
    void (*colorApplyRows)(const void* proc, float* r, float* g, float* b, std::int64_t n) = nullptr;  // see ExecContext
    const void* const* paths = nullptr;  // see ExecContext::paths
    std::int32_t formatWidth = 0, formatHeight = 0;  // `format_width`, `format_height` (never 0: width, height then)
    // Threaded scatter: where write()s are recorded (the SplatRecorder's sink), for JIT code that
    // stores compact records itself (2026-12-10); null when not recording.
    struct SplatSink* splatSink = nullptr;
    // Measure kernels: a slot per component of every output, added to (Op::Reduce).
    core::MeasureSlot* measure = nullptr;
};

// At most this many channels per write (value and pass channels together).
inline constexpr int kMaxSplatChannels = 256;

// One write() as recorded by a threaded scatter, replayed later per output bin with splatInto's
// arithmetic. Compact (2026-12-04, 36 bytes instead of 80): float positions, values and weight,
// used when they hold exactly what the write passed (a float kernel, no depth, at most 4 values,
// each value and the weight exactly a float; NaN never is); otherwise `full` indexes
// SplatRecorder::full, which keeps doubles. Either way the replay sees the same numbers.
struct SplatRecord {
    float px = 0.0f, py = 0.0f;
    float value[4] = {};
    float weight = 0.0f;
    std::int32_t full = -1;  // >= 0: the write is SplatRecorder::full[full]
    std::int32_t filter = 0;
};
// A recording of double or depth-tested writes (SplatSink::layout 1, 2026-12-10) holds these
// instead: positions and depth as the kernel computed them, values and weight in floats when they
// hold them exactly (else `full`, as above).
struct SplatRecordD {
    double px = 0.0, py = 0.0, z = 0.0;
    float value[4] = {};
    float weight = 0.0f;
    std::int32_t full = -1;
    std::int16_t filter = 0;
    std::int8_t hasDepth = 0, isFloat = 0;
};
struct SplatRecordFull {
    double px = 0.0, py = 0.0;  // the kernel's positions (isFloat: computed in float)
    double weight = 0.0, z = 0.0;
    std::uint32_t values = 0;  // its n values (numValues + numPass) at SplatRecorder::values[values ..]
    std::int32_t filter = 0;
    std::int8_t hasDepth = 0, isFloat = 0;
};

// A record's output bins (SplatRecorder's grid, relative to it) its footprint may touch; bx2 <
// bx1 when it touches none (off the target, or a NaN/infinite position). The sort into bins reads
// only these.
struct SplatBins {
    std::int16_t bx1, by1, bx2, by2;
};

// Where records go, as plain data JIT code writes too: records[0 .. size) and their bins, storage
// for `capacity` of each (SplatRecorder grows it), and the bin counts over the target's grid of
// 2^binShift-square bins from (gx1, gy1), binsX wide.
struct SplatSink {
    void* records = nullptr;  // SplatRecord (layout 0) or SplatRecordD (layout 1)
    SplatBins* bins = nullptr;
    std::uint32_t* binCounts = nullptr;
    std::int64_t size = 0, capacity = 0;
    std::int32_t tx1 = 0, ty1 = 0, tx2 = 0, ty2 = 0;  // the target
    std::int32_t gx1 = 0, gy1 = 0, binsX = 0, binShift = 6;
    std::int32_t layout = 0, pad = 0;  // ir::splatRecordLayout
};

// Where a threaded scatter records: the records, and per output bin (a binSize-square grid over
// `target`, binsX wide) how many records touch it. records and bins are storage: sink.size of them
// are this call's (begin() sets up a call, grow() makes room).
struct SplatRecorder {
    core::Box2i target;
    int binSize = 64, gx1 = 0, gy1 = 0, binsX = 0;
    int layout = 0;                     // ir::splatRecordLayout: records (0) or recordsD (1)
    std::vector<SplatRecord> records;
    std::vector<SplatRecordD> recordsD;
    std::vector<SplatRecordFull> full;  // the writes compact records can't hold
    std::vector<double> values;         // full records' values
    std::vector<std::uint32_t> binCounts;
    using Bins = SplatBins;
    std::vector<Bins> bins;
    SplatSink sink;
    std::size_t size() const { return static_cast<std::size_t>(sink.size); }
    // Empty, with room for `capacity` records (storage kept between calls: no page faults, no
    // clearing); binSize a power of two.
    void begin(std::size_t capacity);
    void grow();
};

// Where a splat kernel accumulates: a double plane per channel (the program's outputs, then the
// pass channels) and the weight, over `box`; and where the pass channels come from (float planes
// over passBox, one per pass channel, at source pixels).
struct SplatTarget {
    core::Box2i box;
    std::vector<double*> planes;
    double* weight = nullptr;
    std::int64_t stride = 0;
    int numValues = 0;  // planes[0 .. numValues) are the program's outputs, the rest pass channels
    std::vector<const float*> passPlanes;
    core::Box2i passBox;
    std::int64_t passStride = 0;
    double* zNear = nullptr;  // for kernels with depth-tested splats: a plane like the others
    double depthTolerance = 0.02;
    // Local replay (2026-12-10): with `resolve` set, executeSplat needs no planes, weight or zNear
    // (leave them null; `planes` still has one entry per channel): it records the whole source,
    // then accumulates each kSplatBin-square block of `box` into a buffer of its own, from zero,
    // and hands it over here once complete (from any thread; blocks in any order).
    struct Block {
        core::Box2i box;              // inside `box`
        const double* const* planes;  // per channel, at (box.x1, box.y1)
        const double* weight;
        const double* zNear;  // null without depth-tested splats
        std::int64_t stride;
    };
    std::function<void(const Block&)> resolve;
};

// Builds the KernelArgs of one call and owns the tables they point into.
class KernelCall {
public:
    // Gather kernels write their `outputs` channels into the channels of `out` with those names
    // (std::invalid_argument if `out` lacks one); splat kernels accumulate into `splat`.
    // step > 1 (gathers only): every step-th pixel of `box` (box.x1, box.y1 multiples of step),
    // and `out` is in sample units: pixel (x, y) goes to out's pixel (x / step, y / step).
    KernelCall(std::span<const ir::SampleRef> samples, std::span<const UniformDecl> uniforms, const ExecContext& ctx,
               const core::Box2i& box, std::span<const std::string> outputs, image::ImageBuffer* out,
               const SplatTarget* splat = nullptr, int step = 1);
    KernelCall(const KernelCall&) = delete;
    KernelCall& operator=(const KernelCall&) = delete;

    const KernelArgs& args() const { return args_; }
    // A gather call may run as an interior box with borrowed windows (args()) plus edge bands
    // without windows (2026-12-09): a strip's neighbourhood window crosses its tile's edges, so
    // the whole call couldn't borrow it. Only groups that would get no window at all split (a
    // copy, kept for the edges, beat it: 1080p 9x9 blur on 1 thread 83 -> 100 ms split). Callers
    // run args(), then edgeArgs(e) for each edge.
    const std::vector<core::Box2i>& edges() const { return edges_; }
    KernelArgs edgeArgs(const core::Box2i& edge) const;
    void setSplatPass(std::int32_t pass) { args_.splatPass = pass; }
    // Record write()s into `recorder` instead of accumulating (the target box must be empty, so
    // JIT code never takes its inline path).
    void setRecorder(SplatRecorder* recorder);

private:
    KernelArgs args_;
    std::vector<float*> outPlanes_;
    std::vector<KernelInput> inputs_;
    std::vector<std::vector<std::int32_t>> frameToView_;
    std::vector<std::vector<image::TileView::Desc>> views_;
    std::vector<std::vector<double>> uniformStorage_;  // doubles: 8-byte aligned for any component type
    std::vector<const void*> uniformPtrs_;
    std::vector<std::int32_t> uniformLength_;
    std::vector<std::int64_t> channelBase_;
    std::vector<std::int32_t> channels_;
    std::vector<const std::uintptr_t*> rowTables_;
    // The windows' planes, one buffer per call, taken from a per-thread free list and given back
    // when the call ends: reused memory, already faulted in, no lock (fresh buffers per call
    // faulted from 12 threads, and the shared plane pool's lock, cost more than windows save).
    struct Scratch {
        std::vector<float>* buf = nullptr;
        Scratch() = default;
        Scratch(const Scratch&) = delete;
        Scratch& operator=(const Scratch&) = delete;
        ~Scratch();
        float* take(std::size_t floats);  // uninitialised beyond what earlier calls wrote
    };
    Scratch windows_;
    std::vector<std::intptr_t> windowPlanes_;
    std::vector<std::int64_t> windowStride_;
    std::vector<std::int32_t> windowBox_;

    std::vector<core::Box2i> edges_;
    std::vector<std::int64_t> noWindows_;  // all zero: edge calls read through the views
    bool allowSplit_ = false;              // gathers (splats keep their source order in one call)

    void buildWindows(std::span<const ir::SampleRef> samples, const ExecContext& ctx, core::Box2i box);
    // A window that lies in the view and in one block of it with one layout (a cached tile, or a
    // view of strided samples): the sites read the block in place, no copy. False otherwise.
    bool borrowWindow(std::span<const ir::SampleRef> samples, std::size_t input, int view, const core::Box2i& window,
                      std::span<const std::size_t> sites, const ExecContext& ctx, bool write = true);
};

// The sample lookup, exactly as the JIT generates it. Writes `n` values to `dst` (0 where the
// frame isn't loaded, the view is empty or the channel is missing); positions clamp to the view.
inline void sampleInput(const KernelArgs& a, std::int32_t site, std::int32_t input, std::int32_t n, std::int32_t x,
                        std::int32_t y, std::int32_t frame, float* dst) {
    for (std::int32_t i = 0; i < n; ++i) dst[i] = 0.0f;
    if (input >= a.numInputs) return;
    const KernelInput& in = a.inputs[input];
    const std::int64_t rel = std::int64_t(frame) - in.frameBase;
    if (rel < 0 || rel >= in.frameCount) return;
    const std::int32_t k = in.frameToView[rel];
    if (k < 0) return;
    const image::TileView::Desc& d = in.views[k];
    if (d.bounds.x2 <= d.bounds.x1 || d.bounds.y2 <= d.bounds.y1) return;
    x = x < d.bounds.x1 ? d.bounds.x1 : (x > d.bounds.x2 - 1 ? d.bounds.x2 - 1 : x);
    y = y < d.bounds.y1 ? d.bounds.y1 : (y > d.bounds.y2 - 1 ? d.bounds.y2 - 1 : y);
    const image::TileView::SlotDesc& slot =
        d.slots[((y >> image::kTileShift) - d.ty1) * d.tilesX + ((x >> image::kTileShift) - d.tx1)];
    const std::int64_t offset = std::int64_t(y - slot.y1) * slot.stride + (x - slot.x1);
    const std::int32_t* ch = a.channels + a.channelBase[site] + std::int64_t(k) * n;
    for (std::int32_t i = 0; i < n; ++i)
        if (ch[i] >= 0) dst[i] = d.planes[slot.planes + ch[i]][offset];
}

// Generated code depends on this layout.
static_assert(offsetof(KernelArgs, frame) == 16 && offsetof(KernelArgs, step) == 28 && offsetof(KernelArgs, out) == 32 && offsetof(KernelArgs, rowTables) == 48 &&
              offsetof(KernelArgs, splatRecorder) == 56 && offsetof(KernelArgs, outStride) == 64 &&
              offsetof(KernelArgs, outX1) == 72 && offsetof(KernelArgs, inputs) == 80 && offsetof(KernelArgs, numInputs) == 88 &&
              offsetof(KernelArgs, uniforms) == 96 && offsetof(KernelArgs, uniformLength) == 104 &&
              offsetof(KernelArgs, channelBase) == 112 && offsetof(KernelArgs, channels) == 120 &&
              offsetof(KernelArgs, zeroPlane) == 128 && offsetof(KernelArgs, sampleFilteredF) == 136 &&
              offsetof(KernelArgs, sampleFilteredD) == 144 && offsetof(KernelArgs, accum) == 152 && offsetof(KernelArgs, weightAcc) == 160 &&
              offsetof(KernelArgs, passPlanes) == 168 && offsetof(KernelArgs, numValues) == 176 && offsetof(KernelArgs, numPass) == 180 &&
              offsetof(KernelArgs, passStride) == 184 &&
              offsetof(KernelArgs, accStride) == 192 && offsetof(KernelArgs, accX1) == 200 && offsetof(KernelArgs, accY2) == 212 &&
              offsetof(KernelArgs, splatF) == 216 && offsetof(KernelArgs, splatD) == 224 && offsetof(KernelArgs, zNear) == 232 &&
              offsetof(KernelArgs, depthTolerance) == 240 && offsetof(KernelArgs, splatPass) == 248 &&
              offsetof(KernelArgs, windowPlanes) == 256 && offsetof(KernelArgs, windowStride) == 264 &&
              offsetof(KernelArgs, windowBox) == 272 && offsetof(KernelArgs, colorProcs) == 280 &&
              offsetof(KernelArgs, colorApply) == 288 && offsetof(KernelArgs, colorMatrix) == 296 && offsetof(KernelArgs, passX1) == 304 &&
              offsetof(KernelArgs, colorApplyRows) == 312 && offsetof(KernelArgs, paths) == 320 &&
              offsetof(KernelArgs, formatWidth) == 328 && offsetof(KernelArgs, formatHeight) == 332 &&
              offsetof(KernelArgs, splatSink) == 336 && offsetof(KernelArgs, measure) == 344 && sizeof(KernelArgs) == 352);
static_assert(offsetof(SplatRecord, px) == 0 && offsetof(SplatRecord, py) == 4 && offsetof(SplatRecord, value) == 8 &&
              offsetof(SplatRecord, weight) == 24 && offsetof(SplatRecord, full) == 28 && offsetof(SplatRecord, filter) == 32 &&
              sizeof(SplatRecord) == 36 && sizeof(SplatBins) == 8);
static_assert(offsetof(SplatSink, bins) == 8 && offsetof(SplatSink, binCounts) == 16 && offsetof(SplatSink, size) == 24 &&
              offsetof(SplatSink, capacity) == 32 && offsetof(SplatSink, tx1) == 40 && offsetof(SplatSink, gx1) == 56 &&
              offsetof(SplatSink, binsX) == 64 && offsetof(SplatSink, binShift) == 68 && offsetof(SplatSink, layout) == 72 &&
              sizeof(SplatSink) == 80);
static_assert(offsetof(SplatRecordD, py) == 8 && offsetof(SplatRecordD, z) == 16 && offsetof(SplatRecordD, value) == 24 &&
              offsetof(SplatRecordD, weight) == 40 && offsetof(SplatRecordD, full) == 44 && offsetof(SplatRecordD, filter) == 48 &&
              offsetof(SplatRecordD, hasDepth) == 50 && offsetof(SplatRecordD, isFloat) == 51 && sizeof(SplatRecordD) == 56);
static_assert(offsetof(KernelInput, frameToView) == 8 && offsetof(KernelInput, views) == 16 && sizeof(KernelInput) == 24);

}  // namespace tc::expr
