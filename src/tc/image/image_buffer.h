#pragma once

#include <cstddef>
#include <vector>

#include "tc/core/aligned_allocator.h"
#include "tc/core/box.h"
#include "tc/image/channel.h"

namespace tc::image {

// Planar float32 pixels covering `bounds`, one 64-byte-aligned plane per channel.
// Row stride equals bounds.width() (no padding yet).
class ImageBuffer {
public:
    ImageBuffer() = default;
    ImageBuffer(core::Box2i bounds, ChannelSet channels);  // zero-initialised
    // Without clearing: for code that writes every pixel (or clears in parallel itself).
    struct Uninitialized {};
    ImageBuffer(core::Box2i bounds, ChannelSet channels, Uninitialized);

    const core::Box2i& bounds() const { return bounds_; }
    const ChannelSet& channels() const { return channels_; }
    int channelCount() const { return static_cast<int>(planes_.size()); }

    // Pointer to pixel (bounds.x1, y) of channel c.
    float* row(int c, int y) { return planes_[c].data() + rowOffset(y); }
    const float* row(int c, int y) const { return planes_[c].data() + rowOffset(y); }

    float& at(int c, int x, int y) { return row(c, y)[x - bounds_.x1]; }
    float at(int c, int x, int y) const { return row(c, y)[x - bounds_.x1]; }

    void fill(int c, float value);

    // Copy `region` from src for every channel present in both buffers.
    void copyFrom(const ImageBuffer& src, const core::Box2i& region);

    std::size_t byteSize() const;

private:
    std::size_t rowOffset(int y) const { return std::size_t(y - bounds_.y1) * std::size_t(bounds_.width()); }

    core::Box2i bounds_;
    ChannelSet channels_;
    std::vector<core::AlignedVector<float>> planes_;
};

}  // namespace tc::image
