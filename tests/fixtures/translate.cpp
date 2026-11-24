#include "fixtures/translate.h"

#include <algorithm>

namespace tc::fixtures {

core::Box2i Translate::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return input(0) ? input(0)->getRegionOfDefinition(ctx).translated(dx_, dy_) : core::Box2i{};
}

std::vector<core::Box2i> Translate::getRegionsOfInterest(const graph::RenderContext&,
                                                         const core::Box2i& outRoi) const {
    return {outRoi.translated(-dx_, -dy_)};
}

std::optional<int> Translate::isIdentity(const graph::RenderContext&) const {
    if (dx_ == 0 && dy_ == 0) return 0;
    return std::nullopt;
}

void Translate::renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer> inputs,
                           image::ImageBuffer& out) const {
    const image::ImageBuffer& in = inputs[0];  // bounds = out.bounds shifted by (-dx, -dy)
    const core::Box2i& b = out.bounds();
    for (int c = 0; c < out.channelCount(); ++c) {
        const int ic = in.channels().indexOf(out.channels()[static_cast<std::size_t>(c)]);
        if (ic < 0) continue;
        for (int y = b.y1; y < b.y2; ++y) std::copy_n(in.row(ic, y - dy_), b.width(), out.row(c, y));
    }
}

}  // namespace tc::fixtures
