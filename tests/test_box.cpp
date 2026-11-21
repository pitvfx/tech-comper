#include <catch2/catch_test_macros.hpp>

#include <vector>

#include "tc/core/box.h"
#include "tc/core/hash.h"
#include "tc/image/tile.h"

using tc::core::Box2i;

TEST_CASE("Box2i intersect and unite", "[core]") {
    const Box2i a{0, 0, 10, 10}, b{5, 5, 20, 20};
    CHECK(a.intersect(b) == Box2i{5, 5, 10, 10});
    CHECK(a.unite(b) == Box2i{0, 0, 20, 20});
    CHECK(a.intersect(Box2i{20, 20, 30, 30}).empty());
    CHECK(Box2i{}.unite(b) == b);
    CHECK(a.area() == 100);
}

TEST_CASE("floorDiv rounds towards negative infinity", "[image]") {
    using tc::image::floorDiv;
    CHECK(floorDiv(0, 256) == 0);
    CHECK(floorDiv(255, 256) == 0);
    CHECK(floorDiv(256, 256) == 1);
    CHECK(floorDiv(-1, 256) == -1);
    CHECK(floorDiv(-256, 256) == -1);
    CHECK(floorDiv(-257, 256) == -2);
}

TEST_CASE("forEachTile covers the ROI including negative coordinates", "[image]") {
    std::vector<tc::image::TileCoord> tiles;
    tc::image::forEachTile(Box2i{-10, 0, 300, 1}, [&](tc::image::TileCoord t) { tiles.push_back(t); });
    REQUIRE(tiles.size() == 3);
    CHECK(tiles[0] == tc::image::TileCoord{-1, 0});
    CHECK(tiles[2] == tc::image::TileCoord{1, 0});
}

TEST_CASE("Hasher distinguishes values and order", "[core]") {
    using tc::core::Hasher;
    CHECK(Hasher().add(1).add(2).value() != Hasher().add(2).add(1).value());
    CHECK(Hasher().add("ab").value() == Hasher().add(std::string_view("ab")).value());
    CHECK(Hasher().add(1.0f).value() != Hasher().add(1.5f).value());
}
