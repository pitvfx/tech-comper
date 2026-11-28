#pragma once

#include "tc/graph/node.h"

namespace tc::fixtures {

// Integer-pixel translation of input 0. Exercises ROI mapping across tile boundaries.
class Translate final : public graph::Node {
public:
    Translate(int dx = 0, int dy = 0) : Node(1), dx_(dx), dy_(dy) {}

    std::string_view typeName() const override { return "Translate"; }
    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    std::vector<core::Box2i> getRegionsOfInterest(const graph::RenderContext&,
                                                  const core::Box2i& outRoi) const override;
    std::optional<int> isIdentity(const graph::RenderContext&) const override;
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override { h.add(dx_).add(dy_); }
    // Renders the channels asked for (looked up by name).
    image::ChannelSet channelsToRender(const graph::RenderContext&, const image::ChannelSet& missing) const override { return missing; }
    void renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer> inputs,
                    image::ImageBuffer& out) const override;

private:
    int dx_, dy_;
};

}  // namespace tc::fixtures
