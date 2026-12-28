#pragma once

#include "tc/core/edit_epoch.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <span>
#include <string_view>
#include <vector>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/image/channel.h"
#include "tc/image/image_buffer.h"
#include "tc/image/tile_view.h"

namespace tc::graph {

class HashMemo;
class Measurable;
class MeasureSource;

// Thrown by a render that was cancelled (RenderContext::cancel set). Nothing it rendered is cached.
class RenderCancelled : public std::runtime_error {
public:
    RenderCancelled() : std::runtime_error("render cancelled") {}
};

struct RenderContext {
    double frame = 0.0;
    // Set (from any thread) to stop the render this context belongs to: the evaluator checks it
    // before every tile and strip, nodes between their own work items (bands of rows), and throws
    // RenderCancelled. Null: can't be cancelled. Not hashed (it doesn't change pixels).
    const std::atomic<bool>* cancel = nullptr;
    // The request's memo of node hashes (graph/hash_memo.h), set by the evaluator's public calls and
    // passed down with the context; null outside them. Not hashed.
    HashMemo* hashes = nullptr;
    // Background work (the viewer's prefetch): the tiles it renders go into the cache's background
    // class (TileCache: their own budget, evicted first, never evicting interactive tiles). Not hashed.
    bool background = false;
    // Where measured values come from (graph/measure.h), set by the evaluator's public calls and
    // passed down with the context. Not hashed: readers hash the values' measure keys.
    const MeasureSource* measures = nullptr;

    bool cancelled() const { return cancel && cancel->load(std::memory_order_relaxed); }
    void throwIfCancelled() const {
        if (cancelled()) throw RenderCancelled();
    }
};

// How the evaluator hands a node its inputs in renderTile.
enum class InputAccess {
    Buffers,  // Node::renderTile: one assembled (copied) ImageBuffer per input and frame, exactly the ROI
    Views,    // ViewNode::renderTileViews: one zero-copy TileView per input and frame, random access
};

// Frames needed from each input: frames[i] lists the frames of input i, in the order they are passed.
using FramesNeeded = std::vector<std::vector<double>>;

// Base class for every image-processing node. Nodes are evaluated by tc::render::Evaluator:
// all methods must be const, deterministic given (params, inputs, frame), and thread-safe.
class Graph;

class Node {
public:
    virtual ~Node() = default;
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    virtual std::string_view typeName() const = 0;

    // Unique within its Graph ("Read1", "Script2"); empty for nodes made outside one.
    const std::string& name() const { return name_; }
    // Stable identity within its Graph: a random nonzero 64-bit number given on creation, kept
    // through renames, saved in scene files and used by undo (the name is a free label). 0 outside
    // a Graph.
    std::uint64_t id() const { return id_; }
    // What to call input i in a UI ("plate", "matte"); empty by default.
    virtual std::string inputLabel(int) const { return {}; }
    // What a UI shows for input i (a Script's `input plate "Plate";`), and a longer note
    // for its tooltip; by default the label and nothing.
    virtual std::string inputTitle(int i) const { return inputLabel(i); }
    virtual std::string inputTooltip(int) const { return {}; }
    // The input labelled `label`, or -1. Nodes whose inputs grow on demand (a Script's input
    // array: "plates[3]") add it first. Scene files connect inputs through this.
    virtual int inputIndex(std::string_view label) {
        for (int i = 0; i < inputCount(); ++i)
            if (inputLabel(i) == label) return i;
        return -1;
    }
    // Inputs that must be connected for the node to render, but aren't (their labels). Such a node
    // has an empty image.
    virtual std::vector<std::string> missingInputs() const { return {}; }

    // Tells the owning Graph (and its listeners) that something visible changed: the inputs, the
    // kind, an error, a knob edited directly. Call it after the change; no-op outside a Graph.
    void notifyChanged() {
        if (onChanged_) onChanged_(*this);
    }
    // Call before changing anything a render reads (settings, knobs, inputs): the owning Graph's
    // edit guard runs (Graph::setEditGuard: e.g. a UI stops its background render and waits for
    // it), then its listeners' nodeAboutToChange (undo records the node's state there). Every
    // setter of the built-in nodes calls it; code that edits a Knob directly calls it first, then
    // notifyChanged(). No-op outside a Graph.
    void aboutToChange() {
        if (onAboutToChange_) onAboutToChange_();
    }

    InputAccess inputAccess() const { return access_; }

    int inputCount() const { return static_cast<int>(inputs_.size()); }
    const Node* input(int i) const { return inputs_.at(static_cast<std::size_t>(i)); }
    // Connects input i (no notification: Graph::connect is the observable way). Virtual: nodes
    // that track their connections (Script: by input name) see every change.
    virtual void setInput(int i, const Node* node) {
        core::bumpEditEpoch();
        inputs_.at(static_cast<std::size_t>(i)) = node;
    }

    // Pixel bounds produced at ctx.frame. Pixels outside are zero.
    virtual core::Box2i getRegionOfDefinition(const RenderContext& ctx) const = 0;

    // Channels produced. Default: those of input 0.
    virtual image::ChannelSet getChannels(const RenderContext& ctx) const;

    // The format (display window) at ctx.frame: the frame the image belongs to, from (0, 0), which
    // the RoD may exceed or not fill. Written files take it as their display window. It doesn't
    // change pixels, so it isn't hashed. Default: input 0's (empty without one).
    virtual core::Box2i getFormat(const RenderContext& ctx) const;

    // Region needed from each input to render outRoi. Default: outRoi for every input.
    virtual std::vector<core::Box2i> getRegionsOfInterest(const RenderContext& ctx,
                                                          const core::Box2i& outRoi) const;

    // Frames needed from each input to render ctx.frame: one list per input. std::nullopt (the
    // default, and allocation-free) means {ctx.frame} for every input. Must not depend on the ROI.
    // Every listed frame is part of the cache key, so a node that reads other frames (time
    // offsets, frame blends, reprojection) must list them all here.
    virtual std::optional<FramesNeeded> getFramesNeeded(const RenderContext&) const { return std::nullopt; }

    // Feedback (2026-12-10): true for a node that reads its own output at earlier frames (an
    // Script's `feedback prev start 1001;`). Its reads then have one more entry after its
    // inputs, index inputCount(): the node itself. getFramesNeeded, getRegionsOfInterest and
    // getChannelsNeeded give that entry too (inputCount() + 1 of each), and its frames must be
    // earlier than ctx.frame (none before the node's start): frame N's pixels depend on every
    // frame back to the start. The evaluator renders such chains forward from the latest cached
    // frame and keeps their tiles pinned in the cache (TileCache::Pin).
    virtual bool readsItself() const { return false; }
    // How many frames back it reads itself at most (the cache keeps that many in a row at checkpoints).
    virtual int readsItselfDepth() const { return 1; }
    // True for nodes whose hash follows something outside the graph that changes without an edit
    // (Read: the file on disk). The evaluator keeps feedback nodes' frame keys across requests
    // (core::editEpoch) only when nothing upstream says so.
    virtual bool hashFollowsFiles() const { return false; }

    // The values this node measures over its image (a Script's `output` params), or null.
    virtual const Measurable* measurable() const { return nullptr; }

    // True for nodes whose tiles can't be rendered independently, e.g. scatter (Splat): any output
    // pixel may depend on any input pixel. The evaluator then renders the whole RoD in one call
    // (renderTile / renderTileViews with out and region covering the RoD, and
    // getRegionsOfInterest(ctx, RoD)) and caches every tile of the result.
    virtual bool rendersWholeImage() const { return false; }

    // True for nodes that render rows more cheaply across the whole width (a file reader
    // decompresses whole scanlines): a missing tile renders its row of tiles across the RoD (the
    // tile row's 256 rows) in one call, and every tile of it is cached.
    virtual bool rendersTileRows() const { return false; }

    // Channels. A request names the channels it needs (Evaluator::view / readRegion / sampled; all
    // of getChannels() when it names none), and the cache keeps each tile of each channel on its
    // own. A render produces channelsToRender(missing) (at least the missing ones, within
    // getChannels()), and its out buffer has exactly those. Default: every channel (always right
    // for a node that writes its channels by position). A node that can render some of them
    // returns `missing`, plus what comes out of the same computation (a kernel writing rgb at
    // once): those are cached too, and the next request finds them.
    virtual image::ChannelSet channelsToRender(const RenderContext& ctx, const image::ChannelSet& missing) const;
    // The channels of each input a render of `channels` reads (one set per input; channels an
    // input lacks are left out of the request). Default: every channel of every input, which is
    // always right; a node reading only some of them overrides it, so upstream renders less.
    virtual std::vector<image::ChannelSet> getChannelsNeeded(const RenderContext& ctx, const image::ChannelSet& channels) const;

    // True if renderTile / renderTileViews writes every pixel of every channel of `out` (of its
    // region, for ViewNodes): the evaluator then doesn't clear the buffer first. Clearing fresh
    // tiles cost ~4 ms per 1080p frame of 5 channels on one thread. Default false (out starts at 0).
    virtual bool writesEveryPixel(const RenderContext&) const { return false; }

    // If the output is exactly one input, return its index; the evaluator then skips this node.
    virtual std::optional<int> isIdentity(const RenderContext&) const { return std::nullopt; }

    // Hash every parameter that affects the output at ctx.frame. Type, frame and inputs are
    // hashed by the evaluator. Missing a parameter here means stale cached pixels.
    virtual void hashParams(core::Hasher& h, const RenderContext& ctx) const = 0;

    // Why this node has no image at ctx.frame although it should (a Read's missing file), or empty.
    // Such an input reads as 0 in renders, but fails a measurement (Evaluator::measure): a count
    // of 0 would look like an answer.
    virtual std::string readError(const RenderContext&) const { return {}; }

    // Fill out (bounds = tile ∩ RoD, channels = channelsToRender(...): look channels up by name). inputs holds one buffer per input
    // and needed frame, flattened in getFramesNeeded() order: input 0's frames, then input 1's, ...
    // With the default (one frame per input), inputs[i] is input i. Each buffer covers exactly
    // getRegionsOfInterest(...)[i]; it has no channels if input i is unconnected.
    virtual void renderTile(const RenderContext& ctx, std::span<const image::ImageBuffer> inputs,
                            image::ImageBuffer& out) const = 0;

protected:
    explicit Node(int numInputs, InputAccess access = InputAccess::Buffers)
        : access_(access), inputs_(static_cast<std::size_t>(numInputs), nullptr) {}

    // (Knob expressions) The graph holding this node (null before Graph adopts it or after removal).
public:
    const Graph* graph() const { return graph_; }
    // A knob by name (null: none; the default: nodes without knobs).
    virtual const class Knob* findKnob(std::string_view) const { return nullptr; }
    virtual int knobCount() const { return 0; }
    virtual const Knob* knobAt(int) const { return nullptr; }
    // The knob decides which frames are read, so it can't follow a measured value (its frames
    // would be known only after rendering).
    virtual bool knobChoosesFrames(const Knob&) const { return false; }
    // Knob expressions naming node `from` now name `to` (Graph::rename calls it on every node
    // after aboutToChange when referencesNode says so).
    virtual bool referencesNode(std::string_view) const { return false; }
    virtual void renameReferences(std::string_view, std::string_view) {}

protected:
    // For nodes whose inputs follow their settings (a Script's script declares them). New
    // slots are unconnected. Never while a render runs.
    void setInputCount(int n) {
        core::bumpEditEpoch();
        inputs_.resize(static_cast<std::size_t>(n), nullptr);
    }

private:
    friend class Graph;
    InputAccess access_;
    std::vector<const Node*> inputs_;
    std::string name_;
    std::uint64_t id_ = 0;
    std::function<void(Node&)> onChanged_;
    std::function<void()> onAboutToChange_;
    const Graph* graph_ = nullptr;
};

// Base for nodes that read their inputs with random access instead of from assembled buffers:
// the Script node, warps, reprojection. Each input frame arrives as a TileView over
// roi ∩ input RoD, where roi comes from getRegionsOfInterest(). Return the input's full RoD (or
// anything larger) there when the reads can't be bounded; nothing is copied, so that is cheap.
class ViewNode : public Node {
public:
    // Fill `region` of out, and nothing else. out.bounds() = tile ∩ RoD, channels = channelsToRender(...);
    // region lies inside out.bounds(). The evaluator renders a tile as strips of rows
    // (render::kStripRows) and may call this for several strips of the same `out` at once, on
    // different threads, so a call must only write rows inside its region. inputs holds one view per
    // input and needed frame (for the whole tile, shared by its strips), flattened in
    // getFramesNeeded() order. A view is empty (no channels) if its input is unconnected. Views stay
    // valid for the duration of the call; read pixels, don't keep them. Whole-image nodes get one
    // call with region = out.bounds().
    virtual void renderTileViews(const RenderContext& ctx, std::span<const image::TileView> inputs,
                                 image::ImageBuffer& out, const core::Box2i& region) const = 0;

    // Sampled rendering (Evaluator::sampled: a viewer zoomed out). A node that can compute single
    // pixels on their own returns true and implements renderSampledViews: `out` is in sample
    // units (its pixel (i, j) is the node's pixel (i * step, j * step)); fill the rows of `region`
    // (sample units, inside out.bounds()) with exactly the values a full render gives those pixels.
    // Inputs are views as above, over the ROIs of the full-resolution box the samples span. Called
    // for several regions of the same `out` at once. Others are rendered fully and subsampled.
    virtual bool rendersSampled(const RenderContext&) const { return false; }
    // True when such a sampled render reads input i only at the pixel it computes (exact reads at
    // (x, y) at any frame it lists, nothing else, no filter): the evaluator may then render that
    // input sampled too (its view holds only the step-th pixels), so a chain zoomed out renders
    // 1/step^2 of its pixels upstream as well. Reads elsewhere in the view are undefined.
    virtual bool readsAtSamples(const RenderContext&, int) const { return false; }
    virtual void renderSampledViews(const RenderContext&, std::span<const image::TileView>, image::ImageBuffer&,
                                    const core::Box2i&, int) const {}

    // Fusion: true when the node is cheap enough per pixel that computing it inside a reader's
    // strips (into a small buffer, not cached) costs about what reading its image back from memory
    // would (a grade, a constant). The evaluator fuses it into readers that read it only at their own
    // pixels (readsAtSamples), unless the reader is being edited: its input is then kept in the cache.
    virtual bool fusable(const RenderContext&) const { return false; }

    // The reads of a tile whose fused inputs a reader may compute itself (one kernel for the
    // chain): per (input, frame), in getFramesNeeded() order, a view (views[k]; empty where fused)
    // or a fused node (nodes[k], rendered at ctxs[k], with its own reads in inputs[k]).
    struct FusedReads {
        std::vector<image::TileView> views;
        std::vector<const ViewNode*> nodes;
        std::vector<RenderContext> ctxs;
        std::vector<FusedReads> inputs;
    };
    // One kernel for a fused chain, per tile: what its strips share (`channels`: the tile's), or null
    // when the node can't compute its fused inputs itself (yet): the evaluator then renders them
    // into strip buffers. renderFused then renders `region` of `out` (sample units when step > 1)
    // as renderTileViews / renderSampledViews would from the fused inputs' strips: the same pixels.
    virtual std::shared_ptr<const void> prepareFused(const RenderContext&, const FusedReads&, const image::ChannelSet&, int) const {
        return nullptr;
    }
    virtual void renderFused(const RenderContext&, const void*, image::ImageBuffer&, const core::Box2i&, int) const {}

protected:
    explicit ViewNode(int numInputs) : Node(numInputs, InputAccess::Views) {}

private:
    // The evaluator calls renderTileViews() for InputAccess::Views; this is never called.
    void renderTile(const RenderContext&, std::span<const image::ImageBuffer>, image::ImageBuffer&) const final;
};

}  // namespace tc::graph
