#include "tc/image/image_buffer.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace tc::image {

ImageBuffer::Plane::Plane(const Plane& o) : data(core::allocatePlane(o.size)), size(o.size) {
    if (size) std::memcpy(data, o.data, size * sizeof(float));
}

ImageBuffer::Plane& ImageBuffer::Plane::operator=(const Plane& o) {
    if (this != &o) *this = Plane(o);
    return *this;
}

ImageBuffer::Plane& ImageBuffer::Plane::operator=(Plane&& o) noexcept {
    if (this != &o) {
        core::freePlane(data, size);
        data = std::exchange(o.data, nullptr);
        size = std::exchange(o.size, 0);
    }
    return *this;
}

ImageBuffer::ImageBuffer(core::Box2i bounds, ChannelSet channels)
    : ImageBuffer(bounds, std::move(channels), Uninitialized{}) {
    for (Plane& p : planes_)
        if (p.size) std::memset(p.data, 0, p.size * sizeof(float));
}

ImageBuffer::ImageBuffer(core::Box2i bounds, ChannelSet channels, Uninitialized)
    : bounds_(bounds.empty() ? core::Box2i{} : bounds), channels_(std::move(channels)) {
    planes_.reserve(channels_.size());
    for (std::size_t c = 0; c < channels_.size(); ++c) planes_.emplace_back(static_cast<std::size_t>(bounds_.area()));
}

void ImageBuffer::fill(int c, float value) {
    Plane& p = planes_[static_cast<std::size_t>(c)];
    std::fill(p.data, p.data + p.size, value);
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
    std::size_t n = 0;
    for (const Plane& p : planes_) n += p.size;
    return n * sizeof(float);
}

ImageBuffer ImageBuffer::takeChannel(int c) {
    ImageBuffer out;
    out.bounds_ = bounds_;
    out.channels_ = ChannelSet{channels_[static_cast<std::size_t>(c)]};
    out.planes_.push_back(std::move(planes_[static_cast<std::size_t>(c)]));
    return out;
}

}  // namespace tc::image
