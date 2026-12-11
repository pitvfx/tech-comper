#include "tc/app/curve_editor.h"

#include <QContextMenuEvent>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QSplitter>
#include <QTreeWidget>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "tc/graph/knob.h"
#include "tc/nodes/expression.h"

namespace tc::app {

namespace {

constexpr int kNodeRole = Qt::UserRole, kKnobRole = Qt::UserRole + 1, kCompRole = Qt::UserRole + 2;

// Component names and colours, by the param's type.
QStringList componentNames(const graph::Knob& k) {
    const auto& h = k.hints();
    const int n = k.components();
    if (h.typeName == "camera") return {"tx", "ty", "tz", "rx", "ry", "rz", "focal", "haperture", "order"};
    if (h.typeName == "circle") return {"center x", "center y", "radius w", "radius h", "rotation"};
    if (k.kind() == graph::KnobKind::Path) {  // per point (the tree groups them under "point N"): x, y, inX, ...
        static const char* part[] = {"x", "y", "inX", "inY", "outX", "outY", "width", "feather"};
        QStringList out;
        for (int i = 0; i < n; ++i) out << part[i % graph::kPathComponents];
        return out;
    }
    if (n == 1) return {"value"};
    if (h.cols == 1 && n <= 4) return QStringList{"x", "y", "z", "w"}.mid(0, n);
    QStringList out;
    for (int i = 0; i < n; ++i) out << (h.cols > 1 ? QString("m%1%2").arg(i / h.cols).arg(i % h.cols) : QString::number(i));
    return out;
}
QColor componentColour(const graph::Knob& k, int i) {
    if (k.components() == 1) return QColor(230, 200, 90);
    static const QColor xyzw[] = {QColor(235, 95, 90), QColor(110, 205, 110), QColor(100, 150, 245), QColor(210, 210, 215)};
    if (k.hints().cols == 1 && k.components() <= 4) return xyzw[i];
    static const QColor cycle[] = {QColor(235, 95, 90), QColor(110, 205, 110), QColor(100, 150, 245), QColor(230, 200, 90),
                                   QColor(200, 120, 230), QColor(90, 210, 210)};
    return cycle[i % 6];
}
std::string checkKey(const void* node, const std::string& knob, int comp) {
    return std::to_string(reinterpret_cast<std::uintptr_t>(node)) + "/" + knob + "/" + std::to_string(comp);
}

// A "nice" tick step: 1, 2 or 5 x 10^k data units, about `target` pixels apart.
double niceStep(double span, double pixels, double target, double minimum) {
    if (!(span > 0.0) || !(pixels > 0.0)) return 1.0;
    const double raw = span * target / pixels;
    const double mag = std::pow(10.0, std::floor(std::log10(raw)));
    const double n = raw / mag;
    const double step = (n < 1.5 ? 1.0 : n < 3.5 ? 2.0 : n < 7.5 ? 5.0 : 10.0) * mag;
    return std::max(step, minimum);
}

QString number(double v) {
    if (std::fabs(v) < 1e-12) v = 0.0;
    return QString::number(v, 'g', 6);
}

}  // namespace

// ---- CurveEditor ------------------------------------------------------------------------------

CurveEditor::CurveEditor(QWidget* parent) : QWidget(parent) {
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* split = new QSplitter(Qt::Horizontal);
    tree_ = new QTreeWidget;
    tree_->setObjectName("curveTree");
    tree_->setHeaderHidden(true);
    tree_->setMinimumWidth(150);
    view_ = new CurveView(*this);
    split->addWidget(tree_);
    split->addWidget(view_);
    split->setStretchFactor(1, 1);
    split->setSizes({190, 800});
    layout->addWidget(split);
    connect(tree_, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem*, int) {
        if (!filling_) collectShown();
    });
}

void CurveEditor::setNodes(const std::vector<nodes::Expression*>& nodes, std::size_t opened) {
    const nodes::Expression* oldTop = nodes_.empty() ? nullptr : nodes_.front();
    nodes_ = nodes;
    // The node on top (opened or raised last): all its curves shown.
    const bool shownTop = !nodes_.empty() && nodes_.front() != oldTop && opened > 0;
    if (shownTop) {
        nodes::Expression* top = nodes_.front();
        for (const auto& k : top->knobs())
            for (int i = 0; i < k->components(); ++i)
                if (k->animated(i)) {
                    const std::string key = checkKey(top, k->name(), i);
                    if (std::find(checked_.begin(), checked_.end(), key) == checked_.end()) checked_.push_back(key);
                }
    }
    rebuildTree();
    collectShown();
    if (shownTop) view_->frameAll(false);
}

void CurveEditor::nodeUpdated(const nodes::Expression* node) {
    if (std::find(nodes_.begin(), nodes_.end(), node) == nodes_.end()) return;
    rebuildTree();
    collectShown();
}

void CurveEditor::setFrame(double frame) { view_->setFrame(frame); }

void CurveEditor::showOnly(const nodes::Expression* node, const std::string& knob) {
    checked_.clear();
    for (const auto& k : node->knobs())
        if (k->name() == knob)
            for (int i = 0; i < k->components(); ++i) checked_.push_back(checkKey(node, knob, i));
    rebuildTree();
    collectShown();
    view_->frameAll(false);
}

void CurveEditor::rebuildTree() {
    filling_ = true;
    tree_->clear();
    for (std::size_t n = 0; n < nodes_.size(); ++n) {
        nodes::Expression* node = nodes_[n];
        auto* ni = new QTreeWidgetItem(tree_, {QString::fromStdString(node->name())});
        ni->setFlags(ni->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
        bool any = false;
        for (const auto& k : node->knobs()) {
            // Every param of a listed node (a constant one draws as a flat line, and a key added with
            // Ctrl+click animates it); arrays and paths only when animated (too many curves).
            const bool path = k->kind() == graph::KnobKind::Path;
            if (k->hints().arrayLength > 0 || (path && !k->animated())) continue;
            const QString label = QString::fromStdString(k->hints().label.empty() ? k->name() : k->hints().label);
            auto* ki = new QTreeWidgetItem(ni, {label});
            ki->setFlags(ki->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
            const QStringList comps = componentNames(*k);
            // A path: its curves under one item per point ("point 3", or "shape 2, point 1" with
            // several shapes), collapsed.
            QTreeWidgetItem* pointItem = nullptr;
            int pointOf = -1;
            for (int i = 0; i < k->components(); ++i) {
                if (path && !k->animated(i)) continue;
                QTreeWidgetItem* parent = ki;
                if (path) {
                    const int pt = i / graph::kPathComponents;
                    if (pt != pointOf) {
                        pointOf = pt;
                        const int sh = k->shapeOf(pt);
                        const QString name = k->shapes().size() > 1 ? QString("shape %1, point %2").arg(sh + 1).arg(pt - k->shapeStart(sh) + 1)
                                                                    : QString("point %1").arg(pt + 1);
                        pointItem = new QTreeWidgetItem(ki, {name});
                        pointItem->setFlags(pointItem->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
                    }
                    parent = pointItem;
                }
                const std::string key = checkKey(node, k->name(), i);
                const bool on = std::find(checked_.begin(), checked_.end(), key) != checked_.end();
                if (k->components() == 1) {  // the param is the curve
                    ki->setData(0, kNodeRole, QVariant::fromValue(static_cast<void*>(node)));
                    ki->setData(0, kKnobRole, QString::fromStdString(k->name()));
                    ki->setData(0, kCompRole, 0);
                    ki->setFlags((ki->flags() | Qt::ItemIsUserCheckable) & ~Qt::ItemIsAutoTristate);
                    ki->setCheckState(0, on ? Qt::Checked : Qt::Unchecked);
                    ki->setForeground(0, componentColour(*k, 0));
                    break;
                }
                auto* ci = new QTreeWidgetItem(parent, {comps.value(i)});
                ci->setFlags(ci->flags() | Qt::ItemIsUserCheckable);
                ci->setData(0, kNodeRole, QVariant::fromValue(static_cast<void*>(node)));
                ci->setData(0, kKnobRole, QString::fromStdString(k->name()));
                ci->setData(0, kCompRole, i);
                ci->setCheckState(0, on ? Qt::Checked : Qt::Unchecked);
                ci->setForeground(0, componentColour(*k, i));
            }
            any = true;
        }
        if (!any) {
            auto* none = new QTreeWidgetItem(ni, {"(no params)"});
            none->setFlags(Qt::NoItemFlags);
        }
        ni->setExpanded(n == 0);
        for (int c = 0; c < ni->childCount(); ++c) ni->child(c)->setExpanded(n == 0);
    }
    filling_ = false;
}

void CurveEditor::collectShown() {
    std::vector<Shown> next;
    std::vector<std::string> checked;
    // Keep checks of nodes not listed (a panel closed and reopened finds them again).
    for (const std::string& c : checked_) {
        bool listed = false;
        for (const nodes::Expression* n : nodes_)
            if (c.rfind(std::to_string(reinterpret_cast<std::uintptr_t>(n)) + "/", 0) == 0) listed = true;
        if (!listed) checked.push_back(c);
    }
    QTreeWidgetItemIterator it(tree_);
    for (; *it; ++it) {
        QTreeWidgetItem* item = *it;
        if (!item->data(0, kNodeRole).isValid()) continue;
        auto* node = static_cast<nodes::Expression*>(item->data(0, kNodeRole).value<void*>());
        const std::string knob = item->data(0, kKnobRole).toString().toStdString();
        const int comp = item->data(0, kCompRole).toInt();
        if (item->checkState(0) != Qt::Checked) continue;
        checked.push_back(checkKey(node, knob, comp));
        const graph::Knob* k = node->knob(knob);
        if (k) next.push_back({node, knob, comp, componentColour(*k, comp)});
    }
    checked_ = std::move(checked);
    const bool same = next.size() == shown_.size() &&
                      std::equal(next.begin(), next.end(), shown_.begin(), [](const Shown& a, const Shown& b) {
                          return a.node == b.node && a.knob == b.knob && a.component == b.component;
                      });
    shown_ = std::move(next);
    if (!same) view_->select({});
    view_->curvesChanged();
}

// ---- CurveView --------------------------------------------------------------------------------

CurveView::CurveView(CurveEditor& editor) : editor_(editor) {
    setObjectName("curveView");
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setMinimumSize(200, 120);
}

QRectF CurveView::plot() const { return QRectF(kLabels, kRuler, std::max(1, width() - kLabels), std::max(1, height() - kRuler)); }

QPointF CurveView::toWidget(double frame, double value) const {
    const QRectF p = plot();
    return {p.left() + (frame - f1_) / (f2_ - f1_) * p.width(), p.bottom() - (value - v1_) / (v2_ - v1_) * p.height()};
}

QPointF CurveView::toData(QPointF w) const {
    const QRectF p = plot();
    return {f1_ + (w.x() - p.left()) / p.width() * (f2_ - f1_), v1_ + (p.bottom() - w.y()) / p.height() * (v2_ - v1_)};
}

void CurveView::setRange(double f1, double f2, double v1, double v2) {
    if (!(f2 > f1) || !(v2 > v1)) return;
    f1_ = f1, f2_ = f2, v1_ = v1, v2_ = v2;
    update();
}

void CurveView::setFrame(double frame) {
    frame_ = frame;
    update();
}

void CurveView::curvesChanged() {
    // Drop selected keys that are gone (deleted elsewhere, undone).
    const auto& shown = editor_.shown();
    selection_.erase(std::remove_if(selection_.begin(), selection_.end(),
                                    [&](const KeyRef& r) {
                                        if (r.curve < 0 || r.curve >= int(shown.size())) return true;
                                        const graph::Knob* k = shown[std::size_t(r.curve)].node->knob(shown[std::size_t(r.curve)].knob);
                                        if (!k || shown[std::size_t(r.curve)].component >= k->components()) return true;
                                        const auto keys = k->curve(shown[std::size_t(r.curve)].component).keys();
                                        return std::none_of(keys.begin(), keys.end(), [&](const graph::Key& key) { return key.frame == r.frame; });
                                    }),
                     selection_.end());
    if (!framedOnce_ && !shown.empty()) {
        framedOnce_ = true;
        frameAll(false);
    }
    update();
}

void CurveView::select(std::vector<KeyRef> keys) {
    selection_ = std::move(keys);
    update();
}

void CurveView::frameAll(bool selectedOnly) {
    double fa = 1e300, fb = -1e300, va = 1e300, vb = -1e300;
    const auto& shown = editor_.shown();
    for (std::size_t c = 0; c < shown.size(); ++c) {
        const graph::Knob* k = shown[c].node->knob(shown[c].knob);
        if (!k || shown[c].component >= k->components()) continue;
        for (const graph::Key& key : k->curve(shown[c].component).keys()) {
            if (selectedOnly && std::find(selection_.begin(), selection_.end(), KeyRef{int(c), key.frame}) == selection_.end()) continue;
            fa = std::min(fa, key.frame), fb = std::max(fb, key.frame);
            va = std::min(va, key.value), vb = std::max(vb, key.value);
        }
    }
    if (fa > fb) {  // nothing: around the playhead
        setRange(frame_ - 10.0, frame_ + 40.0, -0.1, 1.1);
        return;
    }
    // Monotone smooth segments never leave the keys' range, so the keys bound the curves.
    const double fpad = std::max(1.0, (fb - fa) * 0.06);
    const double vspan = vb - va;
    const double vpad = vspan > 0.0 ? vspan * 0.12 : std::max(0.1, std::fabs(va) * 0.1);
    setRange(fa - fpad, fb + fpad, va - vpad, vb + vpad);
}

bool CurveView::keyAt(QPointF p, KeyRef& out) const {
    const auto& shown = editor_.shown();
    double best = 6.0;
    bool found = false;
    for (std::size_t c = 0; c < shown.size(); ++c) {
        const graph::Knob* k = shown[c].node->knob(shown[c].knob);
        if (!k || shown[c].component >= k->components()) continue;
        for (const graph::Key& key : k->curve(shown[c].component).keys()) {
            const QPointF w = toWidget(key.frame, key.value);
            const double d = std::max(std::fabs(w.x() - p.x()), std::fabs(w.y() - p.y()));
            if (d <= best) {
                best = d;
                out = {int(c), key.frame};
                found = true;
            }
        }
    }
    return found;
}

int CurveView::curveAt(QPointF p) const {
    const auto& shown = editor_.shown();
    const double f = toData(p).x();
    int best = -1;
    double bestD = 7.0;
    for (std::size_t c = 0; c < shown.size(); ++c) {
        const graph::Knob* k = shown[c].node->knob(shown[c].knob);
        if (!k || shown[c].component >= k->components()) continue;
        const double d = std::fabs(toWidget(f, k->value(f, shown[c].component)).y() - p.y());
        if (d < bestD) bestD = d, best = int(c);
    }
    return best;
}

bool CurveView::addKey(int curve, double frame) {
    const auto& shown = editor_.shown();
    if (curve < 0 || curve >= int(shown.size())) return false;
    const CurveEditor::Shown s = shown[std::size_t(curve)];
    graph::Knob* k = s.node->knob(s.knob);
    if (!k || s.component >= k->components()) return false;
    // The interpolation of the segment it lands in (smooth before the first key).
    graph::Interp interp = graph::Interp::Smooth;
    for (const graph::Key& key : k->curve(s.component).keys())
        if (key.frame <= frame) interp = key.interp;
    const double value = k->curve(s.component).value(frame);
    s.node->aboutToChange();
    k->setKey(frame, s.component, value, interp);
    s.node->notifyChanged();
    select({{curve, frame}});
    return true;
}

void CurveView::moveSelected(double dFrame, double dValue) {
    const auto& shown = editor_.shown();
    // Per curve: its selected keys, taken out, then put back moved (in that order, so keys that
    // swap places don't overwrite each other).
    std::map<int, std::vector<graph::Key>> moved;
    std::set<nodes::Expression*> touched;
    for (const KeyRef& r : selection_) {
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        const graph::Knob* k = s.node->knob(s.knob);
        if (!k) continue;
        for (const graph::Key& key : k->curve(s.component).keys())
            if (key.frame == r.frame) moved[r.curve].push_back(key);
        touched.insert(s.node);
    }
    for (nodes::Expression* n : touched) n->aboutToChange();
    std::vector<KeyRef> next;
    for (auto& [c, keys] : moved) {
        const CurveEditor::Shown& s = shown[std::size_t(c)];
        graph::Knob* k = s.node->knob(s.knob);
        for (const graph::Key& key : keys) k->removeKey(key.frame, s.component);
        for (graph::Key key : keys) {  // slopes move with the key
            key.frame += dFrame;
            key.value += dValue;
            k->setKey(s.component, key);
            next.push_back({c, key.frame});
        }
    }
    selection_ = std::move(next);
    for (nodes::Expression* n : touched) n->notifyChanged();
    update();
}

void CurveView::deleteSelected() {
    const auto& shown = editor_.shown();
    std::set<nodes::Expression*> touched;
    for (const KeyRef& r : selection_) touched.insert(shown[std::size_t(r.curve)].node);
    for (nodes::Expression* n : touched) n->aboutToChange();
    const std::vector<KeyRef> sel = std::move(selection_);
    selection_.clear();
    for (const KeyRef& r : sel) {
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        if (graph::Knob* k = s.node->knob(s.knob)) k->removeKey(r.frame, s.component);
    }
    for (nodes::Expression* n : touched) n->notifyChanged();
    update();
}

void CurveView::copySelected() {
    const auto& shown = editor_.shown();
    std::vector<std::pair<const CurveEditor::Shown*, graph::Key>> found;
    for (const KeyRef& r : selection_) {
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        const graph::Knob* k = s.node->knob(s.knob);
        if (!k) continue;
        for (const graph::Key& key : k->curve(s.component).keys())
            if (key.frame == r.frame) found.push_back({&s, key});
    }
    clip_.clear();
    if (found.empty()) return;
    double first = found.front().second.frame;
    for (const auto& [s, key] : found) first = std::min(first, key.frame);
    for (const auto& [s, key] : found) clip_.push_back({s->node->id(), s->knob, s->component, key.frame - first, key});
}

bool CurveView::pasteAt(double frame) {
    if (clip_.empty()) return false;
    const auto& shown = editor_.shown();
    struct Put {
        int curve;
        graph::Key key;
    };
    std::vector<Put> puts;
    for (const Clip& c : clip_)
        for (std::size_t i = 0; i < shown.size(); ++i) {
            const CurveEditor::Shown& s = shown[i];
            if (s.node->id() != c.node || s.knob != c.knob || s.component != c.component) continue;
            graph::Key key = c.key;  // slopes come along
            key.frame = frame + c.dFrame;
            puts.push_back({int(i), key});
        }
    if (puts.empty()) return false;
    std::set<nodes::Expression*> touched;
    for (const Put& p : puts) touched.insert(shown[std::size_t(p.curve)].node);
    for (nodes::Expression* n : touched) n->aboutToChange();
    std::vector<KeyRef> next;
    for (const Put& p : puts) {
        const CurveEditor::Shown& s = shown[std::size_t(p.curve)];
        if (graph::Knob* k = s.node->knob(s.knob)) k->setKey(s.component, p.key);
        next.push_back({p.curve, p.key.frame});
    }
    for (nodes::Expression* n : touched) n->notifyChanged();
    selection_ = std::move(next);
    update();
    return true;
}

void CurveView::setSelectedInterp(graph::Interp interp) {
    const auto& shown = editor_.shown();
    std::set<nodes::Expression*> touched;
    for (const KeyRef& r : selection_) touched.insert(shown[std::size_t(r.curve)].node);
    for (nodes::Expression* n : touched) n->aboutToChange();
    for (const KeyRef& r : selection_) {
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        graph::Knob* k = s.node->knob(s.knob);
        if (!k) continue;
        for (const graph::Key& key : k->curve(s.component).keys())
            if (key.frame == r.frame) {
                k->setKey(key.frame, s.component, key.value, interp);
                break;
            }
    }
    for (nodes::Expression* n : touched) n->notifyChanged();
    update();
}

const graph::Curve* CurveView::curveOf(int curve) const {
    const auto& shown = editor_.shown();
    if (curve < 0 || curve >= int(shown.size())) return nullptr;
    const CurveEditor::Shown& s = shown[std::size_t(curve)];
    const graph::Knob* k = s.node->knob(s.knob);
    if (!k || s.component >= k->components()) return nullptr;
    return &k->curve(s.component);
}

bool CurveView::handlePos(const KeyRef& r, bool out, QPointF& at) const {
    const graph::Curve* c = curveOf(r.curve);
    if (!c) return false;
    const auto keys = c->keys();
    for (std::size_t i = 0; i < keys.size(); ++i)
        if (keys[i].frame == r.frame) {
            // kHandle screen pixels from the key along its slope, on its side.
            const double slope = out ? c->slopeOut(i) : c->slopeIn(i);
            const QPointF k = toWidget(keys[i].frame, keys[i].value);
            QPointF d = toWidget(keys[i].frame + 1.0, keys[i].value + slope) - k;
            const double len = std::hypot(d.x(), d.y());
            if (!(len > 0.0)) return false;
            d *= kHandle / len;
            at = out ? k + d : k - d;
            return true;
        }
    return false;
}

bool CurveView::handleAt(QPointF p, KeyRef& key, bool& out) const {
    for (const KeyRef& r : selection_)
        for (const bool o : {false, true}) {
            QPointF h;
            if (handlePos(r, o, h) && std::hypot(h.x() - p.x(), h.y() - p.y()) <= 5.0) {
                key = r;
                out = o;
                return true;
            }
        }
    return false;
}

void CurveView::dragHandle(const KeyRef& r, bool out, QPointF at, bool breakThem) {
    const auto& shown = editor_.shown();
    const graph::Curve* c = curveOf(r.curve);
    if (!c) return;
    const auto keys = c->keys();
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i].frame != r.frame) continue;
        // The slope from the key to the handle, the handle kept on its own side of the key.
        const QPointF d = toData(at) - QPointF(keys[i].frame, keys[i].value);
        const double minDf = 1e-6 * std::max(1.0, f2_ - f1_);
        const double df = out ? std::max(d.x(), minDf) : std::min(d.x(), -minDf);
        const double slope = d.y() / df;
        if (!std::isfinite(slope)) return;
        const bool broken = breakThem || keys[i].broken;
        const double in = out ? c->slopeIn(i) : slope, o = out ? slope : c->slopeOut(i);
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        graph::Knob* k = s.node->knob(s.knob);
        s.node->aboutToChange();
        k->setSlopes(r.frame, s.component, broken ? in : slope, broken ? o : slope, broken);
        s.node->notifyChanged();
        update();
        return;
    }
}

void CurveView::setSelectedSlopes(std::optional<double> slope) {
    const auto& shown = editor_.shown();
    std::set<nodes::Expression*> touched;
    for (const KeyRef& r : selection_) touched.insert(shown[std::size_t(r.curve)].node);
    for (nodes::Expression* n : touched) n->aboutToChange();
    for (const KeyRef& r : selection_) {
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        graph::Knob* k = s.node->knob(s.knob);
        if (!k) continue;
        if (slope) k->setSlopes(r.frame, s.component, *slope, *slope, false);
        else k->setAutoSlopes(r.frame, s.component);
    }
    for (nodes::Expression* n : touched) n->notifyChanged();
    update();
}

void CurveView::applyDrag(QPointF now, bool freeFrames) {
    const auto& shown = editor_.shown();
    const QPointF a = toData(pressAt_), b = toData(now);
    const double dv = b.y() - a.y(), df = b.x() - a.x();
    std::set<nodes::Expression*> touched;
    for (const DragKey& d : drag_) touched.insert(shown[std::size_t(d.ref.curve)].node);
    for (nodes::Expression* n : touched) n->aboutToChange();
    for (const DragKey& d : drag_) {
        const CurveEditor::Shown& s = shown[std::size_t(d.ref.curve)];
        if (graph::Knob* k = s.node->knob(s.knob)) k->removeKey(d.current, s.component);
    }
    selection_.clear();
    for (DragKey& d : drag_) {
        const CurveEditor::Shown& s = shown[std::size_t(d.ref.curve)];
        graph::Knob* k = s.node->knob(s.knob);
        if (!k) continue;
        // Frames snap to whole frames (the key's own frame plus the drag), unless Shift is held.
        double f = d.original.frame + df;
        if (!freeFrames) f = std::round(f);
        d.current = f;
        graph::Key key = d.original;  // slopes move with the key
        key.frame = f;
        key.value = d.original.value + dv;
        k->setKey(s.component, key);
        selection_.push_back({d.ref.curve, f});
    }
    for (nodes::Expression* n : touched) n->notifyChanged();
    update();
}

void CurveView::mousePressEvent(QMouseEvent* event) {
    setFocus();
    pressAt_ = lastAt_ = event->position();
    const QPointF p = event->position();
    // A selected key's tangent handle (Alt breaks the tangent: only that side moves).
    if (event->button() == Qt::LeftButton && handleAt(p, handleKey_, handleOut_)) {
        handleBreak_ = event->modifiers() & Qt::AltModifier;
        mode_ = Mode::Handle;
        return;
    }
    if (event->button() == Qt::MiddleButton || (event->button() == Qt::LeftButton && (event->modifiers() & Qt::AltModifier))) {
        mode_ = Mode::Pan;
        return;
    }
    if (event->button() != Qt::LeftButton) return;
    if (p.y() < kRuler) {
        mode_ = Mode::Ruler;
        Q_EMIT editor_.frameRequested(int(std::lround(toData(p).x())));
        return;
    }
    const bool shift = event->modifiers() & Qt::ShiftModifier;
    KeyRef hit;
    if (keyAt(p, hit)) {
        const auto it = std::find(selection_.begin(), selection_.end(), hit);
        if (shift && it != selection_.end()) {
            selection_.erase(it);  // toggled off: nothing to drag
            mode_ = Mode::None;
            update();
            return;
        }
        if (it == selection_.end()) {
            if (!shift) selection_.clear();
            selection_.push_back(hit);
        }
        // Drag the selection from where its keys are now.
        drag_.clear();
        const auto& shown = editor_.shown();
        for (const KeyRef& r : selection_) {
            const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
            const graph::Knob* k = s.node->knob(s.knob);
            if (!k) continue;
            for (const graph::Key& key : k->curve(s.component).keys())
                if (key.frame == r.frame) drag_.push_back({r, key, key.frame});
        }
        mode_ = Mode::MoveKeys;
        update();
        return;
    }
    if (event->modifiers() & Qt::ControlModifier) {
        const int c = curveAt(p);
        if (c >= 0) {
            addKey(c, std::round(toData(p).x()));
            mode_ = Mode::None;
            return;
        }
    }
    if (!shift) selection_.clear();
    mode_ = Mode::Box;
    box_ = QRectF(p, p);
    update();
}

void CurveView::mouseMoveEvent(QMouseEvent* event) {
    const QPointF p = event->position();
    switch (mode_) {
    case Mode::Pan: {
        const QPointF a = toData(lastAt_), b = toData(p);
        f1_ -= b.x() - a.x(), f2_ -= b.x() - a.x();
        v1_ -= b.y() - a.y(), v2_ -= b.y() - a.y();
        update();
        break;
    }
    case Mode::Box:
        box_ = QRectF(pressAt_, p).normalized();
        update();
        break;
    case Mode::MoveKeys: applyDrag(p, event->modifiers() & Qt::ShiftModifier); break;
    case Mode::Handle: dragHandle(handleKey_, handleOut_, p, handleBreak_); break;
    case Mode::Ruler: Q_EMIT editor_.frameRequested(int(std::lround(toData(p).x()))); break;
    case Mode::None: break;
    }
    lastAt_ = p;
}

void CurveView::mouseReleaseEvent(QMouseEvent*) {
    if (mode_ == Mode::Box) {
        const auto& shown = editor_.shown();
        for (std::size_t c = 0; c < shown.size(); ++c) {
            const graph::Knob* k = shown[c].node->knob(shown[c].knob);
            if (!k || shown[c].component >= k->components()) continue;
            for (const graph::Key& key : k->curve(shown[c].component).keys()) {
                const KeyRef r{int(c), key.frame};
                if (box_.contains(toWidget(key.frame, key.value)) && std::find(selection_.begin(), selection_.end(), r) == selection_.end())
                    selection_.push_back(r);
            }
        }
        box_ = QRectF();
    }
    mode_ = Mode::None;
    drag_.clear();
    update();
}

void CurveView::wheelEvent(QWheelEvent* event) {
    const int delta = event->angleDelta().y() != 0 ? event->angleDelta().y() : event->angleDelta().x();
    const double factor = std::pow(1.0015, -delta);
    const QPointF c = toData(event->position());
    const bool framesOnly = event->modifiers() & Qt::ControlModifier, valuesOnly = event->modifiers() & Qt::ShiftModifier;
    double f1 = f1_, f2 = f2_, v1 = v1_, v2 = v2_;
    if (!valuesOnly) f1 = c.x() + (f1 - c.x()) * factor, f2 = c.x() + (f2 - c.x()) * factor;
    if (!framesOnly) v1 = c.y() + (v1 - c.y()) * factor, v2 = c.y() + (v2 - c.y()) * factor;
    setRange(f1, f2, v1, v2);
}

void CurveView::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) return deleteSelected();
    if (event->key() == Qt::Key_F) return frameAll(!selection_.empty());
    if (event->modifiers() & Qt::ControlModifier) {
        if (event->key() == Qt::Key_C) return copySelected();
        if (event->key() == Qt::Key_V) {
            pasteAt(std::round(frame_));
            return;
        }
    }
    // Arrows nudge the selected keys: left and right by a frame, up and down by 1% of the visible
    // value range; Shift makes the step ten times larger.
    const bool arrow = event->key() == Qt::Key_Left || event->key() == Qt::Key_Right || event->key() == Qt::Key_Up ||
                       event->key() == Qt::Key_Down;
    if (arrow && !selection_.empty()) {
        const double step = event->modifiers() & Qt::ShiftModifier ? 10.0 : 1.0;
        const double valueStep = step * (v2_ - v1_) / 100.0;
        switch (event->key()) {
            case Qt::Key_Left: return moveSelected(-step, 0.0);
            case Qt::Key_Right: return moveSelected(step, 0.0);
            case Qt::Key_Up: return moveSelected(0.0, valueStep);
            default: return moveSelected(0.0, -valueStep);
        }
    }
    QWidget::keyPressEvent(event);
}

bool CurveView::event(QEvent* e) {
    // Ctrl+C and Ctrl+V are the curve editor's while it has focus, before the window's Edit menu.
    if (e->type() == QEvent::ShortcutOverride) {
        auto* k = static_cast<QKeyEvent*>(e);
        if ((k->modifiers() & Qt::ControlModifier) && (k->key() == Qt::Key_C || k->key() == Qt::Key_V)) {
            e->accept();
            return true;
        }
    }
    return QWidget::event(e);
}

void CurveView::contextMenuEvent(QContextMenuEvent* event) {
    KeyRef hit;
    if (keyAt(event->pos(), hit) && std::find(selection_.begin(), selection_.end(), hit) == selection_.end()) select({hit});
    QMenu m(this);
    const bool any = !selection_.empty();
    QAction* smooth = m.addAction("Smooth");
    QAction* linear = m.addAction("Linear");
    QAction* constant = m.addAction("Constant");
    for (QAction* a : {smooth, linear, constant}) a->setEnabled(any);
    m.addSeparator();
    QAction* autoT = m.addAction("Auto tangents");
    QAction* flat = m.addAction("Flat tangents");
    autoT->setEnabled(any);
    flat->setEnabled(any);
    m.addSeparator();
    QAction* del = m.addAction("Delete keys");
    del->setEnabled(any);
    m.addSeparator();
    QAction* all = m.addAction("Frame all\tF");
    QAction* sel = m.addAction("Frame selected\tF");
    sel->setEnabled(any);
    QAction* chosen = m.exec(event->globalPos());
    if (chosen == smooth) setSelectedInterp(graph::Interp::Smooth);
    else if (chosen == linear) setSelectedInterp(graph::Interp::Linear);
    else if (chosen == constant) setSelectedInterp(graph::Interp::Constant);
    else if (chosen == autoT) setSelectedSlopes(std::nullopt);
    else if (chosen == flat) setSelectedSlopes(0.0);
    else if (chosen == del) deleteSelected();
    else if (chosen == all) frameAll(false);
    else if (chosen == sel) frameAll(true);
}

void CurveView::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), QColor(30, 31, 34));
    const QRectF pl = plot();
    p.fillRect(pl, QColor(36, 37, 41));
    p.setRenderHint(QPainter::Antialiasing, false);
    // Grid and labels: frames on the ruler, values on the left.
    const double fstep = niceStep(f2_ - f1_, pl.width(), 70.0, 1.0);
    const double vstep = niceStep(v2_ - v1_, pl.height(), 40.0, 0.0);
    QFont small = font();
    small.setPointSizeF(std::max(7.0, small.pointSizeF() * 0.85));
    p.setFont(small);
    p.fillRect(QRectF(0, 0, width(), kRuler), QColor(44, 45, 50));
    for (double f = std::ceil(f1_ / fstep) * fstep; f <= f2_; f += fstep) {
        const double x = toWidget(f, 0).x();
        p.setPen(QColor(52, 54, 60));
        p.drawLine(QPointF(x, pl.top()), QPointF(x, pl.bottom()));
        p.setPen(QColor(150, 155, 165));
        p.drawText(QRectF(x - 30, 2, 60, kRuler - 4), Qt::AlignCenter, number(f));
    }
    for (double v = std::ceil(v1_ / vstep) * vstep; v <= v2_; v += vstep) {
        const double y = toWidget(0, v).y();
        p.setPen(std::fabs(v) < vstep * 1e-6 ? QColor(75, 78, 86) : QColor(52, 54, 60));
        p.drawLine(QPointF(pl.left(), y), QPointF(pl.right(), y));
        p.setPen(QColor(150, 155, 165));
        p.drawText(QRectF(2, y - 8, kLabels - 6, 16), Qt::AlignRight | Qt::AlignVCenter, number(v));
    }
    // The playhead.
    const double px = toWidget(frame_, 0).x();
    p.setPen(QPen(QColor(235, 150, 60), 1));
    p.drawLine(QPointF(px, 0), QPointF(px, pl.bottom()));
    // Curves, sampled every 2 pixels, then their keys.
    p.setClipRect(pl);
    p.setRenderHint(QPainter::Antialiasing, true);
    const auto& shown = editor_.shown();
    for (std::size_t c = 0; c < shown.size(); ++c) {
        const graph::Knob* k = shown[c].node->knob(shown[c].knob);
        if (!k || shown[c].component >= k->components()) continue;
        QPainterPath path;
        for (double x = pl.left(); x <= pl.right() + 2; x += 2) {
            const double f = toData(QPointF(x, 0)).x();
            const QPointF w = toWidget(f, k->value(f, shown[c].component));
            if (x == pl.left()) path.moveTo(w);
            else path.lineTo(w);
        }
        p.setPen(QPen(shown[c].colour, 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
        for (const graph::Key& key : k->curve(shown[c].component).keys()) {
            const QPointF w = toWidget(key.frame, key.value);
            const bool sel = std::find(selection_.begin(), selection_.end(), KeyRef{int(c), key.frame}) != selection_.end();
            if (sel) {  // tangent handles: lines to two dots (yellow when set by the user)
                const QColor hc = key.userSlope ? QColor(240, 210, 90) : QColor(170, 175, 185);
                for (const bool o : {false, true}) {
                    QPointF h;
                    if (!handlePos({int(c), key.frame}, o, h)) continue;
                    p.setPen(QPen(hc, 1));
                    p.drawLine(w, h);
                    p.setBrush(hc);
                    p.drawEllipse(h, 3.0, 3.0);
                }
            }
            p.setPen(QPen(sel ? QColor(255, 255, 255) : shown[c].colour, 1));
            p.setBrush(sel ? QColor(255, 255, 255) : QColor(30, 31, 34));
            p.drawRect(QRectF(w.x() - 3.5, w.y() - 3.5, 7, 7));
        }
    }
    if (mode_ == Mode::Box && !box_.isEmpty()) {
        p.setPen(QPen(QColor(200, 200, 210), 1, Qt::DashLine));
        p.setBrush(QColor(200, 200, 210, 30));
        p.drawRect(box_);
    }
    p.setClipping(false);
    if (shown.empty()) {
        p.setPen(QColor(150, 155, 165));
        p.drawText(pl, Qt::AlignCenter, "No curves: open a node's properties and animate a param (its key button),\nthen check its curves on the left.");
    }
    // The selected key's frame and value.
    if (selection_.size() == 1) {
        const KeyRef& r = selection_.front();
        const CurveEditor::Shown& s = shown[std::size_t(r.curve)];
        if (const graph::Knob* k = s.node->knob(s.knob))
            for (const graph::Key& key : k->curve(s.component).keys())
                if (key.frame == r.frame) {
                    p.setPen(QColor(220, 220, 225));
                    p.drawText(QRectF(pl.left() + 6, pl.top() + 4, 400, 16), Qt::AlignLeft,
                               QString("%1.%2  frame %3  value %4").arg(QString::fromStdString(s.node->name()), QString::fromStdString(s.knob),
                                                                         number(key.frame), number(key.value)));
                }
    }
}

}  // namespace tc::app
