// The scene settings panel (2026-12-15): the scene format generators follow, the frame range and
// fps kept in step with the timeline, S and the Edit menu, undo, scene files, a node's own format.
#include <catch2/catch_test_macros.hpp>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QKeyEvent>
#include <QSpinBox>
#include <QTemporaryDir>

#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/scene_settings.h"
#include "tc/app/timeline.h"
#include "tc/nodes/expression.h"
#include "tc/scene/history.h"

using tc::core::Box2i;

namespace {
void press(QWidget* w, int key, Qt::KeyboardModifiers mods = Qt::NoModifier) {
    QKeyEvent e(QEvent::KeyPress, key, mods);
    QApplication::sendEvent(w, &e);
}
}  // namespace

TEST_CASE("Scene settings: S opens them; the format drives generators, one undo step per edit", "[scenesettings]") {
    tc::app::MainWindow w;
    w.resize(1400, 900);
    w.show();
    CHECK(w.graph().format() == Box2i{0, 0, 1920, 1080});
    auto* gen = dynamic_cast<tc::nodes::Expression*>(w.scene()->createNode("Expression", {}));
    REQUIRE(gen);
    REQUIRE_FALSE(gen->setSource("out = vec4(1.0);").hasErrors());
    CHECK(gen->format().empty());  // new nodes follow the scene
    w.history().commit();
    const tc::graph::RenderContext ctx{1.0};
    CHECK(gen->getRegionOfDefinition(ctx) == Box2i{0, 0, 1920, 1080});

    w.view()->setFocus();
    press(w.view(), Qt::Key_S);
    tc::app::SceneSettings* s = w.properties()->sceneSettings();
    REQUIRE(s);
    CHECK(s->presetBox()->currentText() == "HD 1920x1080");
    CHECK(s->widthBox()->value() == 1920);
    // A preset: one step, generators follow.
    const int uhd = s->presetBox()->findText("UHD 3840x2160");
    REQUIRE(uhd >= 0);
    s->presetBox()->setCurrentIndex(uhd);
    Q_EMIT s->presetBox()->activated(uhd);
    w.history().commit();
    CHECK(w.graph().format() == Box2i{0, 0, 3840, 2160});
    CHECK(gen->getRegionOfDefinition(ctx) == Box2i{0, 0, 3840, 2160});
    CHECK(w.history().undoLabel() == "Scene format");
    CHECK(s->widthBox()->value() == 3840);
    // A size: "Custom".
    s->heightBox()->setValue(1600);
    w.history().commit();
    CHECK(w.graph().format() == Box2i{0, 0, 3840, 1600});
    CHECK(s->presetBox()->currentText() == "Custom");
    // Undo puts the fields back too.
    REQUIRE(w.history().undo());
    CHECK(w.graph().format() == Box2i{0, 0, 3840, 2160});
    CHECK(s->heightBox()->value() == 2160);
    CHECK(s->presetBox()->currentText() == "UHD 3840x2160");
    // The Edit menu opens the same panel; closing it and reopening makes a new one.
    QAction* action = w.findChild<QAction*>("sceneSettings");
    REQUIRE(action);
    action->trigger();
    CHECK(w.properties()->sceneSettings() == s);
    w.properties()->closeScene();
    CHECK_FALSE(w.properties()->sceneSettings());
    action->trigger();
    CHECK(w.properties()->sceneSettings());
}

TEST_CASE("Scene settings: range and fps follow the timeline both ways", "[scenesettings]") {
    tc::app::MainWindow w;
    w.show();
    tc::app::SceneSettings* s = w.openSceneSettings();
    REQUIRE(s);
    CHECK(s->firstBox()->value() == w.timeline()->first());
    CHECK(s->lastBox()->value() == w.timeline()->last());
    s->firstBox()->setValue(1001);
    s->lastBox()->setValue(1048);
    CHECK(w.timeline()->first() == 1001);
    CHECK(w.timeline()->last() == 1048);
    s->fpsBox()->setValue(25.0);
    CHECK(w.timeline()->fps() == 25.0);
    w.timeline()->setRange(10, 20);
    w.timeline()->setFps(30.0);
    CHECK(s->firstBox()->value() == 10);
    CHECK(s->lastBox()->value() == 20);
    CHECK(s->fpsBox()->value() == 30.0);
    CHECK(w.history().undoCount() == 0);  // not undo steps
}

TEST_CASE("Scene settings: scene files keep the format; a node's own format overrides it", "[scenesettings]") {
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).filePath("s.tcs");
    std::string name;
    {
        tc::app::MainWindow w;
        auto* gen = dynamic_cast<tc::nodes::Expression*>(w.scene()->createNode("Expression", {}));
        REQUIRE(gen);
        REQUIRE_FALSE(gen->setSource("out = vec4(1.0);").hasErrors());
        name = gen->name();
        w.graph().setFormat(Box2i{0, 0, 2048, 1080});
        // The panel's Own format: on starts from the format followed now; then its own size.
        auto* panel = w.properties()->open(gen);
        REQUIRE(panel);
        auto* own = panel->findChild<QCheckBox*>("ownFormat");
        auto* width = panel->findChild<QSpinBox*>("formatWidth");
        REQUIRE(own);
        REQUIRE(width);
        CHECK_FALSE(own->isChecked());
        CHECK(width->value() == 2048);
        CHECK_FALSE(width->isEnabled());
        own->setChecked(true);
        CHECK(gen->format() == Box2i{0, 0, 2048, 1080});
        width->setValue(500);
        CHECK(gen->format() == Box2i{0, 0, 500, 1080});
        w.graph().setFormat(Box2i{0, 0, 100, 100});
        CHECK(gen->getRegionOfDefinition(tc::graph::RenderContext{1.0}) == Box2i{0, 0, 500, 1080});
        own->setChecked(false);
        CHECK(gen->format().empty());
        CHECK(width->value() == 100);  // shows the scene's again
        own->setChecked(true);
        width->setValue(640);
        REQUIRE(w.saveFile(path, true));
    }
    tc::app::MainWindow w2;
    REQUIRE(w2.openFile(path, true));
    CHECK(w2.graph().format() == Box2i{0, 0, 100, 100});
    auto* gen = dynamic_cast<tc::nodes::Expression*>(w2.graph().find(name));
    REQUIRE(gen);
    CHECK(gen->format() == Box2i{0, 0, 640, 100});
}

#if defined(TC_HAS_COLOR)
#include <QLabel>
#include <QLineEdit>
#include <fstream>

#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/color/color.h"

TEST_CASE("Scene settings: the scene's OCIO config becomes the app's, saved with the scene", "[scenesettings][sceneocio]") {
    if (tc::color::Config::builtinConfigs().empty()) SKIP("OpenColorIO without built-in configs");
    const auto start = tc::color::Config::current();  // the tests' main: the built-in sRGB config
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).filePath("shot/s.tcs");
    QDir(dir.path()).mkpath("shot");
    {
        tc::app::MainWindow w;
        w.show();
        tc::app::SceneSettings* s = w.openSceneSettings();
        REQUIRE(s);
        CHECK(s->ocioBox()->currentIndex() == 0);  // Default
        CHECK(s->ocioStatusLabel()->text().startsWith("Using " + QString::fromStdString(start->source())));
        // A built-in config from the menu: one undo step, the app uses it, the viewer's menus follow.
        const int def = s->ocioBox()->findData(QString("ocio://default"));
        REQUIRE(def > 0);
        s->ocioBox()->setCurrentIndex(def);
        Q_EMIT s->ocioBox()->activated(def);
        w.history().commit();
        CHECK(w.graph().ocio() == "ocio://default");
        CHECK(w.history().undoLabel() == "OCIO config");
        CHECK(tc::color::Config::current()->source() == "ocio://default");
        CHECK(s->ocioPathField()->text() == "ocio://default");
        auto* display = w.findChild<tc::app::ViewerPanel*>()->findChild<QComboBox*>("display");
        REQUIRE(display);
        CHECK(display->findText(QString::fromStdString(tc::color::Config::current()->defaultDisplay())) >= 0);
        CHECK(w.findChild<tc::app::ViewerPanel*>()->viewer()->display() == display->currentText());
        // A file that isn't there: the default config, an error in red; the setting stays.
        s->ocioPathField()->setText("../config/missing.ocio");
        Q_EMIT s->ocioPathField()->editingFinished();
        CHECK(w.graph().ocio() == "../config/missing.ocio");
        CHECK(tc::color::Config::current() == start);
        CHECK(s->ocioStatusLabel()->text().contains("can't load the scene's OCIO config ../config/missing.ocio"));
        // Undo goes back to the built-in config.
        w.history().commit();
        REQUIRE(w.history().undo());
        CHECK(w.graph().ocio() == "ocio://default");
        CHECK(tc::color::Config::current()->source() == "ocio://default");
        REQUIRE(w.saveFile(path, true));
    }
    tc::color::Config::setCurrent(start);  // a new window takes the config it starts with as its default
    // A relative config next to the scene: the scene opens with it.
    {
        std::ofstream out((QDir(dir.path()).filePath("config.ocio")).toStdString());
        out << "ocio_profile_version: 2\nroles:\n  default: raw\n  scene_linear: raw\ndisplays:\n  Raw:\n    - !<View> {name: Raw, colorspace: raw}\n"
               "colorspaces:\n  - !<ColorSpace> {name: raw, isdata: true}\n";
    }
    {
        tc::app::MainWindow w2;
        REQUIRE(w2.openFile(path, true));
        CHECK(tc::color::Config::current()->source() == "ocio://default");
        w2.graph().setOcio("../config.ocio");
        CHECK(tc::color::Config::current()->workingSpace() == "raw");
        w2.graph().setOcio("");
        CHECK(tc::color::Config::current() == start);
    }
    tc::color::Config::setCurrent(start);
}
#endif
