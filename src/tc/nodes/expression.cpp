#include "tc/nodes/expression.h"

#include <algorithm>
#include <cstring>

namespace tc::nodes {

image::ChannelSet Expression::getChannels(const graph::RenderContext& ctx) const {
    if (!program_) return image::rgbaChannels();  // a compile error renders black rgba
    // Input A's channels (passed through or rewritten), then the new ones the script writes.
    image::ChannelSet out = input(0) ? input(0)->getChannels(ctx) : image::ChannelSet{};
    for (const std::string& c : program_->function.outputs) out.insert(c);
    return out;
}

void Expression::renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                                 image::ImageBuffer& out, const core::Box2i& region) const {
    if (!program_) return;  // compile error: black (out starts zeroed)
    const CallSetup call(*this, ctx, inputs);
    if (!program_->function.outputs.empty()) expr::execute(*program_, call.exec, region, out, backend_);

    // Channels of A the script doesn't write: copied from A at the kernel's frame.
    const std::vector<std::string> pass = passThroughChannels(ctx);
    if (pass.empty() || call.inputs.empty()) return;
    const expr::InputFrames& a = call.inputs[0];
    const auto f = std::find(a.frames.begin(), a.frames.end(), kernelFrame(ctx));
    if (f == a.frames.end()) return;
    const image::TileView& view = a.views[static_cast<std::size_t>(f - a.frames.begin())];
    const core::Box2i live = region.intersect(view.bounds());
    for (const std::string& name : pass) {
        const int vc = view.channelIndex(name);
        const int oc = out.channels().indexOf(name);
        if (vc < 0 || oc < 0) continue;
        for (int y = live.y1; y < live.y2; ++y) {
            float* row = out.row(oc, y) - out.bounds().x1;
            // Row runs within one cached tile are contiguous: copy them whole.
            for (int x = live.x1; x < live.x2;) {
                const int end = std::min(live.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                const image::TileView::Pixel p = view.pixel(x, y);
                std::memcpy(row + x, p.planes[vc] + p.offset, sizeof(float) * static_cast<std::size_t>(end - x));
                x = end;
            }
        }
    }
}

}  // namespace tc::nodes
