#pragma once

#include <QString>
#include <QStringList>
#include <atomic>
#include <functional>
#include <QWidget>

#include <QPlainTextEdit>

class QCompleter;
class QPushButton;
class QStringListModel;

namespace tc::python {
class App;
}

namespace tc::app {

// Embedded Python (TC_HAVE_PYTHON): one interpreter per process, started on first use with the
// tech_comper module built in (PyImport_AppendInittab) and sys.stdout / sys.stderr sent to the
// current app (python::App::write). Scripts share one namespace (__main__), so names defined in
// one run are there in the next, as in a Python shell.
class PythonRuntime {
public:
    static bool available();  // built with embedded Python
    // While a script runs (on the UI thread): a trace hook calls `pump` about every `pumpMs` (the
    // app processes events: renders arrive, a Cancel button works) and raises KeyboardInterrupt
    // in the script once *cancel is set. Code that runs in C (time.sleep, a render) isn't
    // interrupted until it returns.
    struct Control {
        std::function<void()> pump;
        const std::atomic<bool>* cancel = nullptr;
        int pumpMs = 50;
    };
    // Runs `code` with `app` as tc.app. A lone expression's value is printed (like the shell);
    // errors print their traceback to stderr. `filename` names the code in tracebacks (a .py
    // path sets __file__). False on an error (a cancel included).
    static bool run(const QString& code, const QString& filename, python::App* app, const Control* control = nullptr);
    // Runs `body` (it takes the GIL itself: a Python callable wrapped by the tech_comper module,
    // false on an error it printed) with `app` as tc.app, under `control`.
    static bool call(const std::function<bool()>& body, python::App* app, const Control* control = nullptr);
    // The interpreter's version ("3.12.2"), or empty without Python.
    static QString version();
    // Completions of `text` (a name or a dotted expression, "tc.app.gr") against the scripts'
    // namespace, through Python's rlcompleter (properties aren't evaluated): the full dotted
    // names, without the "(" it adds to callables. Empty while a script runs, or without Python.
    static QStringList completions(const QString& text);
};

// The Script Editor's input: Python, with Ctrl+Enter (runRequested), Tab as four spaces, and
// completion of names (2+ characters, after '.', or Ctrl+Space) from the scripts' namespace and
// the text's own identifiers.
class PythonInput final : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit PythonInput(QWidget* parent = nullptr);
    QCompleter* completer() const { return completer_; }
    // The dotted expression before the cursor ("tc.app.gr"), or empty.
    QString expressionBeforeCursor() const;

Q_SIGNALS:
    void runRequested();

protected:
    void keyPressEvent(QKeyEvent* e) override;

private:
    void updateCompleter(bool force);
    void insertCompletion(const QString& name);
    QCompleter* completer_;
    QStringListModel* model_;
};

// The Script Editor: the output (code run, printed text, errors in red) above an input editor
// (Python, monospace, highlighted). Ctrl+Enter or Run runs the input, or its selection; the input
// stays. Clear empties the output.
class ScriptEditorPanel final : public QWidget {
    Q_OBJECT
public:
    explicit ScriptEditorPanel(QWidget* parent = nullptr);

    PythonInput* input() const { return input_; }
    QPlainTextEdit* output() const { return output_; }
    // Text printed by scripts (stdout, or stderr in red); the code run, in grey.
    void append(const QString& text, bool error);
    void echo(const QString& code, const QString& from);
    // What Run would run: the selection, else everything.
    QString code() const;

Q_SIGNALS:
    void runRequested(const QString& code);

private:
    QPlainTextEdit* output_;
    PythonInput* input_;
};

}  // namespace tc::app
