#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/core/measure_slot.h"
#include "tc/graph/node.h"
#include "tc/image/channel.h"
#include "tc/image/tile_view.h"

// Values a node measures over its whole image at a frame (a Script's `output` params): computed by
// render::Evaluator::measure, once per measure key, and read by the node itself and by knob
// expressions of others.
namespace tc::graph {

struct NodeOutput {
    std::string name, label, tooltip, typeName;
    int components = 1;
    bool integer = false, hidden = false;
    int first = 0;  // its first component in MeasureValues
};

// Every component of every output.
using MeasureValues = std::vector<double>;

// What the evaluator needs from a node to measure it. Const, deterministic and thread-safe, as Node.
class Measurable {
public:
    virtual ~Measurable() = default;
    virtual const std::vector<NodeOutput>& outputs() const = 0;
    // The frames whose values the node's own pixels at ctx.frame depend on (sorted, each once;
    // usually none or ctx.frame): they are measured before it renders.
    virtual std::vector<double> ownOutputFrames(const RenderContext& ctx) const = 0;
    // False (disabled, a required input missing): every value is 0 and nothing runs.
    virtual bool measures(const RenderContext& ctx) const = 0;
    // Everything the values depend on but the type, the frame and the inputs' images.
    virtual void hashMeasure(core::Hasher& h, const RenderContext& ctx) const = 0;
    // Per input: the frames read, the region a box of pixels reads, and the channels.
    virtual FramesNeeded measureFrames(const RenderContext& ctx) const = 0;
    virtual std::vector<core::Box2i> measureRegions(const RenderContext& ctx, const core::Box2i& box) const = 0;
    virtual std::vector<image::ChannelSet> measureChannels(const RenderContext& ctx) const = 0;
    // Adds the pixels of `piece` to `slots` (one per component). inputs: a view per input and
    // frame, flattened in measureFrames order.
    virtual void measurePiece(const RenderContext& ctx, std::span<const image::TileView> inputs, const core::Box2i& piece,
                              std::span<core::MeasureSlot> slots) const = 0;
    // The values, from the pieces' slots merged in order (the order defines a sum's rounding).
    virtual MeasureValues finishMeasure(std::span<const std::vector<core::MeasureSlot>> pieces) const = 0;
};

// Where a node finds measured values during a request (RenderContext::measures).
class MeasureSource {
public:
    virtual ~MeasureSource() = default;
    // The measure key: what the values depend on. Never renders or measures.
    virtual core::Hash key(const Node& node, const RenderContext& ctx) const = 0;
    // The values. A rendering source measures if needed (and throws if that fails); a known-only
    // one gives null when they haven't been measured.
    virtual std::shared_ptr<const MeasureValues> values(const Node& node, const RenderContext& ctx) const = 0;
};

}  // namespace tc::graph
