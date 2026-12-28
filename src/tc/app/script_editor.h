#pragma once

#include <QPlainTextEdit>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QTextEdit>

#include <optional>

#include "tc/expr/diagnostic.h"
#include "tc/expr/host.h"

class QCheckBox;
class QCompleter;
class QLabel;
class QLineEdit;
class QPushButton;
class QStandardItemModel;
class QToolButton;

namespace tc::app {

class ScriptHighlighter;

// The Script script editor: syntax highlighting, live checks and completion.
//
// - Highlighting: keywords, types, built-in functions and variables, filters, numbers, strings,
//   comments, and the script's own inputs and params (from the last check; while the script
//   doesn't compile, from its `input` and `param` declarations as written).
// - Live checks: 250 ms after the last edit the text is compiled (front end and interpreter
//   code, no JIT, nothing applied to the node) against the node's host interface; errors and
//   warnings are underlined (red / yellow waves) and their message is the tooltip there.
// - Completion: as an identifier is typed (2+ characters) or on Ctrl+Space, a list of matching
//   names: built-ins (functions with their signature), keywords, types, filters, the script's
//   inputs and params, and the other identifiers in the text (locals). Enter or Tab inserts the
//   rest of the name, Escape closes it.
// - Signature help (2026-11-28, the user's choices): with the cursor inside a call's parentheses,
//   a tooltip-like label above the line shows the function's signature (every overload on its
//   own line) with the current argument in bold: built-ins, the script's functions, input reads
//   (`plate(x, y[, frame][, filter])`) and constructors. Escape hides it until the cursor leaves
//   that call.
// - Find/replace: Ctrl+F (find) / Ctrl+H (and replace) open a bar under the text: next/previous
//   (Enter / Shift+Enter in the field, F3 / Shift+F3 in the editor), match case, whole word,
//   Replace, Replace all (one undo step), the match count; every match highlighted; Escape closes.
// - Go to: Ctrl+click or F12 on a name: a param asks for its knob (paramRequested: the panel
//   scrolls to its row and flashes it); a function, input or variable moves the cursor to its
//   declaration. Holding Ctrl underlines the name under the mouse when it can be followed.
class ScriptEditor final : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit ScriptEditor(QWidget* parent = nullptr);
    ~ScriptEditor() override;

    // What the script is checked against: the node's host interface (its uniforms and predeclared
    // inputs). Checks again.
    void setHost(const expr::HostInterface& host);
    // Checks the text now (normally 250 ms after the last edit).
    void checkNow();

    // The last check's messages, for the text as it is (after checkNow or the delay).
    const expr::Diagnostics& diagnostics() const { return diags_; }
    // Whether the last check compiled; its kind (true: scatter, `write`).
    bool compiles() const { return compiles_; }
    bool isScatter() const { return scatter_; }
    // The script's inputs and params (see highlighting).
    const QSet<QString>& inputNames() const { return inputs_; }
    const QSet<QString>& paramNames() const { return params_; }
    const QSet<QString>& outputNames() const { return outputs_; }
    // The script's own functions (name -> signature), from the last check that compiled.
    const QHash<QString, QString>& functionSignatures() const { return functions_; }

    // The names completion offers for `prefix` (in the order shown), and the completer.
    QStringList completions(const QString& prefix) const;
    QCompleter* completer() const { return completer_; }
    // The message of the diagnostic under document position `pos` ("" if none).
    QString diagnosticAt(int pos) const;
    // A built-in function's signature ("lerp(a, b, t)"), or "".
    static QString signature(const QString& name);

    // Signature help: the call the document position is inside (innermost), its signature lines
    // (one per overload) and the argument the position is in (0-based).
    struct CallInfo {
        QString name;
        int open = -1;  // position of its '('
        int argument = 0;
        QStringList lines;
    };
    std::optional<CallInfo> callAt(int pos) const;
    // The label (objectName "signatureHelp"); its rich text, the current argument in <b>.
    QLabel* signatureHelp() const { return sigLabel_; }

    // Find/replace (the bar: objectName "findBar"; fields "find", "replace").
    void showFind(bool withReplace);
    void hideFind();
    bool findVisible() const;
    void setFindText(const QString& text);
    void setFindOptions(bool matchCase, bool wholeWord);
    void setReplaceText(const QString& text);
    // The next (previous) match from the cursor, wrapping; selects it. False when there is none.
    bool findNext(bool backward = false);
    // Replaces the selected match and finds the next; replaces every match (one undo step).
    bool replaceCurrent();
    int replaceAll();
    int matchCount() const { return static_cast<int>(matches_.size()); }

    // Go to: the name at document position `pos`: a param emits paramRequested, a function, input
    // or variable moves the cursor to its declaration. False when there is nothing to follow.
    bool goToDefinition(int pos);
    // Where goToDefinition(pos) would go: the declaration's position, -2 for a param, -1 for none.
    int definitionOf(int pos) const;

Q_SIGNALS:
    // After each check (live or checkNow).
    void checked();
    // Ctrl+Enter (also while the completion list is open).
    void applyRequested();
    // Ctrl+click / F12 on a param: show its knob.
    void paramRequested(const QString& name);

protected:
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    bool event(QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void scheduleCheck();
    void showUnderlines();
    void insertCompletion(const QString& name);
    void updateCompleter(bool force);
    QString wordBeforeCursor() const;
    void rebuildModel();
    // Document range [start, end) of the token at a diagnostic's line and column (1-based, bytes).
    std::pair<int, int> rangeOf(const expr::Diagnostic& d) const;

    // The text with comments and strings blanked out (same positions), for the scanners.
    QString code() const;
    void updateSignatureHelp();
    void updateMatches();
    void updateSelections();
    void setLink(int pos);  // Ctrl+hover: underline the name at pos if it can be followed (-1: none)
    QTextDocument::FindFlags findFlags() const;
    void layoutFindBar();

    QList<QTextEdit::ExtraSelection> diagSel_, linkSel_;
    QLabel* sigLabel_ = nullptr;
    int sigDismissedAt_ = -1;  // Escape on the call opened here: hidden until another call
    QWidget* findBar_ = nullptr;
    QLineEdit *findEdit_ = nullptr, *replaceEdit_ = nullptr;
    QCheckBox *caseBox_ = nullptr, *wordBox_ = nullptr;
    QLabel* countLabel_ = nullptr;
    QWidget* replaceRow_ = nullptr;
    std::vector<std::pair<int, int>> matches_;  // [start, end) of every match
    expr::HostInterface host_;
    expr::Diagnostics diags_;
    bool compiles_ = false, scatter_ = false;
    QSet<QString> inputs_, params_, outputs_;
    QHash<QString, QString> functions_;
    QStringList locals_;  // identifiers in the text that aren't built-ins
    ScriptHighlighter* highlighter_;
    QCompleter* completer_;
    QStandardItemModel* model_;
    QTimer checkTimer_;
};

}  // namespace tc::app
