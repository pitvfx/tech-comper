#pragma once

#include <functional>
#include <chrono>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/graph/measure.h"
#include "tc/graph/node.h"
#include "tc/image/tile.h"
#include "tc/image/tile_view.h"
#include "tc/render/tile_cache.h"

namespace tc::render {

using image::TileView;

namespace detail {
class Arena;
}

// Rows per work item when a ViewNode renders a tile: the unit threads share, finer than the
// 256-row tiles that are cached. 16 as in bench/'s threaded reprojection (171 -> 142 ms on 12
// threads vs whole tiles); other sizes are unmeasured.
inline constexpr int kStripRows = 16;

struct EvaluatorOptions {
    // Threads that render tiles: 0 = all logical CPUs, 1 = serial (results are identical; the
    // order work happens in is not). Without TC_HAS_THREADS the evaluator is always serial.
    int threads = 0;
    // Interleaving and fusion: an input a node reads only at its own pixels, not cached, renders
    // strip by strip inside the node's strips, so the node reads it from the CPU's caches instead
    // of memory: cheap inputs (ViewNode::fusable) into small buffers, not cached, unless the node
    // is being edited; the others into their tiles, cached after. Off (or env TC_INTERLEAVE=off):
    // for A/B and tests (the same pixels).
    bool interleave = true;
};

// Pull-based, ROI-driven, tiled evaluator. Missing tiles render in parallel (oneTBB): a request
// fetches its tiles as parallel tasks, each tile's render pulls its inputs the same way, and
// threads that need a tile another thread is rendering help with that render instead of
// rendering it again. Every tile renders once per key.
//
// The public calls may be made from several threads at once. Nodes must not be changed (setters,
// inputs) while a call is running.
class Evaluator {
public:
    explicit Evaluator(TileCache& cache, EvaluatorOptions options = {});
    ~Evaluator();
    Evaluator(const Evaluator&) = delete;
    Evaluator& operator=(const Evaluator&) = delete;

    // Threads used (1 without TC_HAS_THREADS).
    int threads() const;

    // Calls body(i) for i in [0, n) on the evaluator's threads, in any order (serial without
    // threads), for work next to rendering: e.g. a viewer converting pixels for display. Items
    // should be coarse (rows or bands, not pixels).
    void parallelFor(int n, const std::function<void(int)>& body);

    // Pixels of `node` inside roi (zero outside its RoD). A null node yields a buffer with no channels.
    // With `channels`, only those (the ones the node has, in its order) are rendered and returned;
    // without, every channel.
    image::ImageBuffer readRegion(const graph::Node* node, const graph::RenderContext& ctx,
                                  const core::Box2i& roi);
    image::ImageBuffer readRegion(const graph::Node* node, const graph::RenderContext& ctx,
                                  const core::Box2i& roi, const image::ChannelSet& channels);

    // Zero-copy access to `node` over roi: renders missing tiles, then pins the cached tiles
    // instead of copying them. A null node yields an empty view with no channels. Channels as in
    // readRegion.
    TileView view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi);
    TileView view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi,
                  const image::ChannelSet& channels);

    // `node` at every step-th pixel (the viewer zoomed out): pixel (i, j) of the result is the
    // node's pixel (i * step, j * step), the same value a full render gives it. The result's bounds
    // are sampleBox(roi ∩ RoD, step). Nodes that can (rendersSampled, e.g. Script gathers) run
    // only at those pixels, in tiles of 256 x 256 samples cached per step (a new version of the
    // node drops them with its full-resolution tiles), reading their inputs through the cache; the
    // others render roi through the cache at full resolution and are subsampled. step >= 1.
    // Channels as in readRegion.
    image::ImageBuffer sampled(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step);
    image::ImageBuffer sampled(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step,
                               const image::ChannelSet& channels);
    // sampled() as a view in sample units (bounds = sampleBox(roi ∩ RoD, step)): for nodes that
    // render sampled, their cached tiles of samples, pinned, not copied; others are rendered as by
    // sampled() and wrapped. step 1: view().
    TileView sampledTiles(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step,
                          const image::ChannelSet& channels);
    // The sample-unit box of the pixels of `box` on the step grid (multiples of step).
    static core::Box2i sampleBox(const core::Box2i& box, int step);

    // One pixel through the same cached path. Returns 0 outside the RoD or for unknown channels.
    float sample(const graph::Node& node, const graph::RenderContext& ctx, int x, int y,
                 std::string_view channel);

    // Cache key root: node type + params + frame + upstream hashes.
    core::Hash nodeHash(const graph::Node& node, const graph::RenderContext& ctx) const;

    // The values `node` measures over its whole image at ctx.frame (graph/measure.h; null for a
    // node that measures nothing), always at full resolution. Measured once per measure key, in
    // parallel, then kept in a table of its own. Throws what rendering its inputs throws.
    std::shared_ptr<const graph::MeasureValues> measure(const graph::Node& node, const graph::RenderContext& ctx);
    // What those values depend on, as a hash. Never renders or measures.
    core::Hash measureKey(const graph::Node& node, const graph::RenderContext& ctx) const;
    // For RenderContext::measures: only values already measured, so reading them never waits (a UI).
    const graph::MeasureSource& knownMeasures() const;
    // For RenderContext::measures: measures what isn't known yet (Knob::value outside a render).
    const graph::MeasureSource& renderingMeasures() const;
    // Measurements run so far (tests).
    std::size_t measuresRun() const;

    // Every tile of `want` of `node` over roi is in the cache.
    bool cached(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, const image::ChannelSet& want);

    // Drops the pinned tiles of a feedback node (Node::readsItself): call it when the node goes.
    void releaseFeedback(const graph::Node* node);
    // How many frame keys of a feedback node are kept across requests now (tests).
    std::size_t keptFeedbackKeys(const graph::Node* node) const;

private:
    struct InFlight;
    struct Measuring;
    struct DeleteMeasuring {
        void operator()(Measuring* m) const;
    };
    static std::unique_ptr<Measuring, DeleteMeasuring> makeMeasuring(Evaluator& ev);
    // All 0 when there is nothing to measure (disabled, a missing input, an empty image), else null.
    std::shared_ptr<const graph::MeasureValues> zeroMeasure(const graph::Measurable& m, const graph::Node& node,
                                                            const graph::RenderContext& ctx) const;
    // Before a node whose pixels read its own outputs renders: they are measured, so the tiles that
    // read are cached (the node's inputs are then read from there instead of rendered again).
    void measureOwn(const graph::Node& node, const graph::RenderContext& ctx);
    graph::MeasureValues runMeasure(const graph::Measurable& m, const graph::Node& node, const graph::RenderContext& ctx);

    core::Hash hashOne(const graph::Node& node, const graph::RenderContext& ctx) const;
    // A feedback node's earlier frames this render reads, rendered forward from the newest cached.
    void warmFeedback(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box, const image::ChannelSet& channels);

    // Follows isIdentity() upstream to the node that actually renders (may return null).
    static const graph::Node* resolveIdentity(const graph::Node* node, const graph::RenderContext& ctx);

    // The public calls without entering the arena (they are called from inside it). want: the
    // channels asked for (null: all).
    image::ImageBuffer readRegionIn(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi,
                                    const image::ChannelSet* want);
    TileView viewIn(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, const image::ChannelSet* want);
    image::ImageBuffer sampledIn(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step,
                                 const image::ChannelSet* want);
    // Views of every (input, frame) `node` reads to render `channels` of `box`, in getFramesNeeded()
    // order, fetched in parallel.
    std::vector<TileView> inputViews(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                     const image::ChannelSet& channels);

    // An input of a tile render: a view of its cached tiles, or (interleaved) an upstream tile
    // that isn't cached, rendered strip by strip inside the reader's strips into its own tile
    // buffer (the reader then reads each strip while it is still in the CPU's caches), cached after.
    // Fused (ViewNode::fusable, the reader not being edited): rendered per strip into a small buffer,
    // not cached (`buffer` null, `channels` what it renders).
    struct Source {
        TileView view;  // of the cached tiles, or of `buffer`
        const graph::ViewNode* node = nullptr;  // interleaved: the node, its context, key and tile
        graph::RenderContext ctx;
        core::Hash key = 0;
        image::TileCoord tile{};
        std::shared_ptr<image::ImageBuffer> buffer;
        image::ChannelSet channels;
        std::vector<Source> inputs;
        // Interleaved with fused inputs: its merged kernel (prepareFused) and the reads it points into.
        std::shared_ptr<const void> prepared;
        std::shared_ptr<graph::ViewNode::FusedReads> reads;
    };
    // inputViews, with the inputs `node` reads only at its own pixels interleaved when they render
    // by strips, have the same tile box and aren't cached there; recursively (up to kMaxInterleaved).
    static constexpr int kMaxInterleaved = 16;
    std::vector<Source> inputSources(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                     const image::ChannelSet& channels, int depth);
    // Renders `strip` of the interleaved and fused sources (their inputs first); views: the
    // sources' views for the strip (fused ones: their strip buffers).
    static void renderStrip(const std::vector<Source>& sources, const core::Box2i& strip, std::vector<TileView>& views);
    // Renders the strips of the interleaved sources (and of those under fused ones) into their tiles.
    static void renderInterleaved(const std::vector<Source>& sources, const core::Box2i& strip);
    // The sources as a reader sees them for renderFused (one kernel for a fused chain): interleaved
    // ones as views of their tiles (renderInterleaved renders their strips first). True if any is fused.
    static bool fusedTree(const std::vector<Source>& sources, graph::ViewNode::FusedReads& out);
    // Prepares a merged kernel for each interleaved source with fused inputs (once per tile).
    static void prepareInterleaved(std::vector<Source>& sources);
    // Renders `strip` of one interleaved source into its tile (its inputs first).
    static void renderInterleavedSource(const Source& s, const core::Box2i& strip);
    // Sampled renders (step > 1, full: the full-resolution box the samples span): views of every
    // (input, frame), inputs read only at the samples rendered sampled when they aren't cached (a
    // strided view of their samples), and cheap ones of those fused (their samples rendered per strip, not
    // cached) unless the reader is being edited.
    std::vector<Source> sampledSources(const graph::ViewNode& node, const graph::RenderContext& ctx, const core::Box2i& full, int step,
                                       const image::ChannelSet& channels, int depth);
    // The views of `sources` for the strip `strip` (sample units), rendering the fused ones' samples
    // there, laid out as stridedSamples does.
    static void renderSampledStrip(const std::vector<Source>& sources, const core::Box2i& strip, int step, std::vector<TileView>& views);

    // Edits: the last hash of each (node, frame)'s own settings (type, frame, hashParams; not its
    // inputs, whose edits change every key downstream) and when it last changed. A node edited
    // within kEditedSeconds keeps its inputs in the cache (they aren't fused), so the next edit
    // reads them instead of computing them again.
    static constexpr double kEditedSeconds = 2.0;
    void noteKey(core::Hash owner, core::Hash key);
    bool recentlyEdited(core::Hash owner);
    struct KeySeen {
        core::Hash key = 0;
        std::chrono::steady_clock::time_point changed{};
    };
    std::mutex keysMutex_;
    std::unordered_map<core::Hash, KeySeen> keys_;

    // Feedback nodes' frame keys kept across requests (2026-12-15): frame N's key hashes every
    // frame back to the start (~1.4 us each), so a request at frame 1000 cost ~1.4 ms in hashing
    // alone. Kept per node while core::editEpoch() is unchanged and nothing upstream follows files
    // (Node::hashFollowsFiles); any edit drops them (an edit at a frame changes the keys after it).
    struct FeedbackKeys {
        std::uint64_t epoch = 0;
        bool keep = false;  // nothing upstream follows files
        std::unordered_map<std::uint64_t, core::Hash> keys;  // frame bits -> key
    };
    static constexpr std::size_t kMaxFeedbackKeys = 1 << 20;  // per node; past it, cleared
    // The node's entry at the current epoch (made, or cleared if older), or null when not kept.
    FeedbackKeys* feedbackKeys(const graph::Node& node) const;
    mutable std::mutex feedbackKeysMutex_;
    mutable std::unordered_map<const graph::Node*, FeedbackKeys> feedbackKeys_;
    // Puts the interleaved sources' tiles into the cache.
    void cacheSources(std::vector<Source>& sources);

    // `node` sampled at step over full (on the step grid) as a view of its samples (see sampledSources).
    TileView stridedSamples(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& full, int step,
                         const image::ChannelSet& want);

    // The cached tile t of each of `channels` (all channels of the node) into out[0 .. channels.size()),
    // rendering the missing ones.
    // step > 1: tile t of the node's samples at that step (tile coordinates in sample units; nodes
    // that render sampled only), cached under their own keys.
    void getPlanes(const graph::Node& node, const graph::RenderContext& ctx, core::Hash nodeKey, image::TileCoord t,
                   const image::ChannelSet& channels, TilePtr* out, int step = 1);
    // Renders `channels` of the samples in `box` (sample units) of a node that renders sampled.
    std::shared_ptr<image::ImageBuffer> renderSampled(const graph::ViewNode& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                                      int step, const image::ChannelSet& channels);
    // Renders `channels` of `box` of `node` (inputs gathered per its ROIs, frames and channels) into a new buffer.
    std::shared_ptr<image::ImageBuffer> render(const graph::Node& node, const graph::RenderContext& ctx,
                                               const core::Box2i& box, const image::ChannelSet& channels);

    TileCache& cache_;
    std::unique_ptr<detail::Arena> arena_;
    bool interleave_ = true;
    bool keepFeedbackKeys_ = true;  // env TC_FEEDBACK_KEYS=off for A/B
    // Renders in progress, by render unit (a tile, a row of tiles or the whole image) and channels.
    std::mutex inFlightMutex_;
    std::unordered_map<core::Hash, std::shared_ptr<InFlight>> inFlight_;
    std::unique_ptr<Measuring, DeleteMeasuring> measuring_;
};

}  // namespace tc::render
