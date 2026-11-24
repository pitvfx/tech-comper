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

TEST_CASE("TileCache: a new version of an owner drops the old version's tiles", "[render][cache]") {
    TileCache cache(100 * 1024);
    // Owner 7 (a node at a frame), version 100: two tiles.
    cache.insert(1, makeTile(), 7, 100);
    cache.insert(2, makeTile(), 7, 100);
    cache.insert(3, makeTile(), 8, 500);  // another owner
    cache.insert(4, makeTile());          // no owner
    CHECK(cache.size() == 4);
    TilePtr held = cache.find(2);
    // Version 101 (a knob edit): its first tile drops 1 and 2.
    cache.insert(11, makeTile(), 7, 101);
    CHECK_FALSE(cache.find(1));
    CHECK_FALSE(cache.find(2));
    CHECK(held);  // a reader keeps its tile; only the cache let go
    CHECK(cache.find(3));
    CHECK(cache.find(4));
    CHECK(cache.find(11));
    cache.insert(12, makeTile(), 7, 101);  // same version: kept together
    CHECK(cache.find(11));
    CHECK(cache.size() == 4);
    CHECK(cache.bytesUsed() == 4 * 1024);
}
