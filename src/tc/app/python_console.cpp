#include "tc/app/python_console.h"

#include <QAbstractItemView>
#include <QCompleter>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QStringListModel>
#include <QTextBlock>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSplitter>
#include <QSyntaxHighlighter>
#include <QTextCharFormat>
#include <QVBoxLayout>

#include <chrono>
#include <optional>
#include <string>

#if defined(TC_HAVE_PYTHON)
#include <Python.h>
#endif
#include "tc/python/embed.h"

#if defined(TC_HAVE_PYTHON) && defined(__GNUC__)
// The embedded interpreter lives until the process ends (it isn't finalised: nanobind modules
// don't survive a restart), so LeakSanitizer (dev builds) would report Python's and the
// module's objects at exit. They are the interpreter's, not leaks: suppressed (any allocation
// with libpython or nanobind on its stack).
extern "C" __attribute__((used, visibility("default"))) const char* __lsan_default_suppressions() {
    return "leak:libpython\n"
           "leak:nanobind\n";
}
#endif

namespace tc::app {

#if defined(TC_HAVE_PYTHON)
namespace {

// Python starts once per process and stays (nanobind modules don't survive a restart). The UI
// thread holds the GIL only while a script runs.
PyObject* mainDict = nullptr;

// The Python shipped with a release package (TC_BUNDLE_PYTHON), marked by
// share/tech-comper/python-bundled beside the binaries' folder: its home is the install prefix
// (<prefix>/lib/pythonX.Y; on macOS the bundle's Contents), or on Windows the executable's folder
// (bin/Lib, bin/DLLs). Empty for builds run in place: Python finds its own home as before.
QString bundledHome() {
    const QDir exe(QCoreApplication::applicationDirPath());
    if (!QFileInfo::exists(exe.filePath("../share/tech-comper/python-bundled"))) return {};
#if defined(_WIN32)
    return exe.absolutePath();
#else
    return QDir::cleanPath(exe.absoluteFilePath(".."));
#endif
}

void start() {
    if (Py_IsInitialized()) return;
    PyImport_AppendInittab("tech_comper", &PyInit_tech_comper);
    PyConfig config;
    PyConfig_InitPythonConfig(&config);
    config.install_signal_handlers = 0;  // Ctrl+C stays the app's
    const QString home = bundledHome();
    if (!home.isEmpty()) {
        // Set explicitly, it wins over $PYTHONHOME (which would name another Python).
        const std::wstring w = home.toStdWString();
        PyConfig_SetString(&config, &config.home, w.c_str());
    }
    const PyStatus status = Py_InitializeFromConfig(&config);
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) Py_ExitStatusException(status);
    // print() goes to the app's Script Editor (python::App::write), or the terminal without one.
    PyRun_SimpleString(
        "import sys as _sys, tech_comper as _tc\n"
        "class _TcStream:\n"
        "    def __init__(self, err, fallback):\n"
        "        self._err, self._fallback = err, fallback\n"
        "    def write(self, s):\n"
        "        if _tc.app.available(): _tc.app._write(s, self._err)\n"
        "        elif self._fallback: self._fallback.write(s)\n"
        "        return len(s)\n"
        "    def flush(self): pass\n"
        "    def isatty(self): return False\n"
        "_sys.stdout = _TcStream(False, _sys.__stdout__)\n"
        "_sys.stderr = _TcStream(True, _sys.__stderr__)\n"
        "del _TcStream\n");
    PyObject* main = PyImport_AddModule("__main__");  // borrowed
    mainDict = PyModule_GetDict(main);                // borrowed
    PyEval_SaveThread();                              // the GIL is taken per run
}

// The run's control (one run at a time, on the UI thread).
const PythonRuntime::Control* control_ = nullptr;
int running_ = 0;  // runs and calls in progress (completion waits for them)
std::chrono::steady_clock::time_point lastPump_, lastRaise_;
bool raised_ = false;

int traceHook(PyObject*, PyFrameObject*, int, PyObject*) {
    const PythonRuntime::Control* c = control_;
    if (!c) return 0;
    if (c->pump) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastPump_ >= std::chrono::milliseconds(c->pumpMs)) {
            lastPump_ = now;
            c->pump();
        }
    }
    // Once, then again only if the script is still running half a second later (it caught the
    // first): raising on every event would also interrupt printing the traceback (sys.stderr is
    // Python code).
    if (c->cancel && c->cancel->load()) {
        const auto now = std::chrono::steady_clock::now();
        if (!raised_ || now - lastRaise_ >= std::chrono::milliseconds(500)) {
            raised_ = true;
            lastRaise_ = now;
            PyErr_SetString(PyExc_KeyboardInterrupt, "cancelled");
            return -1;
        }
    }
    return 0;
}

// Installs the trace hook for one run (the GIL held).
struct Traced {
    explicit Traced(const PythonRuntime::Control* c) {
        if (!c) return;
        control_ = c;
        lastPump_ = std::chrono::steady_clock::now();
        raised_ = false;
        PyEval_SetTrace(&traceHook, nullptr);
    }
    ~Traced() {
        if (!control_) return;
        PyEval_SetTrace(nullptr, nullptr);
        control_ = nullptr;
    }
    Traced(const Traced&) = delete;
    Traced& operator=(const Traced&) = delete;
};

}  // namespace
#endif

bool PythonRuntime::available() {
#if defined(TC_HAVE_PYTHON)
    return true;
#else
    return false;
#endif
}

QString PythonRuntime::version() {
#if defined(TC_HAVE_PYTHON)
    return QString::fromLatin1(PY_VERSION);
#else
    return {};
#endif
}

bool PythonRuntime::call(const std::function<bool()>& body, python::App* app, const Control* control) {
#if defined(TC_HAVE_PYTHON)
    start();
    const PyGILState_STATE gil = PyGILState_Ensure();
    python::setApp(app);
    ++running_;
    bool ok;
    {
        const Traced traced(control);
        ok = body();
    }
    --running_;
    PyErr_Clear();
    PyGILState_Release(gil);
    return ok;
#else
    (void)body, (void)control;
    if (app) app->write("Python isn't built into this app (TC_APP_PYTHON=OFF)\n", true);
    return false;
#endif
}

bool PythonRuntime::run(const QString& code, const QString& filename, python::App* app, const Control* control) {
#if defined(TC_HAVE_PYTHON)
    start();
    const PyGILState_STATE gil = PyGILState_Ensure();
    python::setApp(app);
    ++running_;
    std::optional<Traced> traced;
    traced.emplace(control);
    const QByteArray src = code.toUtf8(), name = filename.toUtf8();
    if (filename.endsWith(".py")) {
        PyObject* f = PyUnicode_FromString(name.constData());
        PyDict_SetItemString(mainDict, "__file__", f);
        Py_XDECREF(f);
    }
    bool ok = true;
    // A lone expression: evaluate and print its value (as the shell does); else run the code.
    PyObject* compiled = Py_CompileString(src.constData(), name.constData(), Py_eval_input);
    if (compiled) {
        PyObject* value = PyEval_EvalCode(compiled, mainDict, mainDict);
        if (!value) {
            PyErr_Print();
            ok = false;
        } else if (value != Py_None) {
            PyObject* builtins = PyEval_GetBuiltins();  // borrowed
            PyObject* print = PyDict_GetItemString(builtins, "print");
            PyObject* res = print ? PyObject_CallOneArg(print, value) : nullptr;
            if (!res) PyErr_Print();
            Py_XDECREF(res);
        }
        Py_XDECREF(value);
        Py_DECREF(compiled);
    } else {
        PyErr_Clear();
        compiled = Py_CompileString(src.constData(), name.constData(), Py_file_input);
        PyObject* value = compiled ? PyEval_EvalCode(compiled, mainDict, mainDict) : nullptr;
        if (!value) {
            PyErr_Print();
            ok = false;
        }
        Py_XDECREF(value);
        Py_XDECREF(compiled);
    }
    if (filename.endsWith(".py")) PyDict_DelItemString(mainDict, "__file__");
    traced.reset();  // with the GIL
    --running_;
    PyErr_Clear();
    PyGILState_Release(gil);
    return ok;
#else
    (void)code, (void)filename, (void)control;
    if (app) app->write("Python isn't built into this app (TC_APP_PYTHON=OFF)\n", true);
    return false;
#endif
}

QStringList PythonRuntime::completions(const QString& text) {
    QStringList out;
#if defined(TC_HAVE_PYTHON)
    if (running_ > 0 || text.isEmpty()) return out;
    start();
    const PyGILState_STATE gil = PyGILState_Ensure();
    // rlcompleter imports readline (libedit here) to install itself; the app has no terminal
    // prompt, so that import is blocked while it loads (a None in sys.modules fails it).
    PyObject* modules = PyImport_GetModuleDict();  // borrowed
    const bool block = !PyDict_GetItemString(modules, "rlcompleter") && !PyDict_GetItemString(modules, "readline");
    if (block) PyDict_SetItemString(modules, "readline", Py_None);
    PyObject* mod = PyImport_ImportModule("rlcompleter");
    if (block) PyDict_DelItemString(modules, "readline");
    PyObject* cls = mod ? PyObject_GetAttrString(mod, "Completer") : nullptr;
    PyObject* completer = cls ? PyObject_CallOneArg(cls, mainDict) : nullptr;
    const QByteArray t = text.toUtf8();
    for (int state = 0; completer && state < 1000; ++state) {
        PyObject* r = PyObject_CallMethod(completer, "complete", "si", t.constData(), state);
        if (!r || r == Py_None) {
            Py_XDECREF(r);
            break;
        }
        QString c = QString::fromUtf8(PyUnicode_AsUTF8(r));
        Py_DECREF(r);
        while (c.endsWith('(') || c.endsWith(' ') || c.endsWith(':')) c.chop(1);  // callables, keywords
        if (!c.isEmpty() && !out.contains(c)) out << c;
    }
    Py_XDECREF(completer);
    Py_XDECREF(cls);
    Py_XDECREF(mod);
    PyErr_Clear();
    PyGILState_Release(gil);
#else
    (void)text;
#endif
    return out;
}

namespace {

bool isIdent(QChar c) { return c.isLetterOrNumber() || c == '_'; }

// Python colouring: keywords, builtins, strings, numbers, comments, decorators.
class PythonHighlighter final : public QSyntaxHighlighter {
public:
    explicit PythonHighlighter(QTextDocument* doc) : QSyntaxHighlighter(doc) {
        auto fmt = [](const char* colour, bool bold = false) {
            QTextCharFormat f;
            f.setForeground(QColor(colour));
            if (bold) f.setFontWeight(QFont::Bold);
            return f;
        };
        const QStringList kw = {"and", "as", "assert", "break", "class", "continue", "def", "del", "elif", "else", "except",
                                "finally", "for", "from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not",
                                "or", "pass", "raise", "return", "try", "while", "with", "yield", "None", "True", "False"};
        rules_.push_back({QRegularExpression("\\b(" + kw.join('|') + ")\\b"), fmt("#c792ea", true)});
        rules_.push_back({QRegularExpression("\\b(print|len|range|enumerate|zip|list|dict|set|tuple|str|int|float|isinstance|sorted|min|max|abs|sum)\\b"),
                          fmt("#82aaff")});
        rules_.push_back({QRegularExpression("\\b[0-9]+(\\.[0-9]*)?([eE][-+]?[0-9]+)?\\b"), fmt("#f78c6c")});
        rules_.push_back({QRegularExpression("@\\w+"), fmt("#ffcb6b")});
        rules_.push_back({QRegularExpression("\"[^\"\\\\]*(\\\\.[^\"\\\\]*)*\"|'[^'\\\\]*(\\\\.[^'\\\\]*)*'"), fmt("#c3e88d")});
        rules_.push_back({QRegularExpression("#[^\n]*"), fmt("#697098")});
    }

protected:
    void highlightBlock(const QString& text) override {
        for (const Rule& r : rules_) {
            auto it = r.re.globalMatch(text);
            while (it.hasNext()) {
                const auto m = it.next();
                setFormat(int(m.capturedStart()), int(m.capturedLength()), r.format);
            }
        }
    }

private:
    struct Rule {
        QRegularExpression re;
        QTextCharFormat format;
    };
    std::vector<Rule> rules_;
};

}  // namespace

ScriptEditorPanel::ScriptEditorPanel(QWidget* parent) : QWidget(parent) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    auto* split = new QSplitter(Qt::Vertical);
    output_ = new QPlainTextEdit;
    output_->setObjectName("scriptOutput");
    output_->setReadOnly(true);
    output_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    output_->setMaximumBlockCount(20000);
    input_ = new PythonInput;
    input_->setPlaceholderText("import tech_comper as tc\ng = tc.app.graph()\n...   (Ctrl+Enter runs; the selection if there is one;\n"
                               "Ctrl+Space completes)");
    connect(input_, &PythonInput::runRequested, this, [this] {
        if (PythonRuntime::available()) Q_EMIT runRequested(code());
    });
    split->addWidget(output_);
    split->addWidget(input_);
    split->setStretchFactor(0, 1);
    split->setStretchFactor(1, 1);
    layout->addWidget(split, 1);
    auto* bar = new QHBoxLayout;
    auto* info = new QLabel(PythonRuntime::available() ? QString("Python %1 · tech_comper as tc · tc.app.graph()").arg(PythonRuntime::version())
                                                       : QString("Python isn't built into this app (TC_APP_PYTHON=OFF)"));
    info->setStyleSheet("color: #8a8f99;");
    bar->addWidget(info, 1);
    auto* clear = new QPushButton("Clear");
    auto* run = new QPushButton("Run");
    run->setObjectName("runScript");
    run->setToolTip("Run the script, or its selection (Ctrl+Enter)");
    run->setEnabled(PythonRuntime::available());
    bar->addWidget(clear);
    bar->addWidget(run);
    layout->addLayout(bar);
    connect(clear, &QPushButton::clicked, output_, &QPlainTextEdit::clear);
    connect(run, &QPushButton::clicked, this, [this] { Q_EMIT runRequested(code()); });
}

PythonInput::PythonInput(QWidget* parent) : QPlainTextEdit(parent) {
    setObjectName("scriptInput");
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    setTabStopDistance(4 * QFontMetricsF(font()).horizontalAdvance(' '));
    new PythonHighlighter(document());
    model_ = new QStringListModel(this);
    completer_ = new QCompleter(model_, this);
    completer_->setWidget(this);
    completer_->setCompletionMode(QCompleter::PopupCompletion);
    completer_->setCaseSensitivity(Qt::CaseSensitive);
    completer_->setModelSorting(QCompleter::CaseSensitivelySortedModel);
    completer_->setMaxVisibleItems(12);
    completer_->popup()->setObjectName("pythonCompletions");
    connect(completer_, qOverload<const QString&>(&QCompleter::activated), this, &PythonInput::insertCompletion);
}

QString PythonInput::expressionBeforeCursor() const {
    const QTextCursor c = textCursor();
    const QString line = c.block().text();
    int i = c.positionInBlock();
    const int end = i;
    while (i > 0 && (isIdent(line[i - 1]) || line[i - 1] == '.')) --i;
    if (i < end && line[i] == '.') return {};  // f().x, a[0].x, "s".x: an attribute of something Python must run first
    while (i < end && line[i].isDigit()) ++i;  // 3.5: no name starts there
    while (i < end && line[i] == '.') ++i;
    return line.mid(i, end - i);
}

void PythonInput::updateCompleter(bool force) {
    QAbstractItemView* popup = completer_->popup();
    const QString expr = expressionBeforeCursor();
    const int dot = int(expr.lastIndexOf('.'));
    const QString word = expr.mid(dot + 1);
    if (expr.isEmpty() || (!force && dot < 0 && word.size() < 2)) {
        popup->hide();
        return;
    }
    // Python's names for the expression (the namespace as the last run left it), then, for a plain
    // name, the text's own identifiers (code not run yet).
    QStringList names;
    for (const QString& c : PythonRuntime::completions(expr)) names << c.mid(dot + 1);
    if (dot < 0) {
        static const QRegularExpression ident("[A-Za-z_][A-Za-z0-9_]*");
        auto it = ident.globalMatch(toPlainText());
        while (it.hasNext()) {
            const QString n = it.next().captured();
            if (n.startsWith(word) && n != word && !names.contains(n)) names << n;
        }
    }
    names.removeAll(word);
    if (names.isEmpty()) {
        popup->hide();
        return;
    }
    names.sort(Qt::CaseSensitive);
    model_->setStringList(names);
    completer_->setCompletionPrefix(word);
    if (completer_->completionCount() == 0) {
        popup->hide();
        return;
    }
    popup->setCurrentIndex(completer_->completionModel()->index(0, 0));
    QRect r = cursorRect();
    r.setWidth(popup->sizeHintForColumn(0) + popup->verticalScrollBar()->sizeHint().width());
    completer_->complete(r);
}

void PythonInput::insertCompletion(const QString& name) {
    const QString expr = expressionBeforeCursor();
    const QString word = expr.mid(expr.lastIndexOf('.') + 1);
    if (!name.startsWith(word)) return;
    QTextCursor c = textCursor();
    c.insertText(name.mid(word.size()));
    setTextCursor(c);
    completer_->popup()->hide();
}

void PythonInput::keyPressEvent(QKeyEvent* e) {
    QAbstractItemView* popup = completer_->popup();
    const bool ctrl = e->modifiers() & Qt::ControlModifier;
    if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && ctrl) {
        popup->hide();
        e->accept();
        Q_EMIT runRequested();
        return;
    }
    if (popup->isVisible()) {
        switch (e->key()) {
        case Qt::Key_Return:
        case Qt::Key_Enter:
        case Qt::Key_Tab: {
            const QModelIndex i = popup->currentIndex();
            if (i.isValid()) insertCompletion(i.data(Qt::DisplayRole).toString());
            else popup->hide();
            e->accept();
            return;
        }
        case Qt::Key_Escape:
            popup->hide();
            e->accept();
            return;
        default: break;
        }
    }
    if (e->key() == Qt::Key_Space && ctrl) {
        updateCompleter(true);
        e->accept();
        return;
    }
    if (e->key() == Qt::Key_Tab && !ctrl) {  // four spaces
        insertPlainText("    ");
        e->accept();
        return;
    }
    QPlainTextEdit::keyPressEvent(e);
    const QString t = e->text();
    if (!t.isEmpty() && !ctrl && (isIdent(t[0]) || t[0] == '.')) updateCompleter(t[0] == '.');
    else if (popup->isVisible() && e->key() == Qt::Key_Backspace) updateCompleter(false);
    else if (!t.isEmpty()) popup->hide();
}

QString ScriptEditorPanel::code() const {
    const QString sel = input_->textCursor().selectedText();
    if (!sel.isEmpty()) return QString(sel).replace(QChar(0x2029), '\n');  // paragraph separators
    return input_->toPlainText();
}

void ScriptEditorPanel::append(const QString& text, bool error) {
    QTextCursor c(output_->document());
    c.movePosition(QTextCursor::End);
    QTextCharFormat f;
    f.setForeground(error ? QColor(235, 100, 90) : QColor(220, 220, 225));
    c.insertText(text, f);
    output_->verticalScrollBar()->setValue(output_->verticalScrollBar()->maximum());
}

void ScriptEditorPanel::echo(const QString& code, const QString& from) {
    QTextCursor c(output_->document());
    c.movePosition(QTextCursor::End);
    if (!output_->document()->isEmpty() && !output_->toPlainText().endsWith('\n')) c.insertText("\n");
    QTextCharFormat f;
    f.setForeground(QColor(120, 125, 140));
    QString shown = code;
    if (shown.count('\n') > 12) shown = shown.section('\n', 0, 11) + "\n...";
    c.insertText("# " + from + "\n" + shown + (shown.endsWith('\n') ? "" : "\n"), f);
    output_->verticalScrollBar()->setValue(output_->verticalScrollBar()->maximum());
}

}  // namespace tc::app
