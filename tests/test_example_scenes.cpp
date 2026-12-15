// The example scenes (examples/scenes/*.tcs) load without warnings, and those that don't need
// footage render. The footage ones (keyer, diamond keyer, additive despill) read
// $TC_FOOTAGE/tears_of_steel/07_1b/: rendered too when the frames are there.
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <string>

#include "tc/graph/graph.h"
#include "tc/render/evaluator.h"
#include "tc/scene/scene_file.h"
#ifdef TC_HAVE_IO
#include "tc/io/channel_names.h"
#endif

namespace fs = std::filesystem;

TEST_CASE("Example scenes load without warnings and render", "[examples][scene]") {
    const fs::path dir = fs::path(TC_TEST_DATA_DIR) / ".." / ".." / "examples" / "scenes";
    REQUIRE(fs::is_directory(dir));
    int scenes = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".tcs") continue;
        ++scenes;
        INFO(entry.path().filename().string());
        tc::graph::Graph g;
        const auto r = tc::scene::loadFile(entry.path().string(), g);
        REQUIRE(r.ok);
        std::string warnings;
        for (const auto& w : r.warnings) warnings += w + "\n";
        CHECK(warnings.empty());
        CHECK(g.format() == tc::core::Box2i{0, 0, 1920, 1080});
        tc::graph::Node* viewed = g.find(r.ui.viewed);
        REQUIRE(viewed);
        bool footage = false;
        for (const tc::graph::Node* n : g.nodes())
            if (n->typeName() == "Read") footage = true;
#ifdef TC_HAVE_IO
        if (footage) {
            const std::string first = tc::io::resolveFramePath("$TC_FOOTAGE/tears_of_steel/07_1b/07_1b_#####.exr", r.ui.frame);
            if (!fs::exists(first)) continue;  // the frames aren't on this machine
        }
#else
        if (footage) continue;
#endif
        tc::render::TileCache cache(256ull << 20);
        tc::render::Evaluator ev(cache);
        const tc::graph::RenderContext ctx{std::min(r.ui.frame, double(r.ui.first) + 4.0)};
        const tc::core::Box2i box{900, 480, 964, 544};
        const auto img = ev.readRegion(viewed, ctx, box);
        CHECK(img.channelCount() >= 3);
        bool finite = true;
        for (int c = 0; c < img.channelCount(); ++c)
            for (int y = box.y1; y < box.y2; ++y)
                for (int x = box.x1; x < box.x2; ++x) finite = finite && std::isfinite(img.at(c, x, y));
        CHECK(finite);
    }
    CHECK(scenes == 6);
}
