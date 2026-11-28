#include "fixtures/constant.h"

namespace tc::fixtures {

image::ChannelSet Constant::getChannels(const graph::RenderContext&) const {
    return image::rgbaChannels();
}

void Constant::hashParams(core::Hasher& h, const graph::RenderContext&) const {
    h.add(format_).add(rgba_);
}

void Constant::renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer>,
                          image::ImageBuffer& out) const {
    // By name: a render may ask for some of the channels.
    for (int c = 0; c < out.channelCount(); ++c) out.fill(c, rgba_[static_cast<std::size_t>(image::rgbaChannels().indexOf(out.channels()[static_cast<std::size_t>(c)]))]);
}

}  // namespace tc::fixtures
