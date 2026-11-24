#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <utility>

#include "tc/core/aligned_allocator.h"
#include "tc/image/image_buffer.h"

using tc::core::Box2i;
using tc::image::ChannelSet;
using tc::image::ImageBuffer;

TEST_CASE("ImageBuffer is planar, zeroed and aligned", "[image]") {
    ImageBuffer buf(Box2i{-4, 10, 60, 20}, ChannelSet{"rgba.red", "depth.Z"});
    REQUIRE(buf.channelCount() == 2);
    CHECK(buf.byteSize() == 2 * 64 * 10 * sizeof(float));
    CHECK(buf.at(1, -4, 10) == 0.0f);
    for (int c = 0; c < 2; ++c)
        CHECK(reinterpret_cast<std::uintptr_t>(buf.row(c, 10)) % tc::core::kSimdAlignment == 0);

    buf.at(1, 59, 19) = 3.0f;
    CHECK(buf.at(1, 59, 19) == 3.0f);
    CHECK(buf.at(0, 59, 19) == 0.0f);
}

TEST_CASE("ImageBuffer::copyFrom copies the overlap of matching channels", "[image]") {
    ImageBuffer src(Box2i{0, 0, 8, 8}, ChannelSet{"a", "b"});
    src.fill(0, 1.0f);
    src.fill(1, 2.0f);

    ImageBuffer dst(Box2i{4, 4, 12, 12}, ChannelSet{"b", "c"});
    dst.copyFrom(src, Box2i{0, 0, 100, 100});

    CHECK(dst.at(0, 4, 4) == 2.0f);    // b, inside overlap
    CHECK(dst.at(0, 7, 7) == 2.0f);
    CHECK(dst.at(0, 8, 8) == 0.0f);    // outside src
    CHECK(dst.at(1, 4, 4) == 0.0f);    // c not in src
}

TEST_CASE("Plane memory: tile planes are reused, larger ones aligned", "[image]") {
    const std::size_t tile = tc::core::kPlaneBlockBytes / sizeof(float);
    float* a = tc::core::allocatePlane(tile);
    REQUIRE(a);
    CHECK(reinterpret_cast<std::uintptr_t>(a) % 64 == 0);
    a[0] = 1.0f;
    a[tile - 1] = 2.0f;
    const bool pooled = tc::core::planeMemoryStats().slabBytes > 0;  // sanitizer builds bypass the pool
    tc::core::freePlane(a, tile);
    float* b = tc::core::allocatePlane(100);  // smaller planes use a block too
    if (pooled) CHECK(b == a);               // the block just freed, already touched
    tc::core::freePlane(b, 100);
    float* big = tc::core::allocatePlane(3 * tile);
    REQUIRE(big);
    CHECK(reinterpret_cast<std::uintptr_t>(big) % 64 == 0);
    big[3 * tile - 1] = 1.0f;
    tc::core::freePlane(big, 3 * tile);
    CHECK(tc::core::allocatePlane(0) == nullptr);
}

TEST_CASE("ImageBuffer copies and moves own their planes", "[image]") {
    tc::image::ImageBuffer a(tc::core::Box2i{0, 0, 300, 2}, {"r", "g"});
    a.at(1, 299, 1) = 5.0f;
    tc::image::ImageBuffer b = a;
    b.at(1, 299, 1) = 6.0f;
    CHECK(a.at(1, 299, 1) == 5.0f);
    tc::image::ImageBuffer c = std::move(b);
    CHECK(c.at(1, 299, 1) == 6.0f);
    a = c;
    CHECK(a.at(1, 299, 1) == 6.0f);
    CHECK(a.byteSize() == 300u * 2 * 2 * sizeof(float));
}
