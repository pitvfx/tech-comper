#pragma once

#include <QString>
#include <atomic>
#include <functional>
#include <QWidget>

class QPlainTextEdit;
class QPushButton;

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
};

// The Script Editor: the output (code run, printed text, errors in red) above an input editor
// (Python, monospace, highlighted). Ctrl+Enter or Run runs the input, or its selection; the input
// stays. Clear empties the output.
class ScriptEditorPanel final : public QWidget {
    Q_OBJECT
public:
    explicit ScriptEditorPanel(QWidget* parent = nullptr);

    QPlainTextEdit* input() const { return input_; }
    QPlainTextEdit* output() const { return output_; }
    // Text printed by scripts (stdout, or stderr in red); the code run, in grey.
    void append(const QString& text, bool error);
    void echo(const QString& code, const QString& from);
    // What Run would run: the selection, else everything.
    QString code() const;

Q_SIGNALS:
    void runRequested(const QString& code);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QPlainTextEdit* output_;
    QPlainTextEdit* input_;
};

}  // namespace tc::app
