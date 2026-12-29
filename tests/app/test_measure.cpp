// Output params in the app: Measured rows, values worked out in the background, errors, the editor.
#include <catch2/catch_test_macros.hpp>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QSpinBox>
#include <QTextBlock>

#include <cmath>
#include <functional>

#include "settle.h"
#include "tc/app/circle_editor.h"
#include "tc/app/knobs_widget.h"
#include "tc/app/main_window.h"
#include "tc/app/measure_runner.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/properties_panel.h"
#include "tc/app/script_editor.h"
#include "tc/app/theme.h"
#include "tc/app/timeline.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/graph/graph.h"
#include "tc/graph/knob.h"
#include "tc/graph/measure.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#if defined(TC_HAVE_IO)
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

using tc::app::KnobsWidget;
using tc::nodes::Script;

namespace {

const QString kDash = QString::fromUtf8("–");

// A generator (x < `edge` is white, 100 rows) and a node that counts it; a clean scene.
struct Window {
    tc::app::MainWindow w;
    Script* plate = nullptr;
    Script* stats = nullptr;
    Window() {
        w.resize(1200, 800);
        w.show();
        const std::vector<tc::graph::Node*> start = w.graph().nodes();
        for (tc::graph::Node* n : start) w.graph().remove(*n);
        plate = add("plate", "param float edge = 50.0; param float gain = 1.0; out = vec4(float(x) < edge ? gain : 0.0);");
        plate->setFormat({0, 0, 200, 100});
        stats = add("stats", "input p;\noutput int whites \"White pixels\" tooltip \"r >= 1\";\noutput vec2 peak;\noutput int secret hidden;\n"
                             "measure { if (in.r >= 1.0) whites++; peak = max(peak, vec2(in.r, 2.5)); secret++; }\nout = in;");
        w.graph().connect(*stats, 0, plate);
        settle(*w.viewer()->viewer());
    }
    Script* add(const char* name, const char* source) {
        auto* s = static_cast<Script*>(w.scene()->createNode("Script", QPointF(0, 0)));
        s->setSource(source);
        REQUIRE(s->ok());
        REQUIRE(w.graph().rename(*s, name));
        return s;
    }
    KnobsWidget* open(Script* s) { return w.properties()->open(s)->knobs(); }
};

// Counts every pixel in "whites", `n` sines each: a measurement long enough to be caught running,
// however fast or slow the machine.
void countSlowly(Script& s, int n) {
    REQUIRE(s.setSource("input p;\noutput int whites;\nmeasure { float v = in.r; for (int i = 0; i < " + std::to_string(n) +
                        "; ++i) v += sin(float(x + i)); if (v > -1e9) whites++; }\nout = in;")
                .empty());
}

bool waitFor(const std::function<bool()>& done, int ms = 10000) {
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return done();
}

}  // namespace

TEST_CASE("Measured rows: one per output, read-only", "[app][measure]") {
    Window t;
    KnobsWidget* k = t.open(t.stats);
    auto* heading = k->findChild<QLabel*>("measuredHeading");
    REQUIRE(heading);
    CHECK(heading->text() == "Measured");
    CHECK(waitFor([&] { return k->shownOutput("whites") == "5000"; }));
    CHECK(k->shownOutput("peak") == "1, 2.5");
    CHECK(k->shownOutput("secret").isEmpty());  // hidden: no row
    const auto fields = k->findChildren<QLineEdit*>("output");
    REQUIRE(fields.size() == 3);  // whites, peak.x, peak.y
    for (QLineEdit* f : fields) CHECK(f->isReadOnly());
    fields[0]->selectAll();
    CHECK(fields[0]->selectedText() == "5000");
    bool label = false;
    for (QLabel* l : k->findChildren<QLabel*>())
        if (l->text() == "White pixels") label = l->toolTip().contains("r >= 1") && l->toolTip().contains("whites");
    CHECK(label);
    KnobsWidget* none = t.open(t.plate);
    CHECK((!none->findChild<QLabel*>("measuredHeading") || none->findChild<QLabel*>("measuredHeading")->isHidden()));
}

TEST_CASE("Measured rows picture", "[.][measure][screenshot]") {
    const QByteArray path = qgetenv("TC_SCREENSHOT_MEASURE");
    if (path.isEmpty()) return;
    tc::app::useDarkTheme(*qApp);
    Window t;
    Script* grade = t.add("grade", "input p; param float gain = 1.0 [0, 10]; out = in * gain;");
    t.w.graph().connect(*grade, 0, t.plate);
    REQUIRE(grade->setParamExpression("gain", 0, "stats.whites / 1000") == "");
    t.open(grade);
    KnobsWidget* k = t.open(t.stats);
    t.w.viewer()->showNode(t.stats);
    REQUIRE(waitFor([&] { return k->shownOutput("whites") == "5000"; }));
    settle(*t.w.viewer()->viewer());
    REQUIRE(t.w.grab().save(QString::fromLocal8Bit(path)));
}

TEST_CASE("Measured rows: a dash while a value isn't known", "[app][measure]") {
    Window t;
    KnobsWidget* k = t.open(t.stats);
    REQUIRE(waitFor([&] { return k->shownOutput("whites") == "5000"; }));
    // Right after an upstream edit: never the old number.
    t.plate->setParam("edge", {20.0});
    CHECK(k->shownOutput("whites") == kDash);
    CHECK(waitFor([&] { return k->shownOutput("whites") == "2000"; }));
    // A frame it was never measured at.
    t.plate->setParamKey("edge", 1, {20.0});
    t.plate->setParamKey("edge", 11, {30.0});
    REQUIRE(waitFor([&] { return k->shownOutput("whites") == "2000"; }));
    t.w.timeline()->setFrame(11);
    CHECK(k->shownOutput("whites") == kDash);
    CHECK(waitFor([&] { return k->shownOutput("whites") == "3000"; }));
}

TEST_CASE("Measured rows: a knob driven by an output", "[app][measure]") {
    Window t;
    Script* grade = t.add("grade", "input p; param float gain = 1.0; param int n = 0; out = in * gain * float(n);");
    t.w.graph().connect(*grade, 0, t.plate);
    KnobsWidget* k = t.open(grade);
    CHECK(k->expressionCompletions().contains("stats.whites"));
    CHECK(k->expressionCompletions().contains("stats.peak.y"));
    REQUIRE(k->setExpression("gain", 0, "stats.whites / 1000") == "");
    REQUIRE(k->setExpression("n", 0, "stats.whites") == "");
    CHECK(waitFor([&] { return k->shown("gain", 0) == 5.0; }));
    CHECK(k->shown("n", 0) == 5000.0);
    t.plate->setParam("edge", {20.0});
    CHECK(std::isnan(k->shown("gain", 0)));
    auto* field = [&]() -> QSpinBox* {
        for (QSpinBox* s : k->findChildren<QSpinBox*>())
            if (s->text() == kDash) return s;
        return nullptr;
    }();
    REQUIRE(field);
    // The dash never becomes a value.
    field->stepUp();
    CHECK_FALSE(k->edit("n", 0, 7.0));
    CHECK(k->toggleKey("n") == false);
    CHECK(grade->knob("n")->baseValue(1.0) == 0.0);
    CHECK_FALSE(grade->knob("n")->animated());
    CHECK(waitFor([&] { return k->shown("gain", 0) == 2.0; }));
    // Without the expression: an ordinary field again.
    REQUIRE(k->setExpression("n", 0, "") == "");
    CHECK(k->edit("n", 0, 7.0));
    CHECK(k->shown("n", 0) == 7.0);
    // The measuring node goes: its reader has its own value again.
    REQUIRE(k->shown("gain", 0) == 2.0);
    t.w.viewer()->showNode(nullptr);  // no render that would refresh the rows
    t.w.graph().remove(*t.stats);
    CHECK(waitFor([&] { return k->shown("gain", 0) == 1.0; }, 2000));
}

TEST_CASE("Measured rows: nothing is measured without an open panel, or while playing", "[app][measure]") {
    Window t;
    auto runs = [&] { return t.w.evaluator().measuresRun(); };
    t.w.properties()->closeAll();
    const auto before = runs();
    t.plate->setParam("edge", {10.0});
    settle(*t.w.viewer()->viewer());
    waitFor([] { return false; }, 200);
    CHECK(runs() == before);

    t.w.scene()->clearSelection();
    t.w.viewer()->showNode(t.plate);  // its own pixels need no measuring
    settle(*t.w.viewer()->viewer());
    KnobsWidget* k = t.open(t.stats);
    REQUIRE(waitFor([&] { return k->shownOutput("whites") == "1000"; }));
    t.plate->setParamKey("edge", 1, {10.0});
    t.plate->setParamKey("edge", 200, {60.0});
    REQUIRE(waitFor([&] { return k->shownOutput("whites") == "1000"; }));
    const auto paused = runs();
    t.w.timeline()->play(1);
    waitFor([] { return false; }, 400);
    CHECK(runs() == paused);
    CHECK(k->shownOutput("whites") == kDash);
    t.w.timeline()->pause();
    CHECK(waitFor([&] { return k->shownOutput("whites") != kDash; }));
}

TEST_CASE("Measured rows: without a viewed node, and on a macro", "[app][measure]") {
    Window t;
    t.w.viewer()->showNode(nullptr);
    t.stats->setMacro("Stats");
    KnobsWidget* k = t.open(t.stats);
    CHECK(waitFor([&] { return k->shownOutput("whites") == "5000"; }));
    t.plate->setParam("gain", {0.5});
    CHECK(waitFor([&] { return k->shownOutput("whites") == "0"; }));
    auto* field = k->findChild<QLineEdit*>("output");
    REQUIRE(field);
    CHECK(field->isVisible());
}

TEST_CASE("Measured rows: a measurement stopped without an edit starts again", "[app][measure]") {
    Window t;
    t.w.viewer()->showNode(nullptr);
    countSlowly(*t.stats, 400);
    t.plate->setFormat({0, 0, 1000, 500});
    KnobsWidget* k = t.open(t.stats);
    auto* runner = t.w.findChild<tc::app::MeasureRunner*>();
    REQUIRE(runner);
    REQUIRE(waitFor([&] { return runner->busy(); }));
    REQUIRE(k->shownOutput("whites") == kDash);
    t.plate->aboutToChange();  // stops it (the edit guard), and then nothing changes
    REQUIRE_FALSE(runner->busy());
    REQUIRE(k->shownOutput("whites") == kDash);
    CHECK(waitFor([&] { return k->shownOutput("whites") == "500000"; }));
}

TEST_CASE("Measured references that broke are shown", "[app][measure]") {
    Window t;
    Script* grade = t.add("grade", "input p; param float gain = 1.0; out = in * gain;");
    t.w.graph().connect(*grade, 0, t.plate);
    t.open(grade);
    REQUIRE(grade->setParamExpression("gain", 0, "stats.whites") == "");
    auto shown = [&](Script* s) {
        QStringList out;
        auto* list = t.w.properties()->panelFor(s)->findChild<QListWidget*>("diagnostics");
        for (int i = 0; i < list->count(); ++i) out << list->item(i)->text();
        return out.join("\n");
    };
    CHECK_FALSE(shown(grade).contains("frames"));
    CHECK_FALSE(t.w.scene()->itemFor(grade)->hasError());
    grade->setSource("input p; param float gain = 1.0; param int off = 0; out = p(x, y, frame - off) * gain;");
    REQUIRE(grade->setParamExpression("gain", 0, "") == "");
    REQUIRE(grade->setParamExpression("off", 0, "") == "");
    grade->setSource("input p; param float gain = 1.0; param int off = 0; out = in * gain * float(off);");
    REQUIRE(grade->setParamExpression("off", 0, "stats.whites") == "");
    grade->setSource("input p; param float gain = 1.0; param int off = 0; out = p(x, y, frame - off) * gain;");
    CHECK(shown(grade).contains("'off' chooses which frames are read, so it can't read a measured value"));
    CHECK(t.w.scene()->itemFor(grade)->hasError());
    // A loop made by editing the other node's script: the reader shows it.
    grade->setSource("input p; param float gain = 1.0; param int off = 0; out = in * gain;");
    REQUIRE(grade->setParamExpression("off", 0, "") == "");
    REQUIRE(grade->setParamExpression("gain", 0, "stats.whites") == "");
    CHECK_FALSE(t.w.scene()->itemFor(grade)->hasError());
    t.stats->setInput(0, grade);  // behind the graph's back, as a broken scene file could
    t.stats->notifyChanged();
    CHECK(shown(grade).contains("makes a loop"));
    CHECK(t.w.scene()->itemFor(grade)->hasError());
    t.stats->setInput(0, t.plate);
    t.stats->notifyChanged();
}

TEST_CASE("Script editor: outputs and the measure block", "[app][measure][script]") {
    Window t;
    KnobsWidget* k = t.open(t.stats);
    auto* ed = t.w.properties()->panelFor(t.stats)->findChild<tc::app::ScriptEditor*>("script");
    REQUIRE(ed);
    CHECK(ed->outputNames() == QSet<QString>{"whites", "peak", "secret"});
    auto coloured = [&](const QString& word, int from = 0) {
        const int at = int(ed->toPlainText().indexOf(word, from));
        REQUIRE(at >= 0);
        const QTextBlock b = ed->document()->findBlock(at);
        for (const auto& r : b.layout()->formats())
            if (r.start <= at - b.position() && at - b.position() < r.start + r.length) return r.format.foreground().color();
        return QColor();
    };
    const QColor keyword = coloured("input");
    CHECK(coloured("output") == keyword);
    CHECK(coloured("measure") == keyword);
    CHECK(coloured("whites").isValid());
    CHECK(ed->completions("mea").contains("measure"));
    CHECK(ed->completions("outp").contains("output"));
    CHECK(ed->completions("whi").contains("whites"));
    CHECK(ed->goToDefinition(int(ed->toPlainText().indexOf("whites++"))));
    CHECK(k->flashing("whites"));
    // As ordinary names they aren't keywords, and an output keeps its colour while the script is broken.
    ed->setPlainText("param float output = 1.0;\nfloat measure = output;\nout = vec4(measure);");
    ed->checkNow();
    CHECK(coloured("measure") != keyword);
    CHECK(coloured("output") != keyword);
    ed->setPlainText("output int n;\nmeasure { n++; }\nout = vec4(nope);");
    ed->checkNow();
    CHECK(ed->outputNames() == QSet<QString>{"n"});
}

TEST_CASE("A circle driven by an output shows once its value is known", "[app][measure][circle]") {
    using Part = tc::app::CircleEditor::Part;
    Window t;
    Script* vig = t.add("vig", "input p; param circle c = circle(vec2(100, 50), vec2(40, 40), 0.0); out = in * c.radius.x;");
    t.w.graph().connect(*vig, 0, t.plate);
    t.open(vig);
    REQUIRE(vig->setParamExpression("c", 2, "stats.whites / 100") == "");
    t.w.viewer()->showNode(t.plate);
    tc::app::ViewerWidget* v = t.w.viewer()->viewer();
    settle(*v);
    const auto* c = vig->knob("c");
    REQUIRE(waitFor([&] { return v->knownValues(*c, 1.0).has_value(); }));
    CHECK(v->knownValues(*c, 1.0)->at(2) == 50.0);
    const QPointF centre = v->circleEditor()->handlePos(vig, "c", Part::Center);
    CHECK(v->circleEditor()->hitAt(centre).part == Part::Center);
    t.plate->setParam("edge", {20.0});
    CHECK_FALSE(v->knownValues(*c, 1.0).has_value());
    CHECK(v->circleEditor()->hitAt(centre).part == Part::None);
    CHECK(waitFor([&] { return v->circleEditor()->hitAt(centre).part == Part::Center; }));
    CHECK(v->knownValues(*c, 1.0)->at(2) == 20.0);
}

#if defined(TC_HAVE_IO)
TEST_CASE("The eyedropper on an image whose measurement fails picks nothing", "[app][measure][eyedropper]") {
    Window t;
    auto& read = static_cast<tc::io::Read&>(*t.w.scene()->createNode("Read", QPointF(0, 0)));
    read.setPath("/nowhere/tc_missing.####.exr");
    Script* s = t.add("level", "input p; optional input q; output float l; measure { l += q(x, y).r; } out = in + l;");
    t.w.graph().connect(*s, 0, t.plate);
    t.w.graph().connect(*s, 1, &read);
    KnobsWidget* k = t.open(s);
    t.w.viewer()->showNode(s);
    settle(*t.w.viewer()->viewer());
    CHECK_FALSE(t.w.viewer()->viewer()->pickColor({0, 0, 4, 4}).has_value());
    CHECK(k->shownOutput("l") == kDash);
}

TEST_CASE("Measured rows: a measurement that fails says why, and other components stay editable", "[app][measure]") {
    Window t;
    t.w.viewer()->showNode(nullptr);
    auto& read = static_cast<tc::io::Read&>(*t.w.scene()->createNode("Read", QPointF(0, 0)));
    read.setPath("/nowhere/tc_missing.####.exr");
    Script* s = t.add("level", "input p; optional input q; output float l; measure { l += in.r + q(x, y).r; } out = in;");
    t.w.graph().connect(*s, 0, t.plate);
    t.w.graph().connect(*s, 1, &read);
    Script* grade = t.add("grade", "param vec2 k = vec2(1.0, 2.0); out = vec4(k, 0.0, 1.0);");
    REQUIRE(grade->setParamExpression("k", 0, "level.l") == "");
    KnobsWidget* reader = t.open(grade);
    KnobsWidget* k = t.open(s);
    auto* field = k->findChild<QLineEdit*>("output");
    REQUIRE(field);
    CHECK(waitFor([&] { return field->toolTip().contains("file not found: /nowhere/tc_missing.0001.exr"); }, 3000));
    auto dashed = [&]() -> QDoubleSpinBox* {
        for (auto* f : reader->findChildren<QDoubleSpinBox*>())
            if (f->text() == kDash) return f;
        return nullptr;
    }();
    REQUIRE(dashed);
    CHECK(waitFor([&] { return dashed->toolTip().contains("file not found"); }, 3000));
    CHECK_FALSE(reader->edit("k", 0, 5.0));
    CHECK(reader->edit("k", 1, 5.0));
    CHECK(reader->shown("k", 1) == 5.0);
    // Fixed: the value, and no message left.
    t.w.graph().disconnect(*s, 1);
    CHECK(waitFor([&] { return k->shownOutput("l") == "5000"; }));
    CHECK_FALSE(field->toolTip().contains("file not found"));
}

TEST_CASE("Measured rows: nothing is measured for the panels while Writes render", "[app][measure]") {
    Window t;
    t.w.viewer()->showNode(nullptr);
    auto& write = static_cast<tc::io::Write&>(*t.w.scene()->createNode("Write", QPointF(0, 0)));
    write.setPath((QDir::tempPath() + "/tc_measure_write.####.exr").toStdString());
    write.setFrameRange(1, 5);
    t.w.graph().connect(write, 0, t.plate);
    t.w.properties()->closeAll();
    KnobsWidget* k = t.open(t.stats);
    REQUIRE(k->shownOutput("whites") == kDash);  // asked for in the next event-loop turn
    const auto before = t.w.evaluator().measuresRun();
    QString error;
    REQUIRE(t.w.renderWrites({&write}, true, &error));
    CHECK(t.w.evaluator().measuresRun() == before);
    CHECK(k->shownOutput("whites") == kDash);
    CHECK(waitFor([&] { return k->shownOutput("whites") == "5000"; }));  // after it
    for (int f = 1; f <= 5; ++f) QFile::remove(QDir::tempPath() + QString("/tc_measure_write.%1.exr").arg(f, 4, 10, QChar('0')));
}
#endif

TEST_CASE("Measured rows: a frame change stops the old frame's measurement", "[app][measure]") {
    Window t;
    // Costly at every frame but the first.
    Script* slow = t.add("slow", "float v = 0.0; int n = frame > 1 ? 20000 : 1; for (int i = 0; i < n; ++i) v += sin(float(x + i)); out = vec4(v);");
    slow->setFormat({0, 0, 1000, 1000});
    t.w.viewer()->showNode(slow);
    settle(*t.w.viewer()->viewer());
    countSlowly(*t.stats, 2000);
    t.plate->setFormat({0, 0, 1000, 1000});
    KnobsWidget* k = t.open(t.stats);
    auto* runner = t.w.findChild<tc::app::MeasureRunner*>();
    REQUIRE(runner);
    const bool sawBusy = waitFor([&] { return runner->busy(); });
    INFO("shown " << k->shownOutput("whites").toStdString() << ", viewer rendering " << t.w.viewer()->viewer()->isRendering());
    REQUIRE(sawBusy);
    REQUIRE(k->shownOutput("whites") == kDash);
    t.w.timeline()->setFrame(2);
    CHECK(waitFor([&] { return !runner->busy(); }));
    CHECK(t.w.viewer()->viewer()->isRendering());
    tc::graph::RenderContext first{1.0};
    CHECK(t.w.evaluator().knownMeasures().values(*t.stats, first) == nullptr);  // it didn't run to its end
}
