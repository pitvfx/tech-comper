#pragma once

#include <array>

#include "tc/graph/node.h"

namespace tc::fixtures {

// Solid RGBA colour over a fixed format box.
class Constant final : public graph::Node {
public:
    Constant(core::Box2i format, std::array<float, 4> rgba) : Node(0), format_(format), rgba_(rgba) {}

    std::string_view typeName() const override { return "Constant"; }
    core::Box2i getRegionOfDefinition(const graph::RenderContext&) const override { return format_; }
    // A display window other than the RoD (overscan, tight data windows): setDisplay; unset, the default.
    void setDisplay(core::Box2i d) {
        core::bumpEditEpoch();
        display_ = d;
    }
    core::Box2i getFormat(const graph::RenderContext& ctx) const override { return display_.empty() ? Node::getFormat(ctx) : display_; }
    image::ChannelSet getChannels(const graph::RenderContext&) const override;
    void hashParams(core::Hasher& h, const graph::RenderContext&) const override;
    // Renders the channels asked for (looked up by name).
    image::ChannelSet channelsToRender(const graph::RenderContext&, const image::ChannelSet& missing) const override { return missing; }
    void renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer>,
                    image::ImageBuffer& out) const override;

private:
    core::Box2i format_;
    core::Box2i display_;
    std::array<float, 4> rgba_;
};

}  // namespace tc::fixtures
