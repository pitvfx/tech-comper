#include "tc/image/image_buffer.h"

#include <algorithm>
#include <utility>

namespace tc::image {

ImageBuffer::ImageBuffer(core::Box2i bounds, ChannelSet channels)
    : bounds_(bounds.empty() ? core::Box2i{} : bounds), channels_(std::move(channels)) {
    planes_.resize(channels_.size());
    for (auto& p : planes_) p.assign(static_cast<std::size_t>(bounds_.area()), 0.0f);
}

ImageBuffer::ImageBuffer(core::Box2i bounds, ChannelSet channels, Uninitialized)
    : bounds_(bounds.empty() ? core::Box2i{} : bounds), channels_(std::move(channels)) {
    planes_.resize(channels_.size());
    for (auto& p : planes_) p.resize(static_cast<std::size_t>(bounds_.area()));
}

void ImageBuffer::fill(int c, float value) {
    std::fill(planes_[c].begin(), planes_[c].end(), value);
}

void ImageBuffer::copyFrom(const ImageBuffer& src, const core::Box2i& region) {
    const core::Box2i r = region.intersect(bounds_).intersect(src.bounds_);
    if (r.empty()) return;
    for (int c = 0; c < channelCount(); ++c) {
        const int sc = src.channels_.indexOf(channels_[c]);
        if (sc < 0) continue;
        for (int y = r.y1; y < r.y2; ++y) {
            const float* s = src.row(sc, y) + (r.x1 - src.bounds_.x1);
            std::copy_n(s, r.width(), row(c, y) + (r.x1 - bounds_.x1));
        }
    }
}

std::size_t ImageBuffer::byteSize() const {
    return planes_.size() * static_cast<std::size_t>(bounds_.area()) * sizeof(float);
}

}  // namespace tc::image
