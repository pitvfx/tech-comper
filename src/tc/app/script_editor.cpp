#include "tc/app/script_editor.h"

#include <QAbstractItemView>
#include <QCompleter>
#include <QFontDatabase>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QRegularExpression>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QSyntaxHighlighter>
#include <QTextBlock>
#include <QToolTip>

#include <algorithm>
#include <iterator>

#include "tc/expr/color_math.h"
#include "tc/expr/compile.h"
#include "tc/expr/filters.h"
#include "tc/expr/camera.h"
#include "tc/expr/types.h"

namespace tc::app {

namespace {

const QStringList& keywords() {
    static const QStringList k = {"if", "else", "for", "while", "break", "continue", "return", "let", "true", "false", "param", "input", "optional", "inout"};
    return k;
}
const QStringList& typeNames() {
    static const QStringList t = {"bool", "int", "float", "double", "vec2", "vec3", "vec4", "dvec2", "dvec3", "dvec4", "mat3", "dmat3", "mat4", "dmat4", "camera", "colorspace", "display"};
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
    return o;
}
QStringList functionNames() {
    QStringList f;
    for (std::string_view n : expr::kBuiltinFnNames)
        if (n.front() != '@') f << QString::fromUtf8(n.data(), int(n.size()));
    for (std::string_view n : expr::kColorOpNames) f << QString::fromUtf8(n.data(), int(n.size()));
    f << "write" << "color_transform" << "color_display" << "color_look";
    return f;
}
QStringList variableNames() {
    QStringList v;
    for (std::string_view n : expr::kBuiltinVarNames) v << QString::fromUtf8(n.data(), int(n.size()));
    v << "in" << "out";
    return v;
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
        for (const QString& t : typeNames()) kinds_.insert(t, TypeName);
        for (const QString& f : functionNames()) kinds_.insert(f, Function);
        for (const QString& v : variableNames()) kinds_.insert(v, Variable);
        for (const QString& f : filterNames()) kinds_.insert(f, FilterName);
        for (const QString& o : rotOrderNames()) kinds_.insert(o, FilterName);
    }

    void setNames(const QSet<QString>& inputs, const QSet<QString>& params, const QSet<QString>& functions) {
        if (inputs == inputs_ && params == params_ && functions == functions_) return;
        inputs_ = inputs;
        params_ = params;
        functions_ = functions;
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
                    if (inputs_.contains(word)) setFormat(i, j - i, formatOf(Input));
                    else if (params_.contains(word)) setFormat(i, j - i, formatOf(Param));
                    else if (functions_.contains(word)) setFormat(i, j - i, formatOf(Function));
                    else if (auto it = kinds_.find(word); it != kinds_.end()) setFormat(i, j - i, formatOf(*it));
                }
                i = j;
                continue;
            }
            ++i;
        }
    }

private:
    QHash<QString, int> kinds_;
    QSet<QString> inputs_, params_, functions_;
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
        {"length", "length(v)"}, {"normalize", "normalize(v)"}, {"transpose", "transpose(m)  mat3 / mat4"}, {"inverse", "inverse(m)  mat3 / mat4 (or color_display's direction)"},
        {"write", "write(px, py[, z], value[, weight][, filter])  scatter"},
        {"project", "project(cam, P)  world P -> dvec3(px, py, depth); cam@(f) at another frame"},
        {"unproject", "unproject(cam, px, py, depth)  pixel and depth -> world dvec3"},
        {"rotation", "rotation(angles[, order])  degrees -> mat3; orders xyz ... zxy (default), zyx"},
        {"connected", "connected(input)  true when it is connected: connected(matte), connected(plates[i])"},
        {"random", "random(a[, b, c, d])  [0, 1) from up to 4 numbers, e.g. random(x, y, frame, seed)"},
        {"noise", "noise(p[, seed])  gradient noise in about [-1, 1]; p: float, vec2 or vec3"},
        {"fbm", "fbm(p, octaves[, seed])  layered noise in about [-1, 1]"},
        {"color_transform", "color_transform(c, from, to)  OCIO: colorspaces as \"names\" or colorspace params; c vec3/vec4"},
        {"color_display", "color_display(c, display, view, forward|inverse[, colorspace])  OCIO display/view, from (or to) the working space; "
                          "or color_display(c, dv, forward|inverse[, colorspace]) with a `param display dv`"},
        {"color_look", "color_look(c, \"Look\", forward|inverse[, colorspace])  an OCIO look, in the working space (or the colorspace)"},
        {"color_cdl", "color_cdl(c, slope, offset, power, saturation)  ASC CDL (vec3 or numbers; Rec.709 luma)"},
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
    if (r.ok()) {
        for (const std::string& in : r.program->function.inputNames)
            if (in.find('[') == std::string::npos) inputs_.insert(QString::fromStdString(in));
        if (r.program->inputArray) inputs_.insert(QString::fromStdString(r.program->inputArray->name));
        for (const expr::ParamInfo& p : r.program->params) params_.insert(QString::fromStdString(p.name));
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
        for (const std::string& in : host_.inputs) inputs_.insert(QString::fromStdString(in));
    }
    const QList<QString> fnNames = functions_.keys();
    highlighter_->setNames(inputs_, params_, QSet<QString>(fnNames.begin(), fnNames.end()));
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
    setExtraSelections(sel);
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

}  // namespace tc::app
