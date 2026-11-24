#pragma once

#include "tc/nodes/kernel_node.h"

namespace tc::nodes {

// Runs an artist-written kernel for every output pixel (a gather). The kernel writes `out`
// (`out = v`, `out.rgb = ...`, `out.depth.Z = ...`, or `return v;` for rgba); every channel starts
// at input A's value. Output channels: input A's, plus any new ones the script writes; the ones
// it doesn't write pass through from A. See KernelNode for inputs, uniforms and requests.
class Expression final : public KernelNode {
public:
    explicit Expression(int numInputs = 1) : KernelNode(numInputs, expr::KernelKind::Gather) {}

    std::string_view typeName() const override { return "Expression"; }
    image::ChannelSet getChannels(const graph::RenderContext& ctx) const override;
    void renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                         image::ImageBuffer& out, const core::Box2i& region) const override;
};

}  // namespace tc::nodes
