#include "fixtures/multiply.h"

namespace tc::fixtures {

core::Box2i Multiply::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    return input(0) ? input(0)->getRegionOfDefinition(ctx) : core::Box2i{};
}

std::optional<int> Multiply::isIdentity(const graph::RenderContext&) const {
    if (gain_ == 1.0f) return 0;
    return std::nullopt;
}

void Multiply::renderTile(const graph::RenderContext&, std::span<const image::ImageBuffer> inputs,
                          image::ImageBuffer& out) const {
    const image::ImageBuffer& in = inputs[0];  // same bounds as out (default ROI)
    const core::Box2i& b = out.bounds();
    const float g = gain_;
    for (int c = 0; c < out.channelCount(); ++c) {
        const int ic = in.channels().indexOf(out.channels()[static_cast<std::size_t>(c)]);
        if (ic < 0) continue;
        for (int y = b.y1; y < b.y2; ++y) {
            const float* __restrict s = in.row(ic, y);
            float* __restrict d = out.row(c, y);
            for (int x = 0; x < b.width(); ++x) d[x] = s[x] * g;
        }
    }
}

}  // namespace tc::fixtures
