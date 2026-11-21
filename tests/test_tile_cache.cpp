#include <catch2/catch_test_macros.hpp>

#include <memory>

#include "tc/render/tile_cache.h"

using tc::render::TileCache;
using tc::render::TilePtr;

namespace {
// One channel, 16x16 floats = 1024 bytes.
TilePtr makeTile() {
    return std::make_shared<tc::image::ImageBuffer>(tc::core::Box2i{0, 0, 16, 16},
                                                    tc::image::ChannelSet{"a"});
}
}  // namespace

TEST_CASE("TileCache evicts least recently used tiles over budget", "[render][cache]") {
    TileCache cache(2 * 1024);
    cache.insert(1, makeTile());
    cache.insert(2, makeTile());
    REQUIRE(cache.find(1));  // 1 is now most recent
    cache.insert(3, makeTile());

    CHECK(cache.size() == 2);
    CHECK(cache.bytesUsed() == 2 * 1024);
    CHECK(cache.find(1));
    CHECK_FALSE(cache.find(2));
    CHECK(cache.find(3));
}

TEST_CASE("TileCache never evicts a tile that is still referenced", "[render][cache]") {
    TileCache cache(1024);
    TilePtr held = makeTile();
    cache.insert(1, held);
    cache.insert(2, makeTile());  // over budget, but 1 is held

    CHECK(cache.find(1));
    CHECK_FALSE(cache.find(2));
}

TEST_CASE("TileCache replaces an existing key", "[render][cache]") {
    TileCache cache(10 * 1024);
    cache.insert(1, makeTile());
    cache.insert(1, makeTile());
    CHECK(cache.size() == 1);
    CHECK(cache.bytesUsed() == 1024);
}
