#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/image/channel.h"
#include "tc/image/image_buffer.h"

namespace tc::graph {

struct RenderContext {
    double frame = 0.0;
};

// Base class for every image-processing node. Nodes are evaluated by tc::render::Evaluator:
// all methods must be const, deterministic given (params, inputs, frame), and thread-safe.
class Node {
public:
    virtual ~Node() = default;
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    virtual std::string_view typeName() const = 0;

    int inputCount() const { return static_cast<int>(inputs_.size()); }
    const Node* input(int i) const { return inputs_.at(static_cast<std::size_t>(i)); }
    void setInput(int i, const Node* node) { inputs_.at(static_cast<std::size_t>(i)) = node; }

    // Pixel bounds produced at ctx.frame. Pixels outside are zero.
    virtual core::Box2i getRegionOfDefinition(const RenderContext& ctx) const = 0;

    // Channels produced. Default: those of input 0.
    virtual image::ChannelSet getChannels(const RenderContext& ctx) const;

    // Region needed from each input to render outRoi. Default: outRoi for every input.
    virtual std::vector<core::Box2i> getRegionsOfInterest(const RenderContext& ctx,
                                                          const core::Box2i& outRoi) const;

    // If the output is exactly one input, return its index; the evaluator then skips this node.
    virtual std::optional<int> isIdentity(const RenderContext&) const { return std::nullopt; }

    // Hash every parameter that affects the output at ctx.frame. Type, frame and inputs are
    // hashed by the evaluator. Missing a parameter here means stale cached pixels.
    virtual void hashParams(core::Hasher& h, const RenderContext& ctx) const = 0;

    // Fill out (bounds = tile ∩ RoD, channels = getChannels()). inputs[i] covers exactly
    // getRegionsOfInterest(...)[i]; it has no channels if input i is unconnected.
    virtual void renderTile(const RenderContext& ctx, std::span<const image::ImageBuffer> inputs,
                            image::ImageBuffer& out) const = 0;

protected:
    explicit Node(int numInputs) : inputs_(static_cast<std::size_t>(numInputs), nullptr) {}

private:
    std::vector<const Node*> inputs_;
};

}  // namespace tc::graph
