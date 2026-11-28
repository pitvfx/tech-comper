#include "tc/graph/node.h"

#include <cassert>

namespace tc::graph {

image::ChannelSet Node::getChannels(const RenderContext& ctx) const {
    if (inputCount() > 0 && input(0)) return input(0)->getChannels(ctx);
    return {};
}

core::Box2i Node::getFormat(const RenderContext& ctx) const {
    if (inputCount() > 0 && input(0)) return input(0)->getFormat(ctx);
    return {};
}

std::vector<core::Box2i> Node::getRegionsOfInterest(const RenderContext&, const core::Box2i& outRoi) const {
    return std::vector<core::Box2i>(static_cast<std::size_t>(inputCount()), outRoi);
}

image::ChannelSet Node::channelsToRender(const RenderContext& ctx, const image::ChannelSet&) const { return getChannels(ctx); }

std::vector<image::ChannelSet> Node::getChannelsNeeded(const RenderContext& ctx, const image::ChannelSet&) const {
    std::vector<image::ChannelSet> out(static_cast<std::size_t>(inputCount()));
    for (int i = 0; i < inputCount(); ++i)
        if (input(i)) out[static_cast<std::size_t>(i)] = input(i)->getChannels(ctx);
    return out;
}

void ViewNode::renderTile(const RenderContext&, std::span<const image::ImageBuffer>, image::ImageBuffer&) const {
    assert(false && "ViewNode is rendered through renderTileViews()");
}

}  // namespace tc::graph
