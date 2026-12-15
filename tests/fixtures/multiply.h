#pragma once

#include "tc/graph/node.h"

namespace tc::fixtures {

// Multiplies every channel of input 0 by a scalar gain.
class Multiply final : public graph::Node {
public:
    explicit Multiply(float gain = 1.0f) : Node(1), gain_(gain) {}

    void setGain(float gain) {
        aboutToChange();
        core::bumpEditEpoch();
        gain_ = gain;
    }

    std::string_view typeName() const override { return "Multiply"; }
    core::Box2i getRegionOfDefinition(const graph::RenderContext& ctx) const override;
    std::optional<int> isIdentity(const graph::RenderContext&) const override;
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override { h.add(gain_); }
    // Renders the channels asked for (looked up by name).
    image::ChannelSet channelsToRender(const graph::RenderContext&, const image::ChannelSet& missing) const override { return missing; }
    void renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer> inputs,
                    image::ImageBuffer& out) const override;

private:
    float gain_;
};

}  // namespace tc::fixtures
