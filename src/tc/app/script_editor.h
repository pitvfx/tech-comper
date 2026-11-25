#pragma once

#include <QPlainTextEdit>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include "tc/expr/diagnostic.h"
#include "tc/expr/host.h"

class QCompleter;
class QStandardItemModel;

namespace tc::app {

class ScriptHighlighter;

// The Expression script editor: syntax highlighting, live checks and completion.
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
    // The script's own functions (name -> signature), from the last check that compiled.
    const QHash<QString, QString>& functionSignatures() const { return functions_; }

    // The names completion offers for `prefix` (in the order shown), and the completer.
    QStringList completions(const QString& prefix) const;
    QCompleter* completer() const { return completer_; }
    // The message of the diagnostic under document position `pos` ("" if none).
    QString diagnosticAt(int pos) const;
    // A built-in function's signature ("lerp(a, b, t)"), or "".
    static QString signature(const QString& name);

Q_SIGNALS:
    // After each check (live or checkNow).
    void checked();
    // Ctrl+Enter (also while the completion list is open).
    void applyRequested();

protected:
    void keyPressEvent(QKeyEvent* event) override;
    bool event(QEvent* event) override;

private:
    void scheduleCheck();
    void showUnderlines();
    void insertCompletion(const QString& name);
    void updateCompleter(bool force);
    QString wordBeforeCursor() const;
    void rebuildModel();
    // Document range [start, end) of the token at a diagnostic's line and column (1-based, bytes).
    std::pair<int, int> rangeOf(const expr::Diagnostic& d) const;

    expr::HostInterface host_;
    expr::Diagnostics diags_;
    bool compiles_ = false, scatter_ = false;
    QSet<QString> inputs_, params_;
    QHash<QString, QString> functions_;
    QStringList locals_;  // identifiers in the text that aren't built-ins
    ScriptHighlighter* highlighter_;
    QCompleter* completer_;
    QStandardItemModel* model_;
    QTimer checkTimer_;
};

}  // namespace tc::app
