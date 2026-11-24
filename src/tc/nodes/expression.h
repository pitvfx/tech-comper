#pragma once

#include "tc/nodes/kernel_node.h"

namespace tc::nodes {

// Runs an artist-written kernel for every output pixel; the kernel returns the pixel's rgba as a
// vec4 (a gather). See KernelNode for inputs, uniforms and requests.
class Expression final : public KernelNode {
public:
    explicit Expression(int numInputs = 1) : KernelNode(numInputs, expr::KernelKind::Gather) {}

    std::string_view typeName() const override { return "Expression"; }
    image::ChannelSet getChannels(const graph::RenderContext&) const override { return image::rgbaChannels(); }
    void renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                         image::ImageBuffer& out, const core::Box2i& region) const override;
};

}  // namespace tc::nodes
