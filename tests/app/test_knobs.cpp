#include <catch2/catch_test_macros.hpp>

#include <QComboBox>
#include <QCheckBox>
#include <QCoreApplication>
#include <QLabel>
#include <QLineEdit>
#include <QToolButton>
#include <QImage>
#include <QFile>
#include <QTemporaryDir>

#include <cmath>

#include "settle.h"
#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/color/color.h"
#include "tc/expr/camera.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"

using tc::app::KnobsWidget;

namespace {

struct Changes final : tc::graph::GraphListener {
    int changed = 0;
    void nodeChanged(tc::graph::Node&) override { ++changed; }
};

}  // namespace

TEST_CASE("Knobs: a row per param; edits set constants and notify", "[app][knobs]") {
    tc::graph::Graph g;
    Changes ch;
    g.addListener(&ch);
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param float gain = 1.5 [0, 4] \"Gain\";\nparam vec3 tint = vec3(1.0, 0.5, 0.25);\n"
                        "param int n = 3;\nparam bool flip;\nparam mat3 m;\nparam float t[4];\nout = vec4(gain);")
                .empty());
    KnobsWidget k;
    k.setNode(&e);
    CHECK(k.rowCount() == 6);
    CHECK(k.shown("gain", 0) == 1.5);
    CHECK(k.shown("tint", 1) == 0.5);
    CHECK(k.shown("n", 0) == 3.0);
    CHECK(k.shown("flip", 0) == 0.0);
    CHECK(std::isnan(k.shown("t", 0)));  // arrays: no fields
    CHECK(k.state("gain") == "constant");

    const int before = ch.changed;
    REQUIRE(k.edit("gain", 0, 2.25));
    CHECK(e.knob("gain")->value(1.0) == 2.25);
    CHECK(e.knob("gain")->value(500.0) == 2.25);  // a constant: every frame
    CHECK(ch.changed == before + 1);
    REQUIRE(k.edit("tint", 2, 0.75));
    CHECK(e.knob("tint")->value(1.0, 2) == 0.75);
    CHECK(k.edit("m", 4, 2.0));
    CHECK(e.knob("m")->value(1.0, 4) == 2.0);
    CHECK_FALSE(k.edit("nope", 0, 1.0));
    g.removeListener(&ch);
}

TEST_CASE("Knobs: keys, auto-key at the current frame, tints follow the frame", "[app][knobs]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param float gain = 1.0;\nout = vec4(gain);").empty());
    KnobsWidget k;
    k.setNode(&e);
    k.setFrame(1);
    REQUIRE(k.toggleKey("gain"));  // key at 1 with the current value
    CHECK(k.state("gain") == "key");
    k.setFrame(10);
    CHECK(k.state("gain") == "animated");
    REQUIRE(k.edit("gain", 0, 3.0));  // animated: a new key at 10
    CHECK(k.state("gain") == "key");
    CHECK(e.knob("gain")->value(10.0) == 3.0);
    CHECK(e.knob("gain")->value(1.0) == 1.0);
    k.setFrame(5.5);
    CHECK(k.shown("gain", 0) > 1.0);
    CHECK(k.shown("gain", 0) < 3.0);
    k.setFrame(10);
    REQUIRE(k.toggleKey("gain"));  // on a key: delete it
    CHECK(e.knob("gain")->curve(0).keys().size() == 1);
    CHECK(e.knob("gain")->value(10.0) == 1.0);
}

TEST_CASE("Knobs: recompiles rebuild rows safely, and set values stay", "[app][knobs]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    tc::app::PropertiesPanel panel(g);
    REQUIRE(e.setSource("param float a = 1.0;\nparam float b = 2.0;\nout = vec4(a + b);").empty());
    panel.showNode(&e);
    KnobsWidget* k = panel.knobs();
    REQUIRE(k->rowCount() == 2);
    REQUIRE(k->edit("a", 0, 5.0));
    // b is untouched: the recompile replaces its knob by a new one with the new default.
    REQUIRE(e.setSource("param float a = 1.0;\nparam float b = 7.0;\nparam float c;\nout = vec4(a + b + c);").empty());
    panel.nodeUpdated(&e);  // as the scene would
    REQUIRE(k->rowCount() == 3);
    CHECK(k->shown("a", 0) == 5.0);
    CHECK(k->shown("b", 0) == 7.0);
    REQUIRE(k->edit("b", 0, 8.0));  // a row bound to the replaced knob would be a use-after-free (ASan)
    CHECK(e.knob("b")->value(1.0) == 8.0);
}

TEST_CASE("Knobs in the window: an edit re-renders the viewer", "[app][knobs][viewer]") {
    tc::app::MainWindow window;
    window.resize(1200, 800);
    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(400, 0));
    auto* e = static_cast<tc::nodes::Expression*>(n);
    e->setSource("param float gain = 0.0 [0, 1];\nout = vec4(gain, 0.0, 0.0, 1.0);");
    window.scene()->clearSelection();
    window.scene()->itemFor(n)->setSelected(true);
    window.viewSelected();
    tc::app::ViewerWidget* v = window.viewer()->viewer();
    REQUIRE(v->node() == n);
    settle(*v);
    CHECK(qRed(v->image().pixel(5, 5)) == 0);
    REQUIRE(window.properties()->open(n)->knobs()->edit("gain", 0, 1.0));
    settle(*v);
    CHECK(qRed(v->image().pixel(5, 5)) == 255);
}

TEST_CASE("Knobs: removing the node shown empties the rows (no dangling knobs)", "[app][knobs]") {
    tc::app::MainWindow window;
    tc::graph::Node* n = window.scene()->createNode("Expression", QPointF(400, 0));
    static_cast<tc::nodes::Expression*>(n)->setSource("param float gain = 1.0;\nout = vec4(gain);");
    REQUIRE(window.properties()->open(n)->knobs()->rowCount() == 1);
    window.graph().remove(*n);
    CHECK(window.properties()->panelFor(n) == nullptr);  // its panel closed with it
    window.properties()->setFrame(7);  // the other panels read their rows: no dangling knobs (ASan)
}

TEST_CASE("Expression clamp checkboxes follow the node and set it", "[app][knobs]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    auto& f = g.create<tc::nodes::Expression>();
    f.setClampBlack(true);
    f.setClampAlpha(false);
    tc::app::PropertiesPanel panel(g);
    panel.showNode(&e);
    CHECK_FALSE(panel.clampBlackBox()->isChecked());
    CHECK_FALSE(panel.clampWhiteBox()->isChecked());
    CHECK(panel.clampAlphaBox()->isChecked());  // on by default
    panel.clampWhiteBox()->setChecked(true);
    panel.clampAlphaBox()->setChecked(false);
    CHECK(e.clampWhite());
    CHECK_FALSE(e.clampAlpha());
    CHECK_FALSE(e.clampBlack());
    // Showing another node shows its settings and doesn't write them into the first.
    panel.showNode(&f);
    CHECK(panel.clampBlackBox()->isChecked());
    CHECK_FALSE(panel.clampWhiteBox()->isChecked());
    CHECK_FALSE(panel.clampAlphaBox()->isChecked());
    CHECK(e.clampWhite());
    CHECK_FALSE(f.clampWhite());
}

TEST_CASE("Knobs: a camera param gets translate, rotate, order, focal and haperture", "[app][knobs][camera]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param camera cam \"Shot camera\";\nout = vec4(float(cam.position.x));").empty());
    KnobsWidget k;
    k.setNode(&e);
    REQUIRE(k.rowCount() == 1);
    // Defaults: Nuke's camera.
    CHECK(k.shown("cam", tc::expr::kCamFocal) == 50.0);
    CHECK(k.shown("cam", tc::expr::kCamHaperture) == 24.576);
    CHECK(k.shown("cam", tc::expr::kCamOrder) == double(tc::expr::RotOrder::ZXY));
    REQUIRE(k.edit("cam", tc::expr::kCamTx, 12.5));
    CHECK(e.knob("cam")->value(1, tc::expr::kCamTx) == 12.5);
    REQUIRE(k.edit("cam", tc::expr::kCamOrder, double(tc::expr::RotOrder::XZY)));
    CHECK(e.knob("cam")->value(1, tc::expr::kCamOrder) == 1.0);
    CHECK(k.shown("cam", tc::expr::kCamOrder) == 1.0);
    // Keys on the whole camera, as on any knob.
    REQUIRE(k.toggleKey("cam"));
    CHECK(k.state("cam") == "key");
    CHECK(e.knob("cam")->animated(tc::expr::kCamRy));
}

TEST_CASE("Knobs: a choice param is a menu of its options; the value is the index", "[app][knobs]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param choice mode {\"Min\", \"Max\", \"Average\"} = \"Average\" \"Radius fit\";\nout = vec4(float(mode));").empty());
    KnobsWidget k;
    k.setNode(&e);
    REQUIRE(k.rowCount() == 1);
    const auto menus = k.findChildren<QComboBox*>();
    REQUIRE(menus.size() == 1);
    CHECK(menus[0]->count() == 3);
    CHECK(menus[0]->itemText(1) == "Max");
    CHECK(menus[0]->currentText() == "Average");
    CHECK(k.shown("mode", 0) == 2.0);
    Q_EMIT menus[0]->activated(0);  // the user picks "Min"
    CHECK(e.knob("mode")->value(1.0, 0) == 0.0);
    REQUIRE(k.edit("mode", 0, 1.0));
    CHECK(menus[0]->currentText() == "Max");
    CHECK(e.knob("mode")->value(1.0, 0) == 1.0);
}

TEST_CASE("Knobs: a colorspace param is a menu of the config's colorspaces", "[app][knobs][color]") {
    // The app tests run with the built-in sRGB config (main.cpp): colorspaces linear and sRGB.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 8, 8});
    REQUIRE(e.setSource("param colorspace src = \"sRGB\" \"Source\";\nout.rgb = color_transform(vec3(0.5), src, \"linear\");").empty());
    tc::app::KnobsWidget k;
    k.setNode(&e);
    REQUIRE(k.rowCount() == 1);
    CHECK(k.shownText("src") == "sRGB");
    REQUIRE(k.editText("src", "linear"));
    CHECK(e.knob("src")->text() == "linear");
    REQUIRE(k.editText("src", ""));  // the default entry
    CHECK(e.knob("src")->text().empty());
    CHECK_FALSE(k.editText("src", "ACEScg"));  // not in this config
    // A name from elsewhere stays visible.
    e.setParamText("src", "ACEScg");
    k.refresh();
    CHECK(k.shownText("src") == "ACEScg");
}

TEST_CASE("Knobs: a colorspace param linked to another shows its value; choosing one replaces the link", "[app][knobs][color]") {
    tc::graph::Graph g;
    auto& a = g.create<tc::nodes::Expression>();
    auto& b = g.create<tc::nodes::Expression>();
    g.rename(b, "other");
    for (auto* e : {&a, &b}) {
        e->setFormat(tc::core::Box2i{0, 0, 8, 8});
        REQUIRE(e->setSource("param colorspace src = \"sRGB\";\nout.rgb = color_transform(vec3(0.5), src, \"linear\");").empty());
    }
    b.setParamText("src", "linear");
    tc::app::KnobsWidget k;
    k.setNode(&a);
    CHECK(k.shownText("src") == "sRGB");
    CHECK(k.setExpression("src", -1, "other.src") == "");
    CHECK(k.shownText("src") == "linear");
    CHECK(k.setExpression("src", -1, "other.nope") == "'other' has no param 'nope'");
    REQUIRE(k.editText("src", "sRGB"));  // a value chosen: the link goes
    CHECK(a.knob("src")->textLink().empty());
    CHECK(a.knob("src")->text() == "sRGB");
}

TEST_CASE("Knobs: a display param is a display menu and a view menu", "[app][knobs][color]") {
    // The built-in sRGB config (main.cpp): display sRGB with the view Standard.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 8, 8});
    REQUIRE(e.setSource("param display dv;\nout.rgb = color_display(vec3(0.5), dv, forward);").empty());
    tc::app::KnobsWidget k;
    k.setNode(&e);
    REQUIRE(k.rowCount() == 1);
    auto* display = k.findChild<QComboBox*>("display");
    auto* view = k.findChild<QComboBox*>("view");
    REQUIRE(display);
    REQUIRE(view);
    CHECK(display->currentText() == "sRGB");  // the config's defaults while the knob is empty
    CHECK(view->currentText() == "Standard");
    view->setCurrentIndex(-1);
    view->setCurrentIndex(0);
    CHECK(e.knob("dv")->text() == "sRGB\nStandard");
    e.setParamText("dv", "");
    k.refresh();
    CHECK(view->currentText() == "Standard");
}

TEST_CASE("Knobs: knob expressions from a field's menu, tinted purple, showing the value", "[app][knobs]") {
    tc::graph::Graph g;
    auto& a = g.create<tc::nodes::Expression>();
    auto& b = g.create<tc::nodes::Expression>();
    g.rename(b, "other");
    for (auto* e : {&a, &b}) {
        e->setFormat(tc::core::Box2i{0, 0, 8, 8});
        REQUIRE(e->setSource("param float gain = 1.0;\nparam vec2 size = vec2(2.0, 3.0);\nout = vec4(gain);").empty());
    }
    b.setParam("gain", {4.0});
    tc::app::KnobsWidget k;
    k.setNode(&a);
    k.setFrame(10.0);
    CHECK(k.setExpression("gain", 0, "other.gain * 2 + frame") == "");
    CHECK(k.shown("gain", 0) == 18.0);
    CHECK(k.setExpression("size", 1, "other.size") == "");
    CHECK(k.shown("size", 1) == 3.0);
    CHECK(k.shown("size", 0) == 2.0);
    CHECK(k.setExpression("gain", 0, "nope.gain") == "no node 'nope'");
    CHECK(a.knob("gain")->expression(0) == "other.gain * 2 + frame");
    CHECK(k.setExpression("gain", 0, "") == "");
    CHECK(k.shown("gain", 0) == 1.0);
}

TEST_CASE("Knobs: the expression dialog completes functions and the graph's params", "[app][knobs]") {
    tc::graph::Graph g;
    auto& a = g.create<tc::nodes::Expression>();
    auto& b = g.create<tc::nodes::Expression>();
    g.rename(b, "other");
    REQUIRE(a.setSource("param float gain = 1.0;\nout = vec4(gain);").empty());
    REQUIRE(b.setSource("param vec2 size = vec2(2.0, 3.0);\nparam vec3 tint = vec3(1.0);\nparam colorspace cs;\nout = vec4(size, 0.0, 1.0);").empty());
    tc::app::KnobsWidget k;
    k.setNode(&a);
    const QStringList words = k.expressionCompletions();
    for (const char* w : {"sin", "atan2", "pi", "frame", "other.size", "other.size.x", "other.size.y", "other.tint.z"})
        CHECK(words.contains(w));
    CHECK(words.contains(QString::fromStdString(a.name() + ".gain")));
    CHECK_FALSE(words.contains("other.size.z"));  // two components
    CHECK_FALSE(words.contains("other.tint.w"));
    CHECK_FALSE(words.contains("other.cs"));      // text knobs aren't numbers
}

TEST_CASE("Knobs: a path imports an SVG file's shapes, y flipped by the viewBox, through their transforms", "[app][knobs][path]") {
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    e.setFormat(tc::core::Box2i{0, 0, 100, 100});
    REQUIRE(e.setSource("param path p;\nout = vec4(fill(p));").empty());
    tc::app::KnobsWidget k;
    k.setNode(&e);
    QTemporaryDir dir;
    const QString file = dir.filePath("shapes.svg");
    {
        QFile f(file);
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(R"svg(<?xml version="1.0"?>
<svg xmlns="http://www.w3.org/2000/svg" width="200px" height="200px" viewBox="0 0 100 50">
  <rect x="10" y="5" width="20" height="10"/>
  <path d="M 0 0 L 10 0 L 10 10 Z M 50 10 L 60 10"/>
  <circle cx="70" cy="20" r="5"/>
  <polyline points="1,2 3,4 5,6"/>
  <g transform="translate(5 5)"><path d="M 1 1 L 3 1" transform="scale(2)"/></g>
  <path d="M 0 0 L 1 0" transform="rotate(90) translate(10)"/>
  <path d="M 0 0 L 1 0" transform="perspective(3)"/>
</svg>)svg");
    }
    QString note;
    REQUIRE(k.importSvg("p", file, &note) == "");
    CHECK(note.contains("1 shape under a transform that couldn't be read skipped"));
    const tc::graph::Knob& kn = *e.knob("p");
    // rect (4 points), triangle (3, closed), open line (2), circle (4), polyline (3), the two
    // transformed lines (2 each).
    const std::vector<tc::graph::PathShape> want{{4, true}, {3, true}, {2, false}, {4, true}, {3, false}, {2, false}, {2, false}};
    CHECK(kn.shapes() == want);
    std::vector<double> v(std::size_t(kn.components()));
    kn.values(1.0, v);
    auto pt = [&](int i) { return std::pair{v[std::size_t(i) * 8], v[std::size_t(i) * 8 + 1]}; };
    auto near = [&](int i, double x, double y) { return std::abs(pt(i).first - x) < 1e-9 && std::abs(pt(i).second - y) < 1e-9; };
    // The rect's top-left corner (10, 5) -> y = 50 - 5 = 45 (viewBox height 50, not the 200px
    // height), then counter-clockwise: down to (10, 35).
    CHECK(pt(0) == std::pair{10.0, 45.0});
    CHECK(pt(1) == std::pair{10.0, 35.0});
    // The path's first point (0, 0) flips to (0, 50); the open line starts at (50, 40).
    CHECK(pt(4) == std::pair{0.0, 50.0});
    CHECK(pt(7) == std::pair{50.0, 40.0});
    // The circle (70, 20) r 5: its rightmost point (75, 30), counter-clockwise (out handle up, in down).
    CHECK(near(9, 75.0, 30.0));
    CHECK(v[9 * 8 + 4] == 0.0);
    CHECK(v[9 * 8 + 5] > 0.0);
    CHECK(v[9 * 8 + 3] < 0.0);
    CHECK(near(10, 70.0, 35.0));  // then the top
    // The polyline's first point (1, 2) -> (1, 48).
    CHECK(pt(13) == std::pair{1.0, 48.0});
    // Group translate(5 5) after the path's scale(2): (1, 1) -> (7, 7) -> y 43; (3, 1) -> (11, 7).
    CHECK(near(16, 7.0, 43.0));
    CHECK(near(17, 11.0, 43.0));
    // rotate(90) after translate(10): (0, 0) -> (10, 0) -> (0, 10) -> y 40; (1, 0) -> (0, 11) -> y 39.
    CHECK(near(18, 0.0, 40.0));
    CHECK(near(19, 0.0, 39.0));
    // Errors: not a path param, a missing file, bad path data.
    CHECK(k.importSvg("nope", file) != "");
    CHECK(k.importSvg("p", dir.filePath("missing.svg")).startsWith("can't read"));
    {
        QFile f(dir.filePath("bad.svg"));
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(R"(<svg xmlns="http://www.w3.org/2000/svg"><path d="M 0 0 X 3"/></svg>)");
    }
    CHECK(k.importSvg("p", dir.filePath("bad.svg")).startsWith("a path's data"));
    CHECK(kn.shapes() == want);  // unchanged by the failed import
}

TEST_CASE("Knobs: hidden params, tooltips, and colour swatches with a display-referred picker", "[app][knobs][color]") {
    // The app tests run with the built-in config: display values are the sRGB curve.
    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("param vec3 tint = vec3(0.18, 1.0, 0.0) \"Tint\" color tooltip \"Multiplies the plate\";\n"
                        "param vec4 bg = vec4(0.5, 0.5, 0.5, 0.25) color;\nparam int seed = 3 hidden;\nparam float gain = 1.0;\n"
                        "out = vec4(tint * gain, float(seed)) + bg;")
                .empty());
    KnobsWidget k;
    k.setNode(&e);
    CHECK(k.rowCount() == 3);  // seed is hidden
    auto* show = k.findChild<QToolButton*>("showHidden");
    REQUIRE(show);
    CHECK(show->isVisibleTo(&k));
    CHECK(show->text() == "Show 1 hidden");
    show->click();
    CHECK(k.rowCount() == 4);
    CHECK(k.showHidden());
    CHECK(k.shown("seed", 0) == 3.0);
    k.setShowHidden(false);
    CHECK(k.rowCount() == 3);
    // The tooltip on the label.
    bool found = false;
    for (QLabel* l : k.findChildren<QLabel*>())
        if (l->text() == "Tint") found = l->toolTip().startsWith("Multiplies the plate");
    CHECK(found);
    // Swatches: the value through the display transform (sRGB here).
    const QColor sw = k.swatchColor("tint");
    REQUIRE(sw.isValid());
    CHECK(std::abs(sw.redF() - tc::color::linearToSrgb(0.18)) < 1.0 / 255.0);
    CHECK(sw.green() == 255);
    CHECK(sw.blue() == 0);
    CHECK(k.findChildren<QToolButton*>("swatch").size() == 2);
    CHECK_FALSE(k.swatchColor("gain").isValid());
    // Picking in display values sets linear values; alpha stays.
    REQUIRE(k.setColorFromDisplay("bg", QColor::fromRgbF(0.5, 1.0, 0.0)));
    CHECK(std::abs(e.knob("bg")->value(1.0, 0) - tc::color::srgbToLinear(0.5)) < 1e-5);  // in float
    CHECK(std::abs(e.knob("bg")->value(1.0, 1) - 1.0) < 1e-6);
    CHECK(e.knob("bg")->value(1.0, 3) == 0.25);
    CHECK(std::abs(k.swatchColor("bg").redF() - 0.5) < 1.0 / 255.0);
    CHECK_FALSE(k.setColorFromDisplay("gain", QColor(Qt::red)));
}

TEST_CASE("Knobs: a channel param's menu lists its input's channels", "[app][knobs][channelparam]") {
    tc::graph::Graph g;
    auto& plate = g.create<tc::nodes::Expression>();
    plate.setFormat(tc::core::Box2i{0, 0, 8, 8});
    REQUIRE(plate.setSource("out = vec4(1.0); out.depth.Z = 2.0;").empty());
    auto& mask = g.create<tc::nodes::Expression>();
    mask.setFormat(tc::core::Box2i{0, 0, 8, 8});
    REQUIRE(mask.setSource("out = vec4(0.5); out.matte.m = 1.0;").empty());
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE(e.setSource("input src;\noptional input m;\nparam channel ch from m \"Mask channel\";\nout.r = m(x, y).ch;").empty());
    g.connect(e, 0, &plate);
    g.connect(e, 1, &mask);
    KnobsWidget k;
    k.setNode(&e);
    QComboBox* box = k.findChild<QComboBox*>("channel");
    REQUIRE(box);
    CHECK(box->isEditable());
    QStringList items;
    for (int i = 0; i < box->count(); ++i) items << box->itemData(i).toString();
    CHECK(items.contains("matte.m"));        // the `from` input's channels
    CHECK_FALSE(items.contains("depth.Z"));  // not the first input's
    CHECK(box->itemText(0) == "default (rgba.alpha)");
    // Choosing one sets the knob.
    const int i = box->findData("matte.m");
    REQUIRE(i >= 0);
    box->setCurrentIndex(i);
    Q_EMIT box->activated(i);
    CHECK(e.channelOf("ch") == "matte.m");
    // Typing a name the input doesn't have.
    box->lineEdit()->setText("motion.u");
    Q_EMIT box->lineEdit()->editingFinished();
    CHECK(e.channelOf("ch") == "motion.u");
    k.refresh();
    CHECK(box->currentText().contains("motion.u"));
}
