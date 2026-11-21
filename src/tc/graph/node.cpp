#include "tc/graph/node.h"

namespace tc::graph {

image::ChannelSet Node::getChannels(const RenderContext& ctx) const {
    if (inputCount() > 0 && input(0)) return input(0)->getChannels(ctx);
    return {};
}

std::vector<core::Box2i> Node::getRegionsOfInterest(const RenderContext&, const core::Box2i& outRoi) const {
    return std::vector<core::Box2i>(static_cast<std::size_t>(inputCount()), outRoi);
}

}  // namespace tc::graph
