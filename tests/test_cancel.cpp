#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <bit>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <thread>

#include "tc/graph/graph.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#include "tc/render/render_thread.h"
#if defined(TC_HAVE_IO)
#include "tc/io/write.h"
#endif

using tc::core::Box2i;
using tc::graph::RenderCancelled;
using tc::graph::RenderContext;

namespace {

// A constant 1 over `box` that counts the tiles it renders and sets `trip` once `after` of them
// have rendered: a render that cancels itself part way, at a known point.
class Tripwire final : public tc::graph::Node {
public:
    Tripwire(Box2i box, std::atomic<bool>& trip, int after) : Node(0), box_(box), trip_(trip), after_(after) {}
    std::string_view typeName() const override { return "Tripwire"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return box_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::ChannelSet({"rgba.red"}); }
    void hashParams(tc::core::Hasher&, const RenderContext&) const override {}
    void renderTile(const RenderContext&, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        for (int y = out.bounds().y1; y < out.bounds().y2; ++y)
            std::fill_n(out.row(0, y), out.bounds().width(), 1.0f);
        if (rendered.fetch_add(1) + 1 == after_) trip_ = true;
    }
    mutable std::atomic<int> rendered{0};

private:
    Box2i box_;
    std::atomic<bool>& trip_;
    int after_;
};

}  // namespace

TEST_CASE("A cancelled render throws, caches only finished tiles, and the next render completes", "[render][cancel]") {
    for (int threads : {1, 0}) {
        INFO("threads " << threads);
        std::atomic<bool> cancel{false};
        tc::graph::Graph g;
        auto& wire = g.create<Tripwire>(Box2i{0, 0, 2048, 1024}, cancel, 3);  // 32 tiles
        tc::render::TileCache cache(256ull << 20);
        tc::render::Evaluator ev(cache, {threads});
        const RenderContext ctx{1.0, &cancel};
        CHECK_THROWS_AS(ev.readRegion(&wire, ctx, Box2i{0, 0, 2048, 1024}), RenderCancelled);
        const int before = wire.rendered.load();
        CHECK(before >= 3);
        CHECK(before < 32);                        // it stopped part way
        CHECK(int(cache.size()) == before);        // every finished tile is kept, nothing else
        cancel = false;
        const auto img = ev.readRegion(&wire, RenderContext{1.0, &cancel}, Box2i{0, 0, 2048, 1024});
        CHECK(img.at(0, 2047, 1023) == 1.0f);
        CHECK(wire.rendered.load() == 32);         // the finished tiles weren't rendered again
    }
}

TEST_CASE("Cancelling stops gathers, sampled renders and scatters before they finish", "[render][cancel]") {
    tc::graph::Graph g;
    auto& gather = g.create<tc::nodes::Script>();
    gather.setFormat(Box2i{0, 0, 600, 400});
    REQUIRE(gather.setSource("out = vec4(float(x));").empty());
    auto& scatter = g.create<tc::nodes::Script>();
    REQUIRE(scatter.setSource("input A;\nwrite(x + 1, y, in);").empty());
    REQUIRE(g.connect(scatter, 0, &gather));
    tc::render::TileCache cache(256ull << 20);
    tc::render::Evaluator ev(cache);
    std::atomic<bool> cancel{true};
    const RenderContext ctx{1.0, &cancel};
    CHECK_THROWS_AS(ev.readRegion(&gather, ctx, Box2i{0, 0, 600, 400}), RenderCancelled);
    CHECK_THROWS_AS(ev.sampled(&gather, ctx, Box2i{0, 0, 600, 400}, 4), RenderCancelled);
    CHECK_THROWS_AS(ev.view(&scatter, ctx, Box2i{0, 0, 600, 400}), RenderCancelled);
    CHECK(cache.size() == 0);
    cancel = false;
    CHECK(ev.sample(scatter, ctx, 11, 3, "rgba.red") == 10.0f);
}

TEST_CASE("A one-thread scatter stops between bands of rows when cancelled, and gives the same bits after", "[render][cancel]") {
    // The serial path runs the source in bands of kSplatChunkRows rows, checking the flag before each.
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Script>();
    src.setFormat(Box2i{0, 0, 1024, 2048});  // 8 bands
    REQUIRE(src.setSource("out = vec4(float(x % 7), float(y % 5), 0.5, 1.0);").empty());
    auto& scatter = g.create<tc::nodes::Script>();
    REQUIRE(scatter.setSource("input A;\nvec4 a = vec4(0.0);\nfor (int i = 0; i < 200; ++i) a += vec4(sin(float(i + x)) * 1e-4);\n"
                              "write(float(x) + 0.3, float(y) - 0.7, in + a);").empty());
    REQUIRE(g.connect(scatter, 0, &src));
    tc::render::TileCache cache(1ull << 30);
    tc::render::Evaluator one(cache, {1}), all(cache);
    (void)one.readRegion(&src, RenderContext{1.0}, Box2i{0, 0, 1024, 2048});
    std::atomic<bool> cancel{false};
    std::thread trip([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        cancel = true;
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_THROWS_AS(one.readRegion(&scatter, RenderContext{1.0, &cancel}, Box2i{0, 0, 1024, 2048}), RenderCancelled);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    trip.join();
    // A full render takes several bands' time; the cancel landed in the second band at the latest.
    const auto t1 = std::chrono::steady_clock::now();
    const auto serial = one.readRegion(&scatter, RenderContext{1.0}, Box2i{0, 0, 1024, 2048});
    const double full = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    CHECK(ms < 30.0 + full / 2);
    // Banded serial == threaded, bit for bit.
    cache.clear();
    const auto threaded = all.readRegion(&scatter, RenderContext{1.0}, Box2i{0, 0, 1024, 2048});
    for (int c = 0; c < serial.channelCount(); ++c)
        for (int y = 0; y < 2048; y += 7)
            for (int x = 0; x < 1024; ++x)
                if (std::bit_cast<std::uint32_t>(serial.at(c, x, y)) != std::bit_cast<std::uint32_t>(threaded.at(c, x, y)))
                    FAIL("differs at " << x << "," << y);
}

TEST_CASE("RenderThread: the latest job wins, stop waits, errors don't stop the thread", "[render][cancel]") {
    tc::render::RenderThread t;
    std::atomic<int> state{0};  // 1: the first job runs; 2: it saw the cancel; 3: the second job ran
    t.submit([&](const std::atomic<bool>& cancel) {
        state = 1;
        while (!cancel) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        state = 2;
        throw RenderCancelled();
    });
    while (state != 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(t.busy());
    t.submit([&](const std::atomic<bool>& cancel) {
        CHECK_FALSE(cancel);  // a fresh flag for each job
        state = 3;
    });
    t.stop();  // waits for the running job; the queued one may have run or been dropped
    CHECK((state == 2 || state == 3));
    CHECK_FALSE(t.busy());
    // A job that throws something else, then one that runs.
    t.submit([](const std::atomic<bool>&) { throw std::runtime_error("oops"); });
    t.stop();
    std::atomic<bool> ran{false};
    t.submit([&](const std::atomic<bool>&) { ran = true; });
    while (t.busy()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(ran);
    // cancel() drops what is queued.
    std::atomic<bool> release{false};
    t.submit([&](const std::atomic<bool>& cancel) {
        while (!cancel && !release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    std::atomic<bool> dropped{true};
    t.submit([&](const std::atomic<bool>&) { dropped = false; });
    t.cancel();
    t.stop();
    CHECK(dropped);
}

TEST_CASE("The edit guard runs before every change a render could see", "[graph][cancel]") {
    tc::graph::Graph g;
    int calls = 0;
    std::size_t nodesSeen = 99;
    g.setEditGuard([&] {
        ++calls;
        nodesSeen = g.nodes().size();
    });
    auto& a = g.create<tc::nodes::Script>();  // renders walk the node list (knob expressions)
    CHECK(calls == 1);
    CHECK(nodesSeen == 0);  // before the list changes
    auto& b = g.create<tc::nodes::Script>();
    CHECK(calls == 2);
    CHECK(nodesSeen == 1);
    calls = 0;
    REQUIRE(a.setSource("param float k = 1.0;\nout = vec4(k);").empty());
    CHECK(calls == 1);
    a.setParam("k", {2.0});
    a.setParamKey("k", 3.0, {4.0});
    a.setFormat(Box2i{0, 0, 10, 10});
    a.setClampAlpha(false);
    CHECK(calls == 5);
    REQUIRE(b.setSource("input A;\nout = in;").empty());
    const int before = calls;
    REQUIRE(g.connect(b, 0, &a));
    CHECK(calls > before);
    const int connected = calls;
    REQUIRE(g.connect(b, 0, &a));  // no change, no guard
    CHECK(calls == connected);
    g.setPosition(a, 1, 2);
    CHECK(calls == connected);
    a.knob("k")->setValue(0, 5.0);  // direct knob edits call aboutToChange themselves
    CHECK(calls == connected);
    a.aboutToChange();
    CHECK(calls == connected + 1);
    g.rename(a, "Grade");  // renders look nodes up by name (knob expressions)
    CHECK(calls == connected + 2);
    g.remove(a);
    CHECK(calls > connected + 2);
}

TEST_CASE("Nodes can be added while a render looks nodes up by name", "[graph][cancel]") {
    tc::graph::Graph g;
    tc::render::RenderThread t;
    g.setEditGuard([&] { t.stop(); });
    for (int i = 0; i < 300; ++i) {
        std::atomic<bool> started{false};
        t.submit([&](const std::atomic<bool>& cancel) {
            while (!cancel) {
                (void)g.find("missing");  // what a knob expression does
                started = true;
            }
        });
        while (!started) std::this_thread::yield();
        g.create<tc::nodes::Script>();  // without the guard the list moved under the reader
    }
    t.stop();
    CHECK(g.nodes().size() == 300);
}

#if defined(TC_HAVE_IO)
TEST_CASE("A cancelled Write render writes no file", "[io][cancel]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Script>();
    e.setFormat(Box2i{0, 0, 64, 32});
    REQUIRE(e.setSource("out = vec4(0.5);").empty());
    auto& w = g.create<tc::io::Write>();
    REQUIRE(g.connect(w, 0, &e));
    const auto dir = std::filesystem::temp_directory_path() / ("tc_cancel_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    w.setPath((dir / "out.####.exr").string());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    std::atomic<bool> cancel{true};
    CHECK_THROWS_AS(w.render(ev, 1.0, &cancel), RenderCancelled);
    CHECK_FALSE(std::filesystem::exists(dir / "out.0001.exr"));
    cancel = false;
    CHECK(w.render(ev, 1.0, &cancel).empty());
    CHECK(std::filesystem::exists(dir / "out.0001.exr"));
    std::filesystem::remove_all(dir);
}
#endif
