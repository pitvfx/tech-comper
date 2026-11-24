#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>

#include "tc/render/parallel.h"

using namespace tc::render::detail;
using tc::render::kThreadsAvailable;

// Catch2 assertions aren't thread-safe: bodies below only count, the test thread checks.

TEST_CASE("parallelFor runs every index exactly once", "[render][threads]") {
    Arena arena(0);
    if (kThreadsAvailable) CHECK(arena.concurrency() == int(std::thread::hardware_concurrency()));
    for (int n : {0, 1, 2, 7, 1000}) {
        std::vector<std::atomic<int>> hits(static_cast<std::size_t>(n));
        arena.execute([&] { parallelFor(n, [&](int i) { ++hits[static_cast<std::size_t>(i)]; }); });
        for (auto& h : hits) REQUIRE(h == 1);
    }
    CHECK(Arena(1).concurrency() == 1);
}

TEST_CASE("callOnce runs its body once under contention; a throw lets the next caller retry", "[render][threads]") {
    Arena arena(0);
    OnceFlag flag;
    std::atomic<int> runs{0}, seen{0};
    arena.execute([&] {
        parallelFor(500, [&](int) {
            callOnce(flag, [&] { ++runs; });
            ++seen;
        });
    });
    CHECK(runs == 1);
    CHECK(seen == 500);

    OnceFlag failing;
    int attempts = 0;
    CHECK_THROWS_AS(callOnce(failing, [&] { ++attempts; throw std::runtime_error("render failed"); }), std::runtime_error);
    callOnce(failing, [&] { ++attempts; });
    callOnce(failing, [&] { ++attempts; });
    CHECK(attempts == 2);
}

TEST_CASE("callOnce inside nested parallel loops can't wait on itself", "[render][threads]") {
    // Every outer item needs the same shared result, whose computation is itself a parallel loop:
    // the shape of many output tiles needing one upstream tile. A thread waiting inside the shared
    // loop must not steal another outer item (which would wait for the flag it is running).
    Arena arena(0);
    for (int round = 0; round < 20; ++round) {
        OnceFlag flag;
        std::atomic<int> inner{0}, outer{0};
        arena.execute([&] {
            parallelFor(64, [&](int) {
                callOnce(flag, [&] { parallelFor(256, [&](int) { ++inner; }); });
                ++outer;
            });
        });
        REQUIRE(inner == 256);
        REQUIRE(outer == 64);
    }
}

TEST_CASE("A throw in one loop never cuts short a loop nested in another item", "[render][threads]") {
    // Item 0 throws while the others run a shared computation that is itself a loop. That
    // computation must either be complete or not have run: never "done" with items skipped.
    Arena arena(0);
    for (int round = 0; round < 50; ++round) {
        OnceFlag flag;
        std::atomic<int> inner{0};
        std::atomic<bool> done{false};
        CHECK_THROWS_AS(arena.execute([&] {
                            parallelFor(64, [&](int i) {
                                if (i == 0) {
                                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                                    throw std::runtime_error("one tile failed");
                                }
                                callOnce(flag, [&] {
                                    parallelFor(2000, [&](int) { ++inner; });
                                    done = true;
                                });
                            });
                        }),
                        std::runtime_error);
        if (done) REQUIRE(inner == 2000);
    }
}

TEST_CASE("Arenas can be entered from several threads at once", "[render][threads]") {
    Arena arena(4);
    std::atomic<int> total{0};
    std::vector<std::thread> callers;
    for (int t = 0; t < 4; ++t)
        callers.emplace_back([&] { arena.execute([&] { parallelFor(100, [&](int) { ++total; }); }); });
    for (auto& t : callers) t.join();
    CHECK(total == 400);
}
