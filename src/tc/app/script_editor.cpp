#include "tc/app/script_editor.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QCompleter>
#include <QFontDatabase>
#include <QHelpEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QToolButton>
#include <QVBoxLayout>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QSyntaxHighlighter>
#include <QTextBlock>
#include <QToolTip>

#include <algorithm>
#include <iterator>
#include <vector>

#include "tc/expr/color_math.h"
#include "tc/expr/compile.h"
#include "tc/expr/filters.h"
#include "tc/expr/camera.h"
#include "tc/expr/types.h"

namespace tc::app {

namespace {

const QStringList& keywords() {
    static const QStringList k = {"if", "else", "for", "while", "break", "continue", "return", "let", "true", "false", "param", "input", "optional", "inout", "struct", "output", "measure"};
    return k;
}
const QStringList& typeNames() {
    static const QStringList t = {"bool", "int", "float", "double", "vec2", "vec3", "vec4", "dvec2", "dvec3", "dvec4", "mat3", "dmat3", "mat4", "dmat4", "camera", "circle", "colorspace", "display", "path", "choice", "channel"};
    return t;
}
QStringList filterNames() {
    QStringList f;
    for (std::size_t i = 1; i < std::size(expr::kFilterNames); ++i) f << QString::fromUtf8(expr::kFilterNames[i].data(), int(expr::kFilterNames[i].size()));
    return f;
}
QStringList rotOrderNames() {  // and the colour keywords: bare words, coloured alike
    QStringList o;
    for (std::string_view n : expr::kRotOrderNames) o << QString::fromUtf8(n.data(), int(n.size()));
    for (std::string_view n : expr::kColorStandardNames) o << QString::fromUtf8(n.data(), int(n.size()));
    o << "forward" << "inverse";
    o << "butt" << "square" << "miter" << "bevel" << "evenodd" << "nonzero" << "linear" << "smooth" << "smoother";  // draw's caps and joins, fill's rules and falloffs (round: a function)
    o << "color" << "colour" << "hidden" << "tooltip";  // param hints
    return o;
}
QStringList functionNames() {
    QStringList f;
    for (std::string_view n : expr::kBuiltinFnNames)
        if (n.front() != '@') f << QString::fromUtf8(n.data(), int(n.size()));
    for (std::string_view n : expr::kColorOpNames) f << QString::fromUtf8(n.data(), int(n.size()));
    f << "hypot" << "write" << "color_transform" << "color_display" << "color_look";
    return f;
}
QStringList variableNames() {
    QStringList v;
    for (std::string_view n : expr::kBuiltinVarNames) v << QString::fromUtf8(n.data(), int(n.size()));
    v << "in" << "out";
    return v;
}

// `output int whites` as written (the text needn't compile).
const QRegularExpression& outputDecl() {
    static const QRegularExpression r(R"((?:^|[;}])\s*output\s+[A-Za-z_]\w*\s+([A-Za-z_]\w*))", QRegularExpression::MultilineOption);
    return r;
}
bool isIdentStart(QChar c) { return c.isLetter() || c == '_'; }
bool isIdentChar(QChar c) { return c.isLetterOrNumber() || c == '_'; }

QTextCharFormat charFormat(QColor colour, bool bold = false, bool italic = false) {
    QTextCharFormat f;
    f.setForeground(colour);
    if (bold) f.setFontWeight(QFont::Bold);
    f.setFontItalic(italic);
    return f;
}

}  // namespace

// Colours tokens line by line; block state 1 = inside a /* */ comment.
class ScriptHighlighter final : public QSyntaxHighlighter {
public:
    explicit ScriptHighlighter(QTextDocument* doc) : QSyntaxHighlighter(doc) {
        for (const QString& k : keywords()) kinds_.insert(k, Keyword);
        kinds_.remove("output");  // keywords only where they start something: declares()
        kinds_.remove("measure");
        for (const QString& t : typeNames()) kinds_.insert(t, TypeName);
        for (const QString& f : functionNames()) kinds_.insert(f, Function);
        for (const QString& v : variableNames()) kinds_.insert(v, Variable);
        for (const QString& f : filterNames()) kinds_.insert(f, FilterName);
        for (const QString& o : rotOrderNames()) kinds_.insert(o, FilterName);
    }

    void setNames(const QSet<QString>& inputs, const QSet<QString>& params, const QSet<QString>& functions, const QSet<QString>& structs = {}) {
        if (inputs == inputs_ && params == params_ && functions == functions_ && structs == structs_) return;
        inputs_ = inputs;
        params_ = params;
        functions_ = functions;
        structs_ = structs;
        rehighlight();
    }

    static const QTextCharFormat& formatOf(int kind) {
        static const QTextCharFormat f[] = {
            charFormat(QColor(198, 120, 221), true),         // Keyword
            charFormat(QColor(86, 182, 194)),                // TypeName
            charFormat(QColor(97, 175, 239)),                // Function
            charFormat(QColor(229, 192, 123)),               // Variable (x, y, frame, in, out ...)
            charFormat(QColor(209, 154, 102), false, true),  // FilterName
            charFormat(QColor(209, 154, 102)),               // Number
            charFormat(QColor(152, 195, 121)),               // String
            charFormat(QColor(115, 120, 130), false, true),  // Comment
            charFormat(QColor(224, 108, 117), true),         // Input
            charFormat(QColor(120, 200, 170), true),         // Param
        };
        return f[kind];
    }
    enum Kind { Keyword, TypeName, Function, Variable, FilterName, Number, String, Comment, Input, Param };

protected:
    void highlightBlock(const QString& text) override {
        const int n = int(text.size());
        int i = 0;
        setCurrentBlockState(0);
        if (previousBlockState() == 1) {  // continuing a /* */ comment
            const int end = int(text.indexOf("*/"));
            if (end < 0) {
                setFormat(0, n, formatOf(Comment));
                setCurrentBlockState(1);
                return;
            }
            setFormat(0, end + 2, formatOf(Comment));
            i = end + 2;
        }
        while (i < n) {
            const QChar c = text[i];
            if (c == '/' && i + 1 < n && text[i + 1] == '/') {
                setFormat(i, n - i, formatOf(Comment));
                return;
            }
            if (c == '/' && i + 1 < n && text[i + 1] == '*') {
                const int end = int(text.indexOf("*/", i + 2));
                if (end < 0) {
                    setFormat(i, n - i, formatOf(Comment));
                    setCurrentBlockState(1);
                    return;
                }
                setFormat(i, end + 2 - i, formatOf(Comment));
                i = end + 2;
                continue;
            }
            if (c == '"') {
                int j = i + 1;
                while (j < n && text[j] != '"') j += text[j] == '\\' ? 2 : 1;
                j = std::min(n, j + 1);
                setFormat(i, j - i, formatOf(String));
                i = j;
                continue;
            }
            if (c.isDigit() || (c == '.' && i + 1 < n && text[i + 1].isDigit())) {
                int j = i;
                while (j < n && (text[j].isLetterOrNumber() || text[j] == '.' ||
                                 ((text[j] == '+' || text[j] == '-') && (text[j - 1] == 'e' || text[j - 1] == 'E'))))
                    ++j;
                setFormat(i, j - i, formatOf(Number));
                i = j;
                continue;
            }
            if (isIdentStart(c)) {
                int j = i;
                while (j < n && isIdentChar(text[j])) ++j;
                const QString word = text.mid(i, j - i);
                // After a '.', a name is a channel or component (.rgb, .depth.Z): not coloured.
                const bool member = i > 0 && text[i - 1] == '.';
                if (!member) {
                    if (declares(text, i, word)) setFormat(i, j - i, formatOf(Keyword));
                    else if (inputs_.contains(word)) setFormat(i, j - i, formatOf(Input));
                    else if (params_.contains(word)) setFormat(i, j - i, formatOf(Param));
                    else if (functions_.contains(word)) setFormat(i, j - i, formatOf(Function));
                    else if (structs_.contains(word)) setFormat(i, j - i, formatOf(TypeName));
                    else if (auto it = kinds_.find(word); it != kinds_.end()) setFormat(i, j - i, formatOf(*it));
                }
                i = j;
                continue;
            }
            ++i;
        }
    }

private:
    // `output int n` and `measure {` start a declaration or block here; elsewhere they are names.
    static bool declares(const QString& text, int at, const QString& word) {
        static const QRegularExpression output(R"(\G\s+[A-Za-z_]\w*\s+[A-Za-z_])"), block(R"(\G\s*(\{|$|//|/\*))");
        if (word != "output" && word != "measure") return false;
        const QString before = text.left(at).trimmed();
        if (!before.isEmpty() && !before.endsWith(';') && !before.endsWith('}') && !before.endsWith("*/")) return false;
        return (word == "output" ? output : block).match(text, at + word.size()).hasMatch();
    }

    QHash<QString, int> kinds_;
    QSet<QString> inputs_, params_, functions_, structs_;
};

QString ScriptEditor::signature(const QString& name) {
    static const QHash<QString, QString> s = {
        {"sin", "sin(x)"}, {"cos", "cos(x)"}, {"tan", "tan(x)"}, {"sqrt", "sqrt(x)"}, {"exp", "exp(x)"}, {"log", "log(x)"},
        {"floor", "floor(x)"}, {"ceil", "ceil(x)"}, {"abs", "abs(x)"}, {"fract", "fract(x)  x - floor(x)"},
        {"sign", "sign(x)  -1, 0 or 1"}, {"atan2", "atan2(y, x)"}, {"pow", "pow(x, y)  also x ** y"}, {"min", "min(a, b)"},
        {"max", "max(a, b)"}, {"step", "step(edge, v)  v < edge ? 0 : 1"}, {"mod", "mod(a, b)  floored: the sign of b"},
        {"clamp", "clamp(v, lo, hi)"}, {"lerp", "lerp(a, b, t)  a + (b - a) * t;  lerp(a, b, c, d, t)  the line through (a, b), (c, d) at t"},
        {"fit", "fit(v, lo, hi, nlo, nhi)  v clamped to lo..hi, mapped to nlo..nhi"}, {"mix", "mix(a, b, t)  a + (b - a) * t"},
        {"smoothstep", "smoothstep(e0, e1, v)"}, {"dot", "dot(a, b)"}, {"cross", "cross(a, b)  vec3"},
        {"length", "length(v)"}, {"hypot", "hypot(v)  vec2 / vec3: sqrt(x*x + y*y [+ z*z])"}, {"normalize", "normalize(v)"}, {"transpose", "transpose(m)  mat3 / mat4"}, {"inverse", "inverse(m)  mat3 / mat4 (or color_display's direction)"},
        {"write", "write(px, py[, z], value[, weight][, filter])  scatter"},
        {"project", "project(cam, P)  world P -> dvec3(px, py, depth); cam@(f) at another frame"},
        {"unproject", "unproject(cam, px, py, depth)  pixel and depth -> world dvec3"},
        {"rotation", "rotation(angles[, order])  degrees -> mat3; orders xyz ... zxy (default), zyx"},
        {"connected", "connected(input)  true when it is connected: connected(matte), connected(plates[i])"},
        {"random", "random(a[, b, c, d])  [0, 1) from up to 4 numbers, e.g. random(x, y, frame, seed)"},
        {"noise", "noise(p[, seed])  gradient noise in about [-1, 1]; p: float, vec2 or vec3"},
        {"fbm", "fbm(p, octaves[, seed])  layered noise in about [-1, 1]"},
        {"worley", "worley(p[, seed])  distance to the nearest feature point (2D)"},
        {"curl", "curl(p[, seed])  2D curl of noise: divergence-free (2D)"},
        {"simplex", "simplex(p[, seed])  simplex noise in about [-1, 1]; p: vec2, vec3 or vec4"},
        {"simplex_fbm", "simplex_fbm(p, octaves[, seed])  layered simplex noise in about [-1, 1]"},
        {"color_transform", "color_transform(c, from, to)  OCIO: colorspaces as \"names\" or colorspace params; c vec3/vec4"},
        {"color_display", "color_display(c, display, view, forward|inverse[, colorspace])  OCIO display/view, from (or to) the working space; "
                          "or color_display(c, dv, forward|inverse[, colorspace]) with a `param display dv`"},
        {"color_look", "color_look(c, \"Look\", forward|inverse[, colorspace])  an OCIO look, in the working space (or the colorspace)"},
        {"color_cdl", "color_cdl(c, slope, offset, power, saturation)  ASC CDL (vec3 or numbers; Rec.709 luma)"},
        {"draw", "draw(p, width[, softness[, t0, t1]][, butt|square|round][, miter|bevel|round])  a path param's stroke coverage at "
                 "the pixel (t0..t1: part of its length, through its shapes; width may be taper(start, end))"},
        {"fill", "fill(p[, softness][, nonzero|evenodd])  a path param's fill coverage (open shapes closed by a line)"},
        {"path_distance", "path_distance(p[, pos])  distance to the path (negative inside when every shape is closed)"},
        {"path_at", "path_at(p, t[, shape])  vec2 at fraction t of the length (of all shapes end to end, or one)"},
        {"path_tangent", "path_tangent(p, t[, shape])  unit vec2 direction at fraction t"},
        {"path_length", "path_length(p[, shape])  the length in pixels (all shapes, or one); p.shapes: how many"},
        {"rgb_to_hsv", "rgb_to_hsv(c)  (h 0..1, s, v)"}, {"hsv_to_rgb", "hsv_to_rgb(hsv)"},
        {"rgb_to_hsl", "rgb_to_hsl(c)  (h 0..1, s, l)"}, {"hsl_to_rgb", "hsl_to_rgb(hsl)"},
        {"rgb_to_hsi", "rgb_to_hsi(c)  (h 0..1, s, i)"}, {"hsi_to_rgb", "hsi_to_rgb(hsi)"},
        {"rgb_to_cmy", "rgb_to_cmy(c)  1 - rgb"}, {"cmy_to_rgb", "cmy_to_rgb(cmy)"},
        {"rgb_to_xyz", "rgb_to_xyz(c)  CIE XYZ D65 from the working space"}, {"xyz_to_rgb", "xyz_to_rgb(xyz)  to the working space"},
        {"rgb_to_yxy", "rgb_to_yxy(c)  (Y, x, y)"}, {"yxy_to_rgb", "yxy_to_rgb(Yxy)"},
        {"rgb_to_lab", "rgb_to_lab(c)  CIE L*a*b* (D65; L 0..100)"}, {"lab_to_rgb", "lab_to_rgb(lab)"},
        {"rgb_to_lch", "rgb_to_lch(c)  (L, C, h degrees) of Lab"}, {"lch_to_rgb", "lch_to_rgb(lch)"},
        {"rgb_to_luv", "rgb_to_luv(c)  CIE L*u*v* (D65)"}, {"luv_to_rgb", "luv_to_rgb(luv)"},
        {"rgb_to_lchuv", "rgb_to_lchuv(c)  (L, C, h degrees) of Luv"}, {"lchuv_to_rgb", "lchuv_to_rgb(lch)"},
        {"rgb_to_oklab", "rgb_to_oklab(c)  Oklab (L 0..1)"}, {"oklab_to_rgb", "oklab_to_rgb(lab)"},
        {"rgb_to_oklch", "rgb_to_oklch(c)  (L, C, h degrees) of Oklab"}, {"oklch_to_rgb", "oklch_to_rgb(lch)"},
        {"rgb_to_ycbcr", "rgb_to_ycbcr(c[, rec601|rec709|rec2020])  video range, normalised; default rec709"},
        {"ycbcr_to_rgb", "ycbcr_to_rgb(ycbcr[, standard])"},
        {"rgb_to_ypbpr", "rgb_to_ypbpr(c[, rec601|rec709|rec2020])  Y 0..1, Pb/Pr -0.5..0.5"},
        {"ypbpr_to_rgb", "ypbpr_to_rgb(ypbpr[, standard])"},
        {"rgb_to_ictcp", "rgb_to_ictcp(c)  ICtCp (BT.2100; 1.0 = 100 nits)"}, {"ictcp_to_rgb", "ictcp_to_rgb(ictcp)"},
        {"rgb_to_uvprime", "rgb_to_uvprime(c)  (Y, u', v') CIE 1976"}, {"uvprime_to_rgb", "uvprime_to_rgb(yuvp)"},
        {"rgb_to_yiq", "rgb_to_yiq(c)  NTSC YIQ"}, {"yiq_to_rgb", "yiq_to_rgb(yiq)"},
        {"rgb_to_yuv", "rgb_to_yuv(c)  analogue YUV (BT.470)"}, {"yuv_to_rgb", "yuv_to_rgb(yuv)"},
    };
    return s.value(name);
}

ScriptEditor::ScriptEditor(QWidget* parent) : QPlainTextEdit(parent) {
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    setLineWrapMode(QPlainTextEdit::NoWrap);
    setTabStopDistance(4 * fontMetrics().horizontalAdvance(' '));
    highlighter_ = new ScriptHighlighter(document());

    model_ = new QStandardItemModel(this);
    completer_ = new QCompleter(model_, this);
    completer_->setWidget(this);
    completer_->setCompletionMode(QCompleter::PopupCompletion);
    completer_->setCaseSensitivity(Qt::CaseSensitive);
    completer_->setCompletionRole(Qt::UserRole);  // the name; the popup shows the signature
    completer_->setMaxVisibleItems(12);
    connect(completer_, qOverload<const QString&>(&QCompleter::activated), this, &ScriptEditor::insertCompletion);
    rebuildModel();

    // Signature help: a tooltip-like label above the line.
    sigLabel_ = new QLabel(this, Qt::ToolTip | Qt::FramelessWindowHint);
    sigLabel_->setObjectName("signatureHelp");
    sigLabel_->setTextFormat(Qt::RichText);
    sigLabel_->setFont(font());
    sigLabel_->setMargin(4);
    sigLabel_->setStyleSheet("QLabel { background: #2b2d33; color: #d8dae0; border: 1px solid #5a5e68; }");
    sigLabel_->hide();
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, &ScriptEditor::updateSignatureHelp);

    // Find/replace bar, inside the editor's frame under the text (viewport margin).
    findBar_ = new QWidget(this);
    findBar_->setObjectName("findBar");
    findBar_->setAutoFillBackground(true);
    auto* bl = new QVBoxLayout(findBar_);
    bl->setContentsMargins(4, 3, 4, 3);
    bl->setSpacing(3);
    auto* findRow = new QHBoxLayout;
    findEdit_ = new QLineEdit;
    findEdit_->setObjectName("find");
    findEdit_->setPlaceholderText("Find");
    auto tool = [&](const QString& text, const QString& tip) {
        auto* b = new QToolButton;
        b->setText(text);
        b->setToolTip(tip);
        b->setAutoRaise(true);
        return b;
    };
    QToolButton* prev = tool("\u2191", "Previous match (Shift+Enter, Shift+F3)");
    QToolButton* next = tool("\u2193", "Next match (Enter, F3)");
    caseBox_ = new QCheckBox("Aa");
    caseBox_->setObjectName("matchCase");
    caseBox_->setToolTip("Match case");
    wordBox_ = new QCheckBox("Word");
    wordBox_->setObjectName("wholeWord");
    wordBox_->setToolTip("Whole words only");
    countLabel_ = new QLabel;
    countLabel_->setObjectName("findCount");
    QToolButton* close = tool("\u2715", "Close (Escape)");
    findRow->addWidget(findEdit_, 1);
    findRow->addWidget(prev);
    findRow->addWidget(next);
    findRow->addWidget(caseBox_);
    findRow->addWidget(wordBox_);
    findRow->addWidget(countLabel_);
    findRow->addWidget(close);
    bl->addLayout(findRow);
    replaceRow_ = new QWidget;
    auto* rl = new QHBoxLayout(replaceRow_);
    rl->setContentsMargins(0, 0, 0, 0);
    replaceEdit_ = new QLineEdit;
    replaceEdit_->setObjectName("replace");
    replaceEdit_->setPlaceholderText("Replace");
    auto* replaceOne = new QPushButton("Replace");
    auto* replaceEvery = new QPushButton("Replace all");
    replaceOne->setObjectName("replaceOne");
    replaceEvery->setObjectName("replaceAll");
    rl->addWidget(replaceEdit_, 1);
    rl->addWidget(replaceOne);
    rl->addWidget(replaceEvery);
    bl->addWidget(replaceRow_);
    findBar_->hide();
    findEdit_->installEventFilter(this);
    replaceEdit_->installEventFilter(this);
    connect(findEdit_, &QLineEdit::textEdited, this, [this] {
        // As you type: the first match from where the selection starts.
        QTextCursor c = textCursor();
        c.setPosition(c.selectionStart());
        setTextCursor(c);
        updateMatches();
        if (!findEdit_->text().isEmpty()) findNext();
    });
    connect(caseBox_, &QCheckBox::toggled, this, &ScriptEditor::updateMatches);
    connect(wordBox_, &QCheckBox::toggled, this, &ScriptEditor::updateMatches);
    connect(prev, &QToolButton::clicked, this, [this] { findNext(true); });
    connect(next, &QToolButton::clicked, this, [this] { findNext(false); });
    connect(close, &QToolButton::clicked, this, &ScriptEditor::hideFind);
    connect(replaceOne, &QPushButton::clicked, this, &ScriptEditor::replaceCurrent);
    connect(replaceEvery, &QPushButton::clicked, this, &ScriptEditor::replaceAll);
    connect(this, &QPlainTextEdit::textChanged, this, [this] {
        if (findVisible()) updateMatches();
    });
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, [this] {
        if (findVisible()) updateSelections();
    });
    setMouseTracking(true);
    viewport()->setMouseTracking(true);

    checkTimer_.setSingleShot(true);
    checkTimer_.setInterval(250);
    connect(&checkTimer_, &QTimer::timeout, this, &ScriptEditor::checkNow);
    connect(this, &QPlainTextEdit::textChanged, this, &ScriptEditor::scheduleCheck);
}

ScriptEditor::~ScriptEditor() = default;

void ScriptEditor::setHost(const expr::HostInterface& host) {
    host_ = host;
    checkNow();
}

void ScriptEditor::scheduleCheck() { checkTimer_.start(); }

void ScriptEditor::checkNow() {
    checkTimer_.stop();
    const std::string src = toPlainText().toStdString();
    const expr::CompileResult r = expr::compile(src, host_, {.jit = false});
    diags_ = r.diagnostics;
    compiles_ = r.ok();
    scatter_ = r.ok() && r.program->host.kind == expr::KernelKind::Splat;
    inputs_.clear();
    params_.clear();
    outputs_.clear();
    if (r.ok()) {
        for (const std::string& in : r.program->function.inputNames)
            if (in.find('[') == std::string::npos) inputs_.insert(QString::fromStdString(in));
        for (const auto& a : r.program->inputArrays) inputs_.insert(QString::fromStdString(a.name));
        for (const expr::ParamInfo& p : r.program->params) params_.insert(QString::fromStdString(p.name));
        for (const expr::OutputInfo& o : r.program->outputParams) outputs_.insert(QString::fromStdString(o.name));
        functions_.clear();
        for (const auto& [name, sig] : r.program->functions) functions_.insert(QString::fromStdString(name), QString::fromStdString(sig));
    } else {
        // The declarations as written (`input a, b;`, `param float gain ...`), so names keep their
        // colour while the script has an error elsewhere.
        static const QRegularExpression inputDecl(R"(\binput\s+([A-Za-z_][\w\s,\[\]]*);)");
        static const QRegularExpression paramDecl(R"(\bparam\s+[A-Za-z_]\w*\s+([A-Za-z_]\w*))");
        const QString text = toPlainText();
        for (auto it = inputDecl.globalMatch(text); it.hasNext();)
            for (QString n : it.next().captured(1).split(',', Qt::SkipEmptyParts)) inputs_.insert(n.remove('[').remove(']').trimmed());
        for (auto it = paramDecl.globalMatch(text); it.hasNext();) params_.insert(it.next().captured(1));
        for (auto it = outputDecl().globalMatch(text); it.hasNext();) outputs_.insert(it.next().captured(1));
        // Function definitions as written (signature help, go to), `type name(params) {`.
        static const QRegularExpression fnDecl(
            R"(^[ \t]*((?:void|bool|int|float|double|d?vec[234]|d?mat[34])\s+([A-Za-z_]\w*)\s*\([^)]*\))\s*\{)",
            QRegularExpression::MultilineOption);
        functions_.clear();
        for (auto it = fnDecl.globalMatch(text); it.hasNext();) {
            const auto m = it.next();
            functions_.insert(m.captured(2), m.captured(1).simplified());
        }
        for (const std::string& in : host_.inputs) inputs_.insert(QString::fromStdString(in));
    }
    const QList<QString> fnNames = functions_.keys();
    // Struct names (`struct Hit {`), coloured as types whether or not the script compiles.
    static const QRegularExpression structDecl(R"(\bstruct\s+([A-Za-z_]\w*))");
    QSet<QString> structs;
    for (auto it = structDecl.globalMatch(toPlainText()); it.hasNext();) structs.insert(it.next().captured(1));
    highlighter_->setNames(inputs_, params_ + outputs_, QSet<QString>(fnNames.begin(), fnNames.end()), structs);
    // Locals: the other identifiers in the text.
    QSet<QString> seen;
    locals_.clear();
    const QString text = toPlainText();
    for (int i = 0; i < text.size();) {
        if (!isIdentStart(text[i]) || (i > 0 && (isIdentChar(text[i - 1]) || text[i - 1] == '.'))) {
            ++i;
            continue;
        }
        int j = i;
        while (j < text.size() && isIdentChar(text[j])) ++j;
        const QString w = text.mid(i, j - i);
        if (w.size() >= 2 && !seen.contains(w)) {
            seen.insert(w);
            locals_ << w;
        }
        i = j;
    }
    rebuildModel();
    showUnderlines();
    Q_EMIT checked();
}

std::pair<int, int> ScriptEditor::rangeOf(const expr::Diagnostic& d) const {
    const QTextBlock block = document()->findBlockByNumber(std::max(0, d.line - 1));
    if (!block.isValid()) return {std::max(0, document()->characterCount() - 2), std::max(0, document()->characterCount() - 1)};
    // Columns count bytes (UTF-8): convert to characters.
    const QString line = block.text();
    const QByteArray utf8 = line.toUtf8();
    const int col = int(QString::fromUtf8(utf8.left(std::max(0, d.column - 1))).size());
    int start = std::min(col, int(line.size()));
    int end = start;
    while (end < line.size() && (isIdentChar(line[end]) || line[end] == '.')) ++end;  // the word there
    if (end == start) end = start + 1;  // one character (also past the end of the line)
    if (start >= int(line.size()) && start > 0) start = int(line.size()) - 1, end = int(line.size());
    return {block.position() + start, block.position() + std::max(end, start + 1)};
}

void ScriptEditor::showUnderlines() {
    QList<QTextEdit::ExtraSelection> sel;
    for (const expr::Diagnostic& d : diags_) {
        const auto [a, b] = rangeOf(d);
        QTextEdit::ExtraSelection s;
        s.cursor = QTextCursor(document());
        s.cursor.setPosition(a);
        s.cursor.setPosition(std::min(b, document()->characterCount() - 1), QTextCursor::KeepAnchor);
        s.format.setUnderlineStyle(QTextCharFormat::WaveUnderline);
        s.format.setUnderlineColor(d.severity == expr::Diagnostic::Severity::Error ? QColor(235, 90, 80) : QColor(230, 190, 90));
        sel << s;
    }
    diagSel_ = sel;
    updateSelections();
}

void ScriptEditor::updateSelections() {
    QList<QTextEdit::ExtraSelection> all = diagSel_;
    if (findVisible()) {
        const QTextCursor cur = textCursor();
        for (const auto& [a, b] : matches_) {
            QTextEdit::ExtraSelection s;
            s.cursor = QTextCursor(document());
            s.cursor.setPosition(a);
            s.cursor.setPosition(b, QTextCursor::KeepAnchor);
            const bool current = cur.selectionStart() == a && cur.selectionEnd() == b;
            s.format.setBackground(current ? QColor(160, 120, 40) : QColor(90, 80, 45));
            all << s;
        }
    }
    all << linkSel_;
    setExtraSelections(all);
}

QString ScriptEditor::diagnosticAt(int pos) const {
    QStringList msgs;
    for (const expr::Diagnostic& d : diags_) {
        const auto [a, b] = rangeOf(d);
        if (pos >= a && pos < b) msgs << QString::fromStdString(d.message);
    }
    return msgs.join("\n");
}

bool ScriptEditor::event(QEvent* e) {
    if (e->type() == QEvent::ShortcutOverride) {
        // Our keys before any window shortcut.
        auto* k = static_cast<QKeyEvent*>(e);
        const bool ctrl = k->modifiers() & Qt::ControlModifier;
        if ((ctrl && (k->key() == Qt::Key_F || k->key() == Qt::Key_H)) || k->key() == Qt::Key_F3 || k->key() == Qt::Key_F12 ||
            (k->key() == Qt::Key_Escape && (sigLabel_->isVisible() || findVisible()))) {
            e->accept();
            return true;
        }
    }
    if (e->type() == QEvent::ToolTip) {
        auto* help = static_cast<QHelpEvent*>(e);
        const QTextCursor c = cursorForPosition(viewport()->mapFrom(this, help->pos()));
        QString tip = diagnosticAt(c.position());
        if (tip.isEmpty()) {  // a built-in function: its signature
            QTextCursor w = c;
            w.select(QTextCursor::WordUnderCursor);
            tip = functions_.value(w.selectedText(), signature(w.selectedText()));
        }
        if (tip.isEmpty()) QToolTip::hideText();
        else QToolTip::showText(help->globalPos(), tip, this);
        return true;
    }
    return QPlainTextEdit::event(e);
}

void ScriptEditor::rebuildModel() {
    QStringList names;
    QHash<QString, QString> label;
    auto add = [&](const QStringList& list, const QString& what) {
        for (const QString& n : list)
            if (!label.contains(n)) {
                names << n;
                const QString sig = signature(n);
                label.insert(n, sig.isEmpty() ? QString("%1   %2").arg(n, what) : sig);
            }
    };
    QStringList ins(inputs_.begin(), inputs_.end()), ps(params_.begin(), params_.end());
    ins.sort();
    ps.sort();
    add(ins, "input");
    add(ps, "param");
    QStringList os(outputs_.begin(), outputs_.end());
    os.sort();
    add(os, "output");
    for (auto it = functions_.begin(); it != functions_.end(); ++it)
        if (!label.contains(it.key())) {
            names << it.key();
            label.insert(it.key(), it.value());
        }
    add(functionNames(), "function");
    add(variableNames(), "built-in");
    add(keywords(), "keyword");
    add(typeNames(), "type");
    add(filterNames(), "filter");
    add(rotOrderNames(), "rotation order");
    add(locals_, "");
    std::sort(names.begin(), names.end());
    model_->clear();
    for (const QString& n : names) {
        auto* item = new QStandardItem(label.value(n));
        item->setData(n, Qt::UserRole);
        model_->appendRow(item);
    }
}

QStringList ScriptEditor::completions(const QString& prefix) const {
    QStringList out;
    for (int r = 0; r < model_->rowCount(); ++r) {
        const QString n = model_->item(r)->data(Qt::UserRole).toString();
        if (n.startsWith(prefix) && n != prefix) out << n;
    }
    return out;
}

QString ScriptEditor::wordBeforeCursor() const {
    const QTextCursor c = textCursor();
    const QString line = c.block().text();
    int i = c.positionInBlock();
    const int end = i;
    while (i > 0 && isIdentChar(line[i - 1])) --i;
    if (i > 0 && line[i - 1] == '.') return {};  // a channel or component: no completion
    if (i < end && !isIdentStart(line[i])) return {};  // a number
    return line.mid(i, end - i);
}

void ScriptEditor::updateCompleter(bool force) {
    const QString prefix = wordBeforeCursor();
    if (!force && prefix.size() < 2) {
        completer_->popup()->hide();
        return;
    }
    if (prefix != completer_->completionPrefix()) completer_->setCompletionPrefix(prefix);
    // Nothing to offer, or the word is already complete and the only match.
    const QStringList matches = completions(prefix);
    if (matches.isEmpty()) {
        completer_->popup()->hide();
        return;
    }
    completer_->popup()->setCurrentIndex(completer_->completionModel()->index(0, 0));
    QRect r = cursorRect();
    r.setWidth(completer_->popup()->sizeHintForColumn(0) + completer_->popup()->verticalScrollBar()->sizeHint().width());
    completer_->complete(r);
}

void ScriptEditor::insertCompletion(const QString& name) {
    const QString prefix = wordBeforeCursor();
    if (!name.startsWith(prefix)) return;
    QTextCursor c = textCursor();
    c.insertText(name.mid(prefix.size()));
    setTextCursor(c);
    completer_->popup()->hide();
}

void ScriptEditor::keyPressEvent(QKeyEvent* e) {
    QAbstractItemView* popup = completer_->popup();
    const bool ctrl = e->modifiers() & Qt::ControlModifier, shift = e->modifiers() & Qt::ShiftModifier;
    if (ctrl && (e->key() == Qt::Key_F || e->key() == Qt::Key_H)) {
        showFind(e->key() == Qt::Key_H);
        e->accept();
        return;
    }
    if (e->key() == Qt::Key_F3) {
        if (!findEdit_->text().isEmpty()) findNext(shift);
        e->accept();
        return;
    }
    if (e->key() == Qt::Key_F12) {
        goToDefinition(textCursor().position());
        e->accept();
        return;
    }
    if (e->key() == Qt::Key_Control) setLink(cursorForPosition(viewport()->mapFromGlobal(QCursor::pos())).position());
    if (e->key() == Qt::Key_Escape && !popup->isVisible()) {
        if (sigLabel_->isVisible()) {
            if (const auto call = callAt(textCursor().position())) sigDismissedAt_ = call->open;
            sigLabel_->hide();
            e->accept();
            return;
        }
        if (findVisible()) {
            hideFind();
            e->accept();
            return;
        }
    }
    if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && (e->modifiers() & Qt::ControlModifier)) {
        popup->hide();
        e->accept();
        Q_EMIT applyRequested();
        return;
    }
    if (popup->isVisible()) {
        switch (e->key()) {
        case Qt::Key_Return:
        case Qt::Key_Enter:
        case Qt::Key_Tab: {
            const QModelIndex i = popup->currentIndex();
            if (i.isValid()) insertCompletion(i.data(Qt::UserRole).toString());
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
    if (e->key() == Qt::Key_Space && (e->modifiers() & Qt::ControlModifier)) {
        updateCompleter(true);
        e->accept();
        return;
    }
    QPlainTextEdit::keyPressEvent(e);
    const QString t = e->text();
    if (!t.isEmpty() && isIdentChar(t[0]) && !(e->modifiers() & Qt::ControlModifier)) updateCompleter(false);
    else if (popup->isVisible() && (e->key() == Qt::Key_Backspace)) updateCompleter(false);
    else if (!t.isEmpty()) popup->hide();
}

namespace {

// Constructors and the forms the signature table doesn't list.
QString constructorSignature(const QString& name) {
    static const QHash<QString, QString> s = {
        {"vec2", "vec2(x, y);  vec2(v)"}, {"vec3", "vec3(x, y, z);  vec3(v2, z);  vec3(v)"},
        {"vec4", "vec4(x, y, z, w);  vec4(v3, w);  vec4(v)"}, {"dvec2", "dvec2(x, y);  dvec2(v)"},
        {"dvec3", "dvec3(x, y, z);  dvec3(v2, z);  dvec3(v)"}, {"dvec4", "dvec4(x, y, z, w);  dvec4(v3, w);  dvec4(v)"},
        {"mat3", "mat3(row0, row1, row2);  mat3(m00, m01, m02, m10, m11, m12, m20, m21, m22)"},
        {"dmat3", "dmat3(row0, row1, row2);  dmat3(9 numbers)"},
        {"mat4", "mat4(row0, row1, row2, row3);  mat4(16 numbers)"}, {"dmat4", "dmat4(row0, row1, row2, row3);  dmat4(16 numbers)"},
        {"int", "int(x)  saturating, NaN -> 0"}, {"float", "float(x)"}, {"double", "double(x)"}, {"bool", "bool(x)"},
    };
    return s.value(name);
}

// The arguments of a signature line "name(a, b[, c])  note": [start, end) of each, at depth 1.
std::vector<std::pair<int, int>> argumentSpans(const QString& line) {
    std::vector<std::pair<int, int>> out;
    const int open = int(line.indexOf('('));
    if (open < 0) return out;
    int depth = 0, start = open + 1;
    for (int i = open; i < line.size(); ++i) {
        const QChar c = line[i];
        if (c == '(') {
            ++depth;
        } else if (c == ')') {
            if (--depth == 0) {
                if (i > start || !out.empty()) out.emplace_back(start, i);
                break;
            }
        } else if (c == ',' && depth == 1) {
            out.emplace_back(start, i);
            start = i + 1;
        }
    }
    for (auto& [a, b] : out)  // without the spaces around
        while (a < b && line[a].isSpace()) ++a;
    return out;
}

const QStringList& declarationTypes() {
    static const QStringList t = {"void", "let", "bool", "int", "float", "double", "vec2", "vec3", "vec4", "dvec2", "dvec3", "dvec4",
                                  "mat3", "dmat3", "mat4", "dmat4"};
    return t;
}

}  // namespace

QString ScriptEditor::code() const {
    QString t = toPlainText();
    const int n = int(t.size());
    for (int i = 0; i < n;) {
        if (t[i] == '/' && i + 1 < n && t[i + 1] == '/') {
            while (i < n && t[i] != '\n') t[i++] = ' ';
        } else if (t[i] == '/' && i + 1 < n && t[i + 1] == '*') {
            t[i] = t[i + 1] = ' ';
            i += 2;
            while (i < n && !(t[i] == '*' && i + 1 < n && t[i + 1] == '/')) {
                if (t[i] != '\n') t[i] = ' ';
                ++i;
            }
            if (i < n) t[i] = t[i + 1] = ' ', i += 2;
        } else if (t[i] == '"') {
            t[i++] = ' ';
            while (i < n && t[i] != '"' && t[i] != '\n') {
                if (t[i] == '\\' && i + 1 < n) t[i++] = ' ';
                t[i++] = ' ';
            }
            if (i < n && t[i] == '"') t[i++] = ' ';
        } else {
            ++i;
        }
    }
    return t;
}

std::optional<ScriptEditor::CallInfo> ScriptEditor::callAt(int pos) const {
    const QString t = code();
    pos = std::clamp(pos, 0, int(t.size()));
    struct Open {
        QChar c;
        int at, commas;
    };
    std::vector<Open> stack;
    for (int i = 0; i < pos; ++i) {
        const QChar c = t[i];
        if (c == '(' || c == '[' || c == '{') stack.push_back({c, i, 0});
        else if ((c == ')' || c == ']' || c == '}') && !stack.empty()) stack.pop_back();
        else if (c == ',' && !stack.empty()) ++stack.back().commas;
    }
    static const QStringList notCalls = {"if", "for", "while", "return"};
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        if (it->c == '{') break;  // a block: no call around it
        if (it->c != '(') continue;
        // The name before '(' (or before `name[...]`, an input array element).
        int j = it->at - 1;
        while (j >= 0 && t[j].isSpace()) --j;
        if (j >= 0 && t[j] == ']') {
            int depth = 0;
            for (; j >= 0; --j) {
                if (t[j] == ']') ++depth;
                else if (t[j] == '[' && --depth == 0) break;
            }
            --j;
            while (j >= 0 && t[j].isSpace()) --j;
        }
        const int end = j + 1;
        while (j >= 0 && isIdentChar(t[j])) --j;
        const QString name = t.mid(j + 1, end - j - 1);
        if (name.isEmpty() || !isIdentStart(name[0]) || notCalls.contains(name)) continue;  // `(a + b)`, `if (`, `cam@(f)`
        QString sig = functions_.value(name);
        if (sig.isEmpty() && inputs_.contains(name))
            sig = name + "(x, y[, frame][, filter])  int positions read the pixel; real ones filter (default bilinear)";
        if (sig.isEmpty()) sig = signature(name);
        if (sig.isEmpty()) sig = constructorSignature(name);
        if (sig.isEmpty()) continue;
        CallInfo info;
        info.name = name;
        info.open = it->at;
        info.argument = it->commas;
        for (const QString& line : sig.split(";  ")) info.lines << line.trimmed();
        return info;
    }
    return std::nullopt;
}

void ScriptEditor::updateSignatureHelp() {
    const auto call = hasFocus() || sigLabel_->isVisible() ? callAt(textCursor().position()) : std::nullopt;
    if (!call || call->open == sigDismissedAt_) {
        if (!call) sigDismissedAt_ = -1;
        sigLabel_->hide();
        return;
    }
    QStringList html;
    for (const QString& line : call->lines) {
        const auto spans = argumentSpans(line);
        QString h;
        int last = 0;
        if (call->argument < int(spans.size())) {
            const auto [a, b] = spans[static_cast<std::size_t>(call->argument)];
            h = line.left(a).toHtmlEscaped() + "<b><u>" + line.mid(a, b - a).toHtmlEscaped() + "</u></b>";
            last = b;
        }
        const QString rest = line.mid(last);
        // The note after the signature, dimmer.
        const int note = int(rest.indexOf("  "));
        if (note >= 0) h += rest.left(note).toHtmlEscaped() + "<span style='color:#9097a3'>" + rest.mid(note).toHtmlEscaped() + "</span>";
        else h += rest.toHtmlEscaped();
        html << h;
    }
    sigLabel_->setText("<span style='white-space:pre'>" + html.join("<br>") + "</span>");
    sigLabel_->adjustSize();
    // Above the line of the call's '(' (or the cursor's line if it is lower).
    QTextCursor at(document());
    at.setPosition(call->open);
    const QRect r = cursorRect(at), cur = cursorRect();
    const QPoint p = viewport()->mapToGlobal(QPoint(std::max(0, r.left() - 8), std::min(r.top(), cur.top()) - sigLabel_->height() - 2));
    sigLabel_->move(p);
    sigLabel_->show();
    sigLabel_->raise();
}

void ScriptEditor::focusOutEvent(QFocusEvent* e) {
    sigLabel_->hide();
    setLink(-1);
    QPlainTextEdit::focusOutEvent(e);
}

// --- find / replace ---

bool ScriptEditor::findVisible() const { return findBar_ && !findBar_->isHidden(); }

QTextDocument::FindFlags ScriptEditor::findFlags() const {
    QTextDocument::FindFlags f;
    if (caseBox_->isChecked()) f |= QTextDocument::FindCaseSensitively;
    if (wordBox_->isChecked()) f |= QTextDocument::FindWholeWords;
    return f;
}

void ScriptEditor::layoutFindBar() {
    if (!findVisible()) {
        setViewportMargins(0, 0, 0, 0);
        return;
    }
    const int h = findBar_->sizeHint().height();
    setViewportMargins(0, 0, 0, h);
    const QRect cr = contentsRect();
    findBar_->setGeometry(cr.left(), cr.bottom() + 1 - h, cr.width(), h);
}

void ScriptEditor::resizeEvent(QResizeEvent* e) {
    QPlainTextEdit::resizeEvent(e);
    layoutFindBar();
}

void ScriptEditor::showFind(bool withReplace) {
    const QString sel = textCursor().selectedText();
    if (!sel.isEmpty() && !sel.contains(QChar::ParagraphSeparator)) findEdit_->setText(sel);
    replaceRow_->setVisible(withReplace);
    findBar_->show();
    layoutFindBar();
    updateMatches();
    if (withReplace && !findEdit_->text().isEmpty()) replaceEdit_->setFocus();
    else findEdit_->setFocus();
    findEdit_->selectAll();
}

void ScriptEditor::hideFind() {
    findBar_->hide();
    layoutFindBar();
    matches_.clear();
    updateSelections();
    setFocus();
}

void ScriptEditor::setFindText(const QString& text) {
    findEdit_->setText(text);
    updateMatches();
}

void ScriptEditor::setFindOptions(bool matchCase, bool wholeWord) {
    caseBox_->setChecked(matchCase);
    wordBox_->setChecked(wholeWord);
    updateMatches();
}

void ScriptEditor::setReplaceText(const QString& text) { replaceEdit_->setText(text); }

void ScriptEditor::updateMatches() {
    matches_.clear();
    const QString text = findEdit_->text();
    if (!text.isEmpty()) {
        QTextCursor c(document());
        constexpr std::size_t kMax = 10000;
        while (matches_.size() < kMax) {
            c = document()->find(text, c, findFlags());
            if (c.isNull()) break;
            matches_.emplace_back(c.selectionStart(), c.selectionEnd());
        }
    }
    countLabel_->setText(text.isEmpty() ? QString() : matches_.empty() ? QString("no matches") : QString("%1 found").arg(matches_.size()));
    updateSelections();
}

bool ScriptEditor::findNext(bool backward) {
    const QString text = findEdit_->text();
    if (text.isEmpty()) return false;
    QTextDocument::FindFlags f = findFlags();
    if (backward) f |= QTextDocument::FindBackward;
    QTextCursor c = document()->find(text, textCursor(), f);
    if (c.isNull()) {  // wrap
        QTextCursor from(document());
        if (backward) from.movePosition(QTextCursor::End);
        c = document()->find(text, from, f);
    }
    if (c.isNull()) {
        updateSelections();
        return false;
    }
    setTextCursor(c);
    ensureCursorVisible();
    updateSelections();
    return true;
}

bool ScriptEditor::replaceCurrent() {
    const QString text = findEdit_->text();
    if (text.isEmpty()) return false;
    QTextCursor c = textCursor();
    const bool selected = std::any_of(matches_.begin(), matches_.end(), [&](const std::pair<int, int>& m) {
        return m.first == c.selectionStart() && m.second == c.selectionEnd();
    });
    if (selected) {
        c.insertText(replaceEdit_->text());
        setTextCursor(c);
    }
    findNext();
    return selected;
}

int ScriptEditor::replaceAll() {
    const QString text = findEdit_->text();
    if (text.isEmpty()) return 0;
    int n = 0;
    QTextCursor edit(document());
    edit.beginEditBlock();  // one undo step
    QTextCursor c(document());
    while (true) {
        c = document()->find(text, c, findFlags());
        if (c.isNull()) break;
        c.insertText(replaceEdit_->text());  // continues after the inserted text
        ++n;
    }
    edit.endEditBlock();
    updateMatches();
    countLabel_->setText(QString("%1 replaced").arg(n));
    return n;
}

bool ScriptEditor::eventFilter(QObject* watched, QEvent* e) {
    if ((watched == findEdit_ || watched == replaceEdit_) && e->type() == QEvent::KeyPress) {
        auto* k = static_cast<QKeyEvent*>(e);
        const bool shift = k->modifiers() & Qt::ShiftModifier;
        if (k->key() == Qt::Key_Escape) {
            hideFind();
            return true;
        }
        if (k->key() == Qt::Key_Return || k->key() == Qt::Key_Enter) {
            if (watched == replaceEdit_) replaceCurrent();
            else findNext(shift);
            return true;
        }
        if (k->key() == Qt::Key_F3) {
            findNext(shift);
            return true;
        }
    }
    return QPlainTextEdit::eventFilter(watched, e);
}

// --- go to ---

int ScriptEditor::definitionOf(int pos) const {
    const QString t = code();
    if (pos < 0 || pos > t.size()) return -1;
    int a = pos, b = pos;
    while (a > 0 && isIdentChar(t[a - 1])) --a;
    while (b < t.size() && isIdentChar(t[b])) ++b;
    if (a == b || !isIdentStart(t[a]) || (a > 0 && t[a - 1] == '.')) return -1;  // not a name (or a channel)
    const QString name = t.mid(a, b - a);
    const QString n = QRegularExpression::escape(name);
    if (outputs_.contains(name)) return -2;  // its Measured row
    if (params_.contains(name) || QRegularExpression(R"(\bparam\s+\w+\s+)" + n + R"(\b)").match(t).hasMatch()) return -2;
    // Functions: `type name(` at a statement start.
    const QString types = declarationTypes().join('|');
    const QRegularExpression fn("\\b(?:" + types + ")\\s+(" + n + ")\\s*\\(");
    if (const auto m = fn.match(t); m.hasMatch() && m.capturedStart(1) != a) return int(m.capturedStart(1));
    // Inputs: `[optional] input a, b[];`
    static const QRegularExpression inputDecl(R"(\binput\s+([^;]*);)");
    for (auto it = inputDecl.globalMatch(t); it.hasNext();) {
        const auto m = it.next();
        const QRegularExpression word("\\b" + n + "\\b");
        const auto w = word.match(t, m.capturedStart(1));
        if (w.hasMatch() && w.capturedStart() < m.capturedEnd(1)) return w.capturedStart() == a ? -1 : int(w.capturedStart());
    }
    // Variables and function parameters: `type name` not followed by '(' (out/inout params too):
    // the last declaration before the use, else the first after.
    const QRegularExpression var("\\b(?:" + types + ")\\s+(" + n + ")\\b(?!\\s*\\()");
    int before = -1, after = -1;
    for (auto it = var.globalMatch(t); it.hasNext();) {
        const int at = int(it.next().capturedStart(1));
        if (at == a) return -1;  // the declaration itself
        if (at < a) before = at;
        else if (after < 0) after = at;
    }
    return before >= 0 ? before : after;
}

bool ScriptEditor::goToDefinition(int pos) {
    const int at = definitionOf(pos);
    if (at == -1) return false;
    if (at == -2) {
        QString t = toPlainText();
        int a = pos, b = pos;
        while (a > 0 && isIdentChar(t[a - 1])) --a;
        while (b < t.size() && isIdentChar(t[b])) ++b;
        Q_EMIT paramRequested(t.mid(a, b - a));
        return true;
    }
    QTextCursor c(document());
    c.setPosition(at);
    c.movePosition(QTextCursor::EndOfWord, QTextCursor::KeepAnchor);
    setTextCursor(c);
    ensureCursorVisible();
    return true;
}

void ScriptEditor::setLink(int pos) {
    linkSel_.clear();
    if (pos >= 0 && definitionOf(pos) != -1) {
        QTextCursor c(document());
        c.setPosition(pos);
        c.select(QTextCursor::WordUnderCursor);
        QTextEdit::ExtraSelection s;
        s.cursor = c;
        s.format.setFontUnderline(true);
        s.format.setForeground(QColor(120, 170, 255));
        linkSel_ << s;
        viewport()->setCursor(Qt::PointingHandCursor);
    } else {
        viewport()->setCursor(Qt::IBeamCursor);
    }
    updateSelections();
}

void ScriptEditor::mousePressEvent(QMouseEvent* e) {
    if (e->button() == Qt::LeftButton && (e->modifiers() & Qt::ControlModifier)) {
        if (goToDefinition(cursorForPosition(e->pos()).position())) {
            setLink(-1);
            e->accept();
            return;
        }
    }
    QPlainTextEdit::mousePressEvent(e);
}

void ScriptEditor::mouseMoveEvent(QMouseEvent* e) {
    if (e->modifiers() & Qt::ControlModifier) setLink(cursorForPosition(e->pos()).position());
    else if (!linkSel_.isEmpty()) setLink(-1);
    QPlainTextEdit::mouseMoveEvent(e);
}

void ScriptEditor::keyReleaseEvent(QKeyEvent* e) {
    if (e->key() == Qt::Key_Control && !linkSel_.isEmpty()) setLink(-1);
    QPlainTextEdit::keyReleaseEvent(e);
}

}  // namespace tc::app
