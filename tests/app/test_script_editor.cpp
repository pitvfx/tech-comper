#include <catch2/catch_test_macros.hpp>

#include <QAbstractItemView>
#include <QApplication>
#include <QCompleter>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QListWidget>
#include <QTextBlock>
#include <QTextLayout>

#include "tc/app/properties_panel.h"
#include "tc/app/script_editor.h"
#include "tc/expr/filters.h"
#include "tc/expr/color_math.h"
#include "tc/expr/host.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"

using tc::app::ScriptEditor;

namespace {

// The colour the highlighter gave document position `pos` (invalid: none).
QColor colourAt(const ScriptEditor& e, int pos) {
    const QTextBlock b = e.document()->findBlock(pos);
    const int at = pos - b.position();
    for (const QTextLayout::FormatRange& r : b.layout()->formats())
        if (at >= r.start && at < r.start + r.length) return r.format.foreground().color();
    return {};
}
int posOf(const ScriptEditor& e, const QString& text, int from = 0) { return int(e.toPlainText().indexOf(text, from)); }

void type(QWidget* w, const QString& text) {
    for (QChar c : text) {
        QKeyEvent press(QEvent::KeyPress, 0, Qt::NoModifier, QString(c));
        QApplication::sendEvent(w, &press);
    }
}
void key(QWidget* w, int k, Qt::KeyboardModifiers m = Qt::NoModifier) {
    QKeyEvent press(QEvent::KeyPress, k, m);
    QApplication::sendEvent(w, &press);
}

}  // namespace

TEST_CASE("Script editor: highlighting", "[app][editor]") {
    ScriptEditor e;
    e.setPlainText("input plate;\nparam float gain = 1.0 [0, 4] \"Gain\";\n/* a\n   block */ float v = lerp(0.5, gain, 2.0); // note\n"
                   "out.rgb = plate(float(x) + 0.5, float(y), cubic).rgb * v;\n");
    e.checkNow();
    REQUIRE(e.compiles());
    CHECK(e.inputNames().contains("plate"));
    CHECK(e.paramNames().contains("gain"));
    const QColor keyword = colourAt(e, posOf(e, "input"));
    const QColor input = colourAt(e, posOf(e, "plate("));
    const QColor param = colourAt(e, posOf(e, "gain,"));
    const QColor function = colourAt(e, posOf(e, "lerp"));
    const QColor type = colourAt(e, posOf(e, "float v"));
    const QColor number = colourAt(e, posOf(e, "0.5"));
    const QColor string = colourAt(e, posOf(e, "\"Gain\""));
    const QColor comment = colourAt(e, posOf(e, "// note"));
    const QColor filter = colourAt(e, posOf(e, "cubic"));
    const QColor builtin = colourAt(e, posOf(e, "out."));
    for (const QColor& c : {keyword, input, param, function, type, number, string, comment, filter, builtin}) CHECK(c.isValid());
    // Each kind its own colour (number and filter share one, the filter in italics).
    const QList<QColor> distinct = {keyword, input, param, function, type, number, string, comment, builtin};
    for (int i = 0; i < distinct.size(); ++i)
        for (int j = i + 1; j < distinct.size(); ++j) CHECK(distinct[i] != distinct[j]);
    // A comment over two lines; a channel after '.' isn't a keyword or built-in.
    CHECK(colourAt(e, posOf(e, "block")) == comment);
    CHECK(colourAt(e, posOf(e, "float v") - 2) == comment);
    CHECK(colourAt(e, posOf(e, "rgb =")) != builtin);
    CHECK_FALSE(colourAt(e, posOf(e, "v =")).isValid());  // a local: plain
    // Every built-in function has a signature for completion and tooltips.
    for (std::string_view f : tc::expr::kBuiltinFnNames)
        if (f.front() != '@') CHECK_FALSE(ScriptEditor::signature(QString::fromUtf8(f.data(), int(f.size()))).isEmpty());
    for (std::string_view f : tc::expr::kColorOpNames) CHECK_FALSE(ScriptEditor::signature(QString::fromUtf8(f.data(), int(f.size()))).isEmpty());
    CHECK_FALSE(ScriptEditor::signature("color_transform").isEmpty());
    CHECK_FALSE(ScriptEditor::signature("color_display").isEmpty());
}

TEST_CASE("Script editor: live checks underline problems, with their message", "[app][editor]") {
    ScriptEditor e;
    e.setPlainText("float a = 1.0;\nout = vec4(gian);\n");
    e.checkNow();
    CHECK_FALSE(e.compiles());
    REQUIRE(e.diagnostics().size() >= 1);
    const QList<QTextEdit::ExtraSelection> sel = e.extraSelections();
    REQUIRE(sel.size() == int(e.diagnostics().size()));
    const int at = posOf(e, "gian");
    CHECK(sel[0].cursor.selectionStart() == at);
    CHECK(sel[0].cursor.selectionEnd() == at + 4);  // the whole word
    CHECK(sel[0].format.underlineStyle() == QTextCharFormat::WaveUnderline);
    CHECK(e.diagnosticAt(at + 2).contains("gian"));
    CHECK(e.diagnosticAt(posOf(e, "float")).isEmpty());
    // Names keep their colour while the script has an error.
    e.setPlainText("input plate, matte;\nparam float gain = 1.0;\nout = plate(x, y) * gian;\n");
    e.checkNow();
    CHECK_FALSE(e.compiles());
    CHECK(e.inputNames() == QSet<QString>{"plate", "matte"});
    CHECK(e.paramNames() == QSet<QString>{"gain"});
    CHECK(colourAt(e, posOf(e, "plate(")).isValid());
    // Fixing it clears the underline (the check runs on its own after the delay; here at once).
    e.setPlainText("float a = 1.0;\nout = vec4(a);\n");
    e.checkNow();
    CHECK(e.compiles());
    CHECK(e.extraSelections().isEmpty());
    // Without checkNow: the check runs on its own shortly after the last edit.
    e.setPlainText("out = vec4(bad);\n");
    QElapsedTimer t;
    t.start();
    while (e.compiles() && t.elapsed() < 2000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    CHECK_FALSE(e.compiles());
    CHECK(e.diagnosticAt(posOf(e, "bad")).contains("bad"));
    // A syntax error at the end of the text still gets a visible underline.
    e.setPlainText("out = vec4(1.0");
    e.checkNow();
    REQUIRE_FALSE(e.extraSelections().isEmpty());
    CHECK(e.extraSelections()[0].cursor.hasSelection());
}

TEST_CASE("Script editor: the panel lists the live check and says when it isn't applied", "[app][editor]") {
    tc::graph::Graph g;
    auto& n = g.create<tc::nodes::Expression>();
    REQUIRE(n.setSource("out = vec4(1.0);").empty());
    tc::app::PropertiesPanel panel(g);
    panel.showNode(&n);
    ScriptEditor* e = panel.scriptEditor();
    CHECK(panel.diagnostics()->item(0)->text().startsWith("Compiles"));
    e->setPlainText("out = vec4(oops);");
    e->checkNow();
    CHECK(panel.diagnostics()->item(0)->text().startsWith("Edited, not applied"));
    CHECK(panel.diagnostics()->item(1)->text().contains("oops"));
    CHECK(n.source() == "out = vec4(1.0);");  // nothing applied
    panel.applyScript();
    CHECK(panel.diagnostics()->item(0)->text().contains("oops"));  // applied: no note

    // Ctrl+Enter applies, also while the completion list is open (keys then reach the list).
    e->setPlainText("out = vec4(0.25);\nfloat lev = 1.0;\n");
    e->show();
    e->moveCursor(QTextCursor::End);
    type(e, "le");
    REQUIRE(e->completer()->popup()->isVisible());
    key(e->completer()->popup(), Qt::Key_Return, Qt::ControlModifier);
    CHECK_FALSE(e->completer()->popup()->isVisible());
    CHECK(n.source() == "out = vec4(0.25);\nfloat lev = 1.0;\nle");  // applied as typed: no newline added
    key(e, Qt::Key_Return, Qt::ControlModifier);
    CHECK(n.source() == e->toPlainText().toStdString());
}

TEST_CASE("Script editor: the script's own functions", "[app][editor]") {
    ScriptEditor e;
    e.setPlainText("float luma(vec3 c) { return dot(c, vec3(0.3, 0.6, 0.1)); }\nout = vec4(luma(vec3(1.0)));\n");
    e.checkNow();
    REQUIRE(e.compiles());
    CHECK(e.functionSignatures().value("luma") == "float luma(vec3 c)");
    CHECK(colourAt(e, posOf(e, "luma(vec3(1")) == colourAt(e, posOf(e, "dot")));  // coloured as a function
    CHECK(e.completions("lum") == QStringList{"luma"});
}

TEST_CASE("Script editor: completion", "[app][editor]") {
    ScriptEditor e;
    e.setPlainText("input plate;\nparam float gain = 1.0;\nfloat level = 0.5;\n");
    e.checkNow();
    const QStringList le = e.completions("le");
    CHECK(le.contains("lerp"));
    CHECK(le.contains("length"));
    CHECK(le.contains("let"));
    CHECK(le.contains("level"));  // a local from the text
    CHECK(e.completions("ga") == QStringList{"gain"});
    CHECK(e.completions("pl").contains("plate"));
    CHECK(e.completions("lanc").contains("lanczos4"));
    CHECK(e.completions("smoothstep").isEmpty());  // complete already

    // Typing opens the list; Tab inserts the rest.
    e.show();
    e.moveCursor(QTextCursor::End);
    type(&e, "smoo");
    REQUIRE(e.completer()->popup()->isVisible());
    key(e.completer()->popup(), Qt::Key_Tab);  // keys go to the popup, which forwards them
    CHECK(e.toPlainText().endsWith("smoothstep"));
    CHECK_FALSE(e.completer()->popup()->isVisible());
    // Not after '.' (channels), and Escape closes it.
    type(&e, "(plate(x, y).");
    type(&e, "rg");
    CHECK_FALSE(e.completer()->popup()->isVisible());
    type(&e, " + ga");
    REQUIRE(e.completer()->popup()->isVisible());
    key(e.completer()->popup(), Qt::Key_Escape);
    CHECK_FALSE(e.completer()->popup()->isVisible());
    CHECK(e.toPlainText().endsWith("+ ga"));
    // Ctrl+Space opens it for the word so far; Enter inserts.
    key(&e, Qt::Key_Space, Qt::ControlModifier);
    REQUIRE(e.completer()->popup()->isVisible());
    key(e.completer()->popup(), Qt::Key_Return);
    CHECK(e.toPlainText().endsWith("+ gain"));
}
