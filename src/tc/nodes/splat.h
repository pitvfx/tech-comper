#pragma once

#include "tc/nodes/kernel_node.h"

namespace tc::nodes {

// Runs an artist-written kernel for every *source* pixel (input A's RoD); the kernel writes with
// splat(px, py, value[, weight][, filter]) instead of returning a colour. For forward warps (by
// motion vectors), point renders, anything where each source pixel knows where it goes.
//
// Output: input A's RoD, channels rgba + "splat.weight" (the summed weight per pixel, 0 where
// nothing landed: holes). Mode Normalized gives sum(w * value) / sum(w) (0 where sum(w) == 0); Additive gives
// sum(w * value). Accumulation is in double, in a fixed order (source pixels row-major, splats in
// program order, taps j-major), so the result is deterministic. Any output pixel can depend on any
// source pixel, so the node renders its whole image at once (rendersWholeImage).
class Splat final : public KernelNode {
public:
    enum class Mode { Normalized, Additive };

    explicit Splat(int numInputs = 1) : KernelNode(numInputs, expr::KernelKind::Splat) {}

    std::string_view typeName() const override { return "Splat"; }
    bool rendersWholeImage() const override { return true; }

    void setMode(Mode mode) { mode_ = mode; }
    Mode mode() const { return mode_; }

    image::ChannelSet getChannels(const graph::RenderContext&) const override;
    void hashParams(core::Hasher& h, const graph::RenderContext& ctx) const override;
    void renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                         image::ImageBuffer& out) const override;

private:
    Mode mode_ = Mode::Normalized;
};

}  // namespace tc::nodes
