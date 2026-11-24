#include <cassert>
#include "tc/nodes/splat.h"

#include <cmath>
#include <limits>
#include <stdexcept>
#include <vector>

namespace tc::nodes {

image::ChannelSet Splat::getChannels(const graph::RenderContext&) const {
    return {"rgba.red", "rgba.green", "rgba.blue", "rgba.alpha", "splat.weight", "splat.depth"};
}

void Splat::setDepthTolerance(double tolerance) {
    if (!(tolerance >= 0.0) || !std::isfinite(tolerance))
        throw std::invalid_argument("Splat: the depth tolerance must be a finite number >= 0");
    depthTolerance_ = tolerance;
}

void Splat::hashParams(core::Hasher& h, const graph::RenderContext& ctx) const {
    KernelNode::hashParams(h, ctx);
    h.add(mode_).add(depthTolerance_);
}

void Splat::renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                            image::ImageBuffer& out, [[maybe_unused]] const core::Box2i& region) const {
    const core::Box2i& box = out.bounds();  // the whole RoD (rendersWholeImage)
    assert(region == box);
    if (!program_ || box.empty()) {  // compile error: black, weight 0, no depth
        if (!box.empty()) out.fill(5, std::numeric_limits<float>::infinity());
        return;
    }

    // Accumulators: r, g, b, a, weight in double over the output.
    const std::size_t n = static_cast<std::size_t>(box.area());
    std::vector<std::vector<double>> acc(5, std::vector<double>(n, 0.0));
    std::vector<double> zNear(n, std::numeric_limits<double>::infinity());
    expr::SplatTarget target;
    target.box = box;
    target.stride = box.width();
    for (int c = 0; c < 5; ++c) target.planes[c] = acc[static_cast<std::size_t>(c)].data();
    target.zNear = zNear.data();
    target.depthTolerance = depthTolerance_;

    const CallSetup call(*this, ctx, inputs);
    const core::Box2i source = input(0) ? input(0)->getRegionOfDefinition(ctx) : core::Box2i{};
    expr::executeSplat(*program_, call.exec, source, target, backend_);

    // Resolve.
    for (int y = box.y1; y < box.y2; ++y)
        for (int x = box.x1; x < box.x2; ++x) {
            const std::size_t i = static_cast<std::size_t>(y - box.y1) * static_cast<std::size_t>(box.width()) +
                                  static_cast<std::size_t>(x - box.x1);
            const double w = acc[4][i];
            for (int c = 0; c < 4; ++c) {
                const double v = acc[static_cast<std::size_t>(c)][i];
                out.at(c, x, y) = mode_ == Mode::Additive ? float(v) : (w != 0.0 ? float(v / w) : 0.0f);
            }
            out.at(4, x, y) = float(w);
            out.at(5, x, y) = float(zNear[i]);
        }
}

}  // namespace tc::nodes
