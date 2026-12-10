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

TEST_CASE("TileCache: background tiles have their own budget and never evict interactive ones", "[render][cache]") {
    TileCache cache(4 * 1024);  // background budget: half, 2 tiles
    CHECK(cache.prefetchBudget() == 2 * 1024);
    cache.insert(1, makeTile(), 1, 1);
    cache.insert(2, makeTile(), 2, 1);
    cache.insert(3, makeTile(), 3, 1);  // interactive: 3 of 4
    // Background tiles: past their budget they evict each other, the oldest first.
    cache.insert(10, makeTile(), 10, 1, true);
    CHECK(cache.backgroundBytes() == 1024);
    cache.insert(11, makeTile(), 11, 1, true);  // the whole budget is full: 10 goes, not an interactive tile
    CHECK(cache.find(1, true));
    CHECK(cache.find(2, true));
    CHECK(cache.find(3, true));
    CHECK_FALSE(cache.find(10, true));
    CHECK(cache.find(11, true));
    CHECK(cache.backgroundBytes() == 1024);
    // An interactive insert evicts background tiles first.
    cache.insert(4, makeTile(), 4, 1);
    CHECK_FALSE(cache.find(11, true));
    CHECK(cache.backgroundBytes() == 0);
    CHECK(cache.size() == 4);
    // An interactive hit makes a background tile an ordinary one.
    TileCache c2(4 * 1024);
    c2.insert(20, makeTile(), 20, 1, true);
    c2.insert(21, makeTile(), 21, 1, true);
    CHECK(c2.backgroundBytes() == 2 * 1024);
    REQUIRE(c2.find(20));  // interactive
    CHECK(c2.backgroundBytes() == 1024);
    c2.insert(22, makeTile(), 22, 1, true);
    c2.insert(23, makeTile(), 23, 1, true);  // over the background budget: 21 goes, 20 is interactive now
    CHECK(c2.find(20, true));
    CHECK_FALSE(c2.find(21, true));
    // A background render of a tile that is cached interactively keeps it interactive.
    c2.insert(20, makeTile(), 20, 1, true);
    CHECK(c2.backgroundBytes() == 2 * 1024);
    CHECK(c2.size() == 3);
}
