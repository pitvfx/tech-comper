#include "tc/nodes/expression.h"

namespace tc::nodes {

void Expression::renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                                 image::ImageBuffer& out) const {
    if (!program_) return;  // compile error: black (out starts zeroed)
    const CallSetup call(*this, ctx, inputs);
    expr::execute(*program_, call.exec, out.bounds(), out, backend_);
}

}  // namespace tc::nodes
