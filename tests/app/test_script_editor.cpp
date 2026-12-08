#include <catch2/catch_test_macros.hpp>

#include <QAbstractItemView>
#include <QApplication>
#include <QCompleter>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QTextBlock>
#include <QTextLayout>

#include "tc/app/knobs_widget.h"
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
    type(&e, "smoothst");  // "smoo" also offers smooth, fill's falloff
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

TEST_CASE("Script editor: signature help shows the call and its current argument", "[app][editor]") {
    ScriptEditor e;
    e.setPlainText("input plate;\ninput plates[];\nfloat luma(vec3 c, float k) { return dot(c, vec3(0.3, 0.6, 0.1)) * k; }\n"
                   "out.rgb = lerp(plate(x, y).rgb, vec3(luma(plate(x, y, frame - 1).rgb, 2.0)), 0.5); // lerp(a, b\n"
                   "out.a = clamp(plates[0](x, y).a, 0.0, 1.0);\n");
    e.checkNow();
    const QString t = e.toPlainText();
    auto at = [&](const QString& s, int extra = 0) { return int(t.indexOf(s)) + extra; };
    // In lerp's first argument; in plate's third; in luma's second; in lerp's third.
    auto call = e.callAt(at("plate(x, y).rgb", 7));
    REQUIRE(call);
    CHECK(call->name == "plate");
    CHECK(call->argument == 0);
    call = e.callAt(at("lerp(", 5));
    REQUIRE(call);
    CHECK(call->name == "lerp");
    CHECK(call->argument == 0);
    CHECK(call->lines.size() == 2);  // the 3- and 5-argument forms
    call = e.callAt(at("frame - 1"));
    REQUIRE(call);
    CHECK(call->name == "plate");
    CHECK(call->argument == 2);
    CHECK(call->lines[0].startsWith("plate(x, y[, frame][, filter])"));
    call = e.callAt(at(", 2.0)", 2));
    REQUIRE(call);
    CHECK(call->name == "luma");
    CHECK(call->argument == 1);
    CHECK(call->lines == QStringList{"float luma(vec3 c, float k)"});
    call = e.callAt(at("0.5)"));
    REQUIRE(call);
    CHECK(call->name == "lerp");
    CHECK(call->argument == 2);
    // Constructors; an array element; not in comments, not outside calls, not `if (`.
    call = e.callAt(at("0.3, 0.6", 5));
    REQUIRE(call);
    CHECK(call->name == "vec3");
    CHECK(call->argument == 1);
    call = e.callAt(at("(x, y).a", 3));
    REQUIRE(call);
    CHECK(call->name == "plates");
    CHECK(call->argument == 1);
    CHECK_FALSE(e.callAt(at("// lerp(a, b", 11)));
    CHECK_FALSE(e.callAt(at("out.a")));
    CHECK_FALSE(e.callAt(at("return")));  // inside a function body, no call around

    // The label: shown while typing in a call, the argument in bold; Escape hides it.
    e.show();
    QApplication::setActiveWindow(&e);
    e.setFocus();
    QCoreApplication::processEvents();
    QTextCursor c = e.textCursor();
    c.setPosition(at("0.5)"));
    e.setTextCursor(c);
    QCoreApplication::processEvents();
    REQUIRE(e.signatureHelp()->isVisible());
    CHECK(e.signatureHelp()->text().contains("<b><u>t</u></b>"));
    key(&e, Qt::Key_Escape);
    CHECK_FALSE(e.signatureHelp()->isVisible());
    c.setPosition(at("0.5)", 1));  // the same call: stays hidden
    e.setTextCursor(c);
    CHECK_FALSE(e.signatureHelp()->isVisible());
    c.setPosition(at("0.0, 1.0"));  // another call: shown
    e.setTextCursor(c);
    REQUIRE(e.signatureHelp()->isVisible());
    CHECK(e.signatureHelp()->text().contains("<b><u>lo</u></b>"));
    c.setPosition(at("out.a"));
    e.setTextCursor(c);
    CHECK_FALSE(e.signatureHelp()->isVisible());
}

TEST_CASE("Script editor: find and replace", "[app][editor]") {
    ScriptEditor e;
    e.setPlainText("float gain = 1.0;\nfloat Gain2 = gain * 2.0; // gain\nout = vec4(gain);\n");
    e.show();
    key(&e, Qt::Key_F, Qt::ControlModifier);
    CHECK(e.findVisible());
    CHECK_FALSE(e.findChild<QWidget*>("replace")->isVisible());
    e.setFindText("gain");
    CHECK(e.matchCount() == 5);  // case-insensitive: Gain2 too, and the comment
    e.setFindOptions(true, false);
    CHECK(e.matchCount() == 4);
    e.setFindOptions(true, true);
    CHECK(e.matchCount() == 4);  // Gain2 isn't a whole-word match either way
    e.setFindText("Gain");
    CHECK(e.matchCount() == 0);  // case and whole word: only inside Gain2
    e.setFindOptions(false, false);
    e.setFindText("gain");
    // Next / previous wrap; F3 in the editor.
    QTextCursor c = e.textCursor();
    c.setPosition(0);
    e.setTextCursor(c);
    REQUIRE(e.findNext());
    CHECK(e.textCursor().selectionStart() == 6);
    key(&e, Qt::Key_F3);
    CHECK(e.textCursor().selectedText() == "Gain");
    REQUIRE(e.findNext(true));
    CHECK(e.textCursor().selectionStart() == 6);
    REQUIRE(e.findNext(true));  // wraps to the last
    CHECK(e.textCursor().selectionStart() == int(e.toPlainText().lastIndexOf("gain")));
    // Replace one, then all (one undo step).
    key(&e, Qt::Key_H, Qt::ControlModifier);
    CHECK(e.findChild<QWidget*>("replace")->isVisible());
    e.setFindOptions(true, true);
    e.setReplaceText("level");
    c.setPosition(0);
    e.setTextCursor(c);
    REQUIRE(e.findNext());
    CHECK(e.replaceCurrent());
    CHECK(e.toPlainText().startsWith("float level = 1.0;"));
    CHECK(e.matchCount() == 3);
    CHECK(e.replaceAll() == 3);
    CHECK(e.toPlainText() == "float level = 1.0;\nfloat Gain2 = level * 2.0; // level\nout = vec4(level);\n");
    e.undo();
    CHECK(e.toPlainText() == "float level = 1.0;\nfloat Gain2 = gain * 2.0; // gain\nout = vec4(gain);\n");
    // Escape closes the bar.
    key(e.findChild<QWidget*>("find"), Qt::Key_Escape);
    CHECK_FALSE(e.findVisible());
}

TEST_CASE("Script editor: go to a definition, or a param's knob", "[app][editor]") {
    tc::graph::Graph g;
    auto& n = g.create<tc::nodes::Expression>();
    const std::string src = "input plate;\nparam float gain = 1.0;\nparam vec3 tint;\n"
                            "float luma(vec3 c) { return dot(c, vec3(0.3, 0.6, 0.1)); }\n"
                            "vec3 col = plate(x, y).rgb;\nfor (int i = 0; i < 3; ++i) col += vec3(float(i));\n"
                            "out.rgb = col * luma(col) * gain + tint;\n";
    REQUIRE(n.setSource(src).empty());
    tc::app::PropertiesPanel panel(g);
    panel.showNode(&n);
    panel.show();
    ScriptEditor* e = panel.scriptEditor();
    const QString t = e->toPlainText();
    const int use = int(t.indexOf("out.rgb"));
    auto at = [&](const QString& s, int from = 0) { return int(t.indexOf(s, from)); };
    CHECK(e->definitionOf(at("luma(col)", use) + 1) == at("luma("));
    CHECK(e->definitionOf(at("col *", use)) == at("col ="));
    CHECK(e->definitionOf(at("plate(x")) == at("plate;"));
    CHECK(e->definitionOf(at("i < 3")) == at("i = 0"));
    CHECK(e->definitionOf(at("c, vec3")) == at("c)"));  // a function's parameter
    CHECK(e->definitionOf(at("gain + tint")) == -2);   // a param
    CHECK(e->definitionOf(at("col =")) == -1);         // the declaration itself
    CHECK(e->definitionOf(at("dot")) == -1);           // a built-in
    CHECK(e->definitionOf(at("rgb;")) == -1);          // a channel
    // F12 moves the cursor to the declaration.
    QTextCursor c = e->textCursor();
    c.setPosition(at("luma(col)", use) + 2);
    e->setTextCursor(c);
    key(e, Qt::Key_F12);
    CHECK(e->textCursor().selectionStart() == at("luma("));
    CHECK(e->textCursor().selectedText() == "luma");
    // Ctrl+click on a param: its knob row is shown and flashes.
    QString asked;
    QObject::connect(e, &ScriptEditor::paramRequested, [&](const QString& name) { asked = name; });
    REQUIRE(e->goToDefinition(at("tint", use)));
    CHECK(asked == "tint");
    CHECK(panel.knobs()->flashing("tint"));
    CHECK_FALSE(panel.knobs()->flashing("gain"));
}
