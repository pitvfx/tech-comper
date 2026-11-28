#pragma once

#include <cstddef>
#include <vector>

#include "tc/core/box.h"
#include "tc/core/plane_memory.h"
#include "tc/image/channel.h"

namespace tc::image {

// Planar float32 pixels covering `bounds`, one 64-byte-aligned plane per channel, from the plane
// memory pool (core/plane_memory.h: reused tile-sized blocks, huge pages).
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
    float* row(int c, int y) { return planes_[static_cast<std::size_t>(c)].data + rowOffset(y); }
    const float* row(int c, int y) const { return planes_[static_cast<std::size_t>(c)].data + rowOffset(y); }

    float& at(int c, int x, int y) { return row(c, y)[x - bounds_.x1]; }
    float at(int c, int x, int y) const { return row(c, y)[x - bounds_.x1]; }

    void fill(int c, float value);

    // Copy `region` from src for every channel present in both buffers.
    void copyFrom(const ImageBuffer& src, const core::Box2i& region);

    std::size_t byteSize() const;

    // Moves channel c's plane into a new one-channel buffer with the same bounds (no copy). This
    // buffer keeps the channel's name, without pixels: don't read channel c afterwards.
    ImageBuffer takeChannel(int c);

private:
    std::size_t rowOffset(int y) const { return std::size_t(y - bounds_.y1) * std::size_t(bounds_.width()); }

    // One channel's pixels; owns its memory (copies copy it).
    struct Plane {
        float* data = nullptr;
        std::size_t size = 0;  // floats
        Plane() = default;
        explicit Plane(std::size_t n) : data(core::allocatePlane(n)), size(n) {}
        Plane(const Plane& o);
        Plane& operator=(const Plane& o);
        Plane(Plane&& o) noexcept : data(o.data), size(o.size) { o.data = nullptr, o.size = 0; }
        Plane& operator=(Plane&& o) noexcept;
        ~Plane() { core::freePlane(data, size); }
    };

    core::Box2i bounds_;
    ChannelSet channels_;
    std::vector<Plane> planes_;
};

}  // namespace tc::image
