#include <catch2/catch_test_macros.hpp>

#include <QCheckBox>
#include <QComboBox>
#include <QLineEdit>
#include <QSpinBox>

#include <filesystem>
#include <random>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/nodes/expression.h"

#ifdef TC_HAVE_IO
#include "tc/io/channel_names.h"
#include "tc/io/read.h"
#include "tc/io/write.h"

namespace fs = std::filesystem;

TEST_CASE("Write node in the app: panel edits its settings, Render writes its frames", "[app][write]") {
    const fs::path dir = fs::temp_directory_path() / ("tc_app_write_" + std::to_string(std::random_device{}()));
    fs::create_directories(dir);
    const std::string pattern = (dir / "comp.####.exr").string();

    tc::app::MainWindow window;
    REQUIRE(tc::app::NodeGraphScene::nodeTypes().contains("Write"));
    auto* gen = static_cast<tc::nodes::Expression*>(window.scene()->createNode("Expression", QPointF(400, 0)));
    gen->setFormat(tc::core::Box2i{0, 0, 40, 20});
    REQUIRE(gen->setSource("out = vec4(float(frame) * 0.25, 0.0, 0.0, 1.0);").empty());
    auto* w = dynamic_cast<tc::io::Write*>(window.scene()->createNode("Write", QPointF(400, 140)));
    REQUIRE(w);
    tc::app::NodeItem* item = window.scene()->itemFor(w);
    CHECK(item->status() == "(no file)");
    CHECK(item->inputCount() == 1);

    // Nothing connected, no path: Render says why.
    QString error;
    CHECK_FALSE(window.renderWrites({w}, true, &error));
    CHECK(error.contains("no file path"));

    window.scene()->clearSelection();
    item->setSelected(true);
    tc::app::PropertiesPanel* panel = window.properties()->open(w);
    REQUIRE(panel->node() == w);
    panel->writePathField()->setText(QString::fromStdString(pattern));
    Q_EMIT panel->writePathField()->editingFinished();
    CHECK(w->path() == pattern);
    panel->lastFrameBox()->setValue(3);
    panel->firstFrameBox()->setValue(2);
    CHECK(w->firstFrame() == 2);
    CHECK(w->lastFrame() == 3);
    panel->firstFrameBox()->setValue(5);  // past the last frame: the last follows
    CHECK(w->firstFrame() == 5);
    CHECK(w->lastFrame() == 5);
    CHECK(panel->lastFrameBox()->value() == 5);
    panel->firstFrameBox()->setValue(2);
    panel->lastFrameBox()->setValue(3);
    panel->channelsField()->setText("rgba.red, rgba.alpha");
    Q_EMIT panel->channelsField()->editingFinished();
    CHECK(w->channels() == std::vector<std::string>{"rgba.red", "rgba.alpha"});
    panel->halfBox()->setChecked(true);
    CHECK(w->half());
    panel->compressionBox()->setCurrentText("piz");
    CHECK(w->compression() == "piz");
    auto* premult = panel->findChild<QCheckBox*>("writePremultiplied");
    REQUIRE(premult);
    premult->setChecked(true);
    CHECK(w->premultiplied());
    premult->setChecked(false);
    CHECK_FALSE(w->premultiplied());
    CHECK(item->status() == "comp.####.exr · 2-3");

    CHECK_FALSE(window.renderWrites({w}, true, &error));
    CHECK(error.contains("nothing connected"));
    REQUIRE(window.graph().connect(*w, 0, gen));
    REQUIRE(window.renderWrites({w}, true, &error));
    CHECK(error.isEmpty());
    CHECK_FALSE(fs::exists(tc::io::resolveFramePath(pattern, 1)));
    tc::io::Read back(pattern);
    for (int f = 2; f <= 3; ++f) {
        const auto h = back.header(f);
        REQUIRE(h->error.empty());
        CHECK(h->format == tc::core::Box2i{0, 0, 40, 20});
        CHECK(h->channels == tc::image::ChannelSet{"rgba.red", "rgba.alpha"});
    }

    // Settings changed elsewhere (a script, a loaded scene) show in the panel.
    w->setFrameRange(10, 12);
    CHECK(panel->firstFrameBox()->value() == 10);
    CHECK(panel->lastFrameBox()->value() == 12);
    w->setPremultiplied(true);
    CHECK(premult->isChecked());

    // Removing the Write closes its panel.
    window.graph().remove(*w);
    CHECK(window.properties()->panelFor(w) == nullptr);
    fs::remove_all(dir);
}
#endif
