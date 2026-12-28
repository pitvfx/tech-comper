#include "tc/app/knobs_widget.h"

#include <QPointer>
#include <QScrollArea>
#include <QTimer>

#include "tc/color/color.h"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QLineEdit>
#include <QCompleter>
#include <QFile>
#include <QRegularExpression>
#include <QFileDialog>
#include <QXmlStreamReader>
#include <QDialog>
#include <QInputDialog>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdint>
#include <cmath>
#include <limits>

#include "tc/expr/camera.h"
#include "tc/expr/circle.h"
#include "tc/graph/graph.h"
#include "tc/graph/knob.h"
#include "tc/graph/measure.h"
#include "tc/graph/path_shapes.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"

namespace tc::app {

namespace {

constexpr int kSliderSteps = 1000;
// A measured value that isn't known yet.
const QString& dash() {
    static const QString d = QString::fromUtf8("–");
    return d;
}

void tint(QWidget* w, const QString& state) {
    if (state == "expression") w->setStyleSheet("background-color: #5a3d7a;");
    else if (state == "key") w->setStyleSheet("background-color: #2f6f7d;");
    else if (state == "animated") w->setStyleSheet("background-color: #2c3f6e;");
    else w->setStyleSheet(QString());
}

}  // namespace

KnobsWidget::KnobsWidget(QWidget* parent) : QWidget(parent) {
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    grid_ = new QGridLayout;
    grid_->setHorizontalSpacing(6);
    grid_->setVerticalSpacing(4);
    grid_->setColumnStretch(2, 1);
    outer->addLayout(grid_);
    empty_ = new QLabel("No params. Declare some in the script: param float gain = 1.0 [0, 4];");
    empty_->setWordWrap(true);
    empty_->setStyleSheet("color: #8a8a90;");
    outer->addWidget(empty_);
    hiddenButton_ = new QToolButton;
    hiddenButton_->setObjectName("showHidden");
    hiddenButton_->setCheckable(true);
    hiddenButton_->setAutoRaise(true);
    hiddenButton_->setToolTip("Params the script marks `hidden`: Python, scenes and expressions use them; show them here too");
    hiddenButton_->hide();
    connect(hiddenButton_, &QToolButton::toggled, this, [this](bool on) { setShowHidden(on); });
    outer->addWidget(hiddenButton_, 0, Qt::AlignLeft);
    measuredHeading_ = new QLabel("Measured");
    measuredHeading_->setObjectName("measuredHeading");
    measuredHeading_->setStyleSheet("color: #a0a0a8; font-weight: bold;");
    measuredHeading_->setToolTip("What the script's measure block found over the whole image at this frame; read-only");
    measuredHeading_->hide();
    outer->addWidget(measuredHeading_);
    outputGrid_ = new QGridLayout;
    outputGrid_->setHorizontalSpacing(6);
    outputGrid_->setVerticalSpacing(4);
    outputGrid_->setColumnStretch(1, 1);
    outer->addLayout(outputGrid_);
    outer->addStretch(1);  // rows packed at the top
}

namespace {
QString& lookDisplay() {
    static QString d;
    return d;
}
QString& lookView() {
    static QString v;
    return v;
}
// Linear (working space) rgb <-> display values, through the look's display transform (the
// built-in config: the sRGB curve, as the viewer folds it into its LUT).
bool displayTransform(float* rgb, bool inverse) {
    const auto config = color::Config::current();
    if (config->isBuiltin()) {
        for (int c = 0; c < 3; ++c) rgb[c] = float(inverse ? color::srgbToLinear(rgb[c]) : color::linearToSrgb(rgb[c]));
        return true;
    }
    try {
        const std::string d = lookDisplay().isEmpty() ? config->defaultDisplay() : lookDisplay().toStdString();
        const std::string v = lookView().isEmpty() ? config->defaultView(d) : lookView().toStdString();
        const color::Processor p = config->displayProcessor(d, v, inverse);
        p.apply(&rgb[0], &rgb[1], &rgb[2], 1);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}
}  // namespace

void KnobsWidget::setColorLook(const QString& display, const QString& view) {
    lookDisplay() = display;
    lookView() = view;
}

void KnobsWidget::updateSwatch(Row& row) {
    if (!row.swatch) return;
    float rgb[3];
    for (int c = 0; c < 3; ++c) rgb[c] = float(known(*row.knob, c).value_or(0.0));
    displayTransform(rgb, false);
    QColor q = QColor::fromRgbF(std::clamp(rgb[0], 0.0f, 1.0f), std::clamp(rgb[1], 0.0f, 1.0f), std::clamp(rgb[2], 0.0f, 1.0f));
    row.swatch->setProperty("swatch", q);
    row.swatch->setStyleSheet(QString("QToolButton { background: %1; border: 1px solid #555; border-radius: 3px; }").arg(q.name()));
}

QColor KnobsWidget::swatchColor(const QString& knob) const {
    for (const Row& r : rows_)
        if (r.swatch && QString::fromStdString(r.knob->name()) == knob) return r.swatch->property("swatch").value<QColor>();
    return {};
}

bool KnobsWidget::setColorFromDisplay(const QString& knob, const QColor& display) {
    Row* row = rowFor(knob);
    if (!row || !row->swatch) return false;
    float rgb[3] = {float(display.redF()), float(display.greenF()), float(display.blueF())};
    if (!displayTransform(rgb, true)) return false;
    graph::Knob& k = *row->knob;
    node_->aboutToChange();  // one edit for the three components (one undo step)
    for (int c = 0; c < 3; ++c) {
        if (k.animated()) k.setKey(frame_, c, rgb[c]);
        else k.setValue(c, rgb[c]);
    }
    node_->notifyChanged();
    updateValues();
    return true;
}

void KnobsWidget::setColorPicking(const QString& knob) {
    colorPicking_ = knob;
    for (Row& r : rows_)
        if (r.dropper) {
            const QSignalBlocker block(r.dropper);
            r.dropper->setChecked(QString::fromStdString(r.knob->name()) == knob);
        }
}

bool KnobsWidget::setPickedColor(const QString& knob, double r, double g, double b) {
    Row* row = rowFor(knob);
    if (!row || !row->swatch) return false;
    graph::Knob& k = *row->knob;
    const double rgb[3] = {r, g, b};
    node_->aboutToChange();  // one edit for the three components
    for (int c = 0; c < 3; ++c) {
        if (k.animated()) k.setKey(frame_, c, rgb[c]);
        else k.setValue(c, rgb[c]);
    }
    node_->notifyChanged();
    updateValues();
    return true;
}

void KnobsWidget::setShowHidden(bool on) {
    if (showHidden_ == on) return;
    showHidden_ = on;
    {
        const QSignalBlocker block(hiddenButton_);
        hiddenButton_->setChecked(on);
    }
    signature_.clear();
    rebuild();
}

void KnobsWidget::setNode(nodes::Script* node) {
    node_ = node;
    signature_.clear();
    measureError_.clear();
    rebuild();
}

void KnobsWidget::setFrame(double frame) {
    frame_ = frame;
    measureError_.clear();
    updateValues();
}

std::string KnobsWidget::signature() const {
    std::string s;
    if (!node_) return s;
    for (const auto& k : node_->knobs()) {
        const auto& h = k->hints();
        // The knob's address too: a recompile may replace a knob by an equal one.
        s += std::to_string(reinterpret_cast<std::uintptr_t>(k.get())) + "@" + k->name() + ":" + h.typeName + ":" + std::to_string(h.arrayLength) + ":" + std::to_string(h.hasRange) +
             std::to_string(h.rangeLo) + "," + std::to_string(h.rangeHi) + ":" + h.label + ":" + h.tooltip + ":" + std::to_string(h.color) +
             std::to_string(h.hidden);
        for (const std::string& o : h.choices) s += "|" + o;
        s += ";";
    }
    if (const graph::Measurable* m = node_->measurable())
        for (const graph::NodeOutput& o : m->outputs())
            s += "out " + o.name + ":" + o.typeName + ":" + o.label + ":" + o.tooltip + ":" + std::to_string(o.hidden) + ";";
    return s;
}

void KnobsWidget::refresh() {
    if (signature() != signature_) rebuild();
    else updateValues();
}

void KnobsWidget::rebuild() {
    // Clear the grid.
    while (QLayoutItem* item = grid_->takeAt(0)) {
        delete item->widget();
        delete item->layout();
        delete item;
    }
    rows_.clear();
    signature_ = signature();
    rebuildOutputs();
    empty_->setVisible(!node_ || (node_->knobs().empty() && !node_->measurable()));
    if (!node_) return;

    int r = 0;
    int hidden = 0;
    for (const auto& kp : node_->knobs()) {
        graph::Knob& k = *kp;
        const auto& h = k.hints();
        if (h.hidden) {
            ++hidden;
            if (!showHidden_) continue;
        }
        Row row;
        row.knob = &k;
        row.label = new QLabel(QString::fromStdString(h.label.empty() ? k.name() : h.label) + (h.hidden ? " (hidden)" : ""));
        const QString what = QString("%1 %2").arg(QString::fromStdString(h.typeName), QString::fromStdString(k.name()));
        row.label->setToolTip(h.tooltip.empty() ? what : QString::fromStdString(h.tooltip) + "\n" + what);
        row.label->setContextMenuPolicy(Qt::CustomContextMenu);
        grid_->addWidget(row.label, r, 0, Qt::AlignVCenter | Qt::AlignRight);
        row.key = new QToolButton;
        row.key->setText(QString::fromUtf8("◆"));
        row.key->setToolTip("Set a key at this frame (delete it on a key frame). Right-click: more.");
        row.key->setAutoRaise(true);
        row.key->setContextMenuPolicy(Qt::CustomContextMenu);
        grid_->addWidget(row.key, r, 1, Qt::AlignVCenter);

        auto* editors = new QWidget;
        if (k.kind() == graph::KnobKind::Path) {
            // A path: drawn and edited in the viewer (Edit), keyed as a whole with the key button.
            auto* l = new QHBoxLayout(editors);
            l->setContentsMargins(0, 0, 0, 0);
            row.summary = new QLabel;
            l->addWidget(row.summary);
            auto* closed = new QCheckBox("Closed");
            closed->setObjectName("pathClosed");
            row.closed = closed;
            l->addWidget(closed);
            row.edit = new QToolButton;
            row.edit->setObjectName("editPath");
            row.edit->setText("Edit");
            row.edit->setCheckable(true);
            row.edit->setToolTip("Draw and edit this path in the viewer: click to add points (drag for handles), drag points and "
                                 "handles, click the first point to close; Shift+drag selects in a box, Ctrl+A all, arrows nudge; two or more "
                                 "selected points get a box to move, scale and rotate them; Delete removes points, Esc stops");
            l->addWidget(row.edit);
            row.width = new QDoubleSpinBox;
            row.width->setObjectName("pathWidth");
            row.width->setRange(0.0, 1000.0);
            row.width->setDecimals(3);
            row.width->setSingleStep(0.1);
            row.width->setToolTip("Width factor of the selected points (all without a selection): draw's width times this");
            row.feather = new QDoubleSpinBox;
            row.feather->setObjectName("pathFeather");
            row.feather->setRange(-10000.0, 10000.0);
            row.feather->setDecimals(2);
            row.feather->setToolTip("Feather of the selected points (all without a selection), in pixels: fill fades out "
                                    "over it (inward when negative)");
            auto* svg = new QToolButton;
            svg->setObjectName("importSvg");
            svg->setText("SVG...");
            svg->setToolTip("Replace the points with the shapes of an SVG file (paths, rects, circles, ellipses, polygons, "
                            "lines), in the file's units, y up");
            l->addWidget(svg);
            l->addWidget(new QLabel("W"));
            l->addWidget(row.width);
            l->addWidget(new QLabel("F"));
            l->addWidget(row.feather);
            l->addStretch(1);
            const std::string name = k.name();
            for (auto [box, comp] : {std::pair{row.width, 6}, std::pair{row.feather, 7}}) {
                QObject::connect(box, &QDoubleSpinBox::editingFinished, this, [this, name, box = box, comp = comp] {
                    if (Row* rr = rowFor(QString::fromStdString(name))) setPathPoints(*rr, comp, box->value());
                });
            }
            QObject::connect(closed, &QCheckBox::toggled, this, [this, name](bool on) {
                Row* rr = rowFor(QString::fromStdString(name));
                if (!rr) return;
                // The selected point's shape (the first selected) when this path is edited, else every shape.
                const int sh = pathShape(*rr);
                node_->aboutToChange();
                if (sh >= 0) rr->knob->setClosed(sh, on);
                else rr->knob->setClosed(on);
                node_->notifyChanged();
            });
            QObject::connect(svg, &QToolButton::clicked, this, [this, name] {
                const QString file = QFileDialog::getOpenFileName(this, "Import SVG", {}, "SVG files (*.svg);;All files (*)");
                if (file.isEmpty()) return;
                QString note;
                if (const QString err = importSvg(QString::fromStdString(name), file, &note); !err.isEmpty())
                    QMessageBox::warning(this, "Import SVG", err);
                else if (!note.isEmpty())
                    QMessageBox::information(this, "Import SVG", note);
            });
            QObject::connect(row.edit, &QToolButton::toggled, this, [this, name](bool on) {
                const QString n = QString::fromStdString(name);
                if (on) setPathEditing(n);
                else if (pathEditing_ == n) setPathEditing({});
            });
        } else if (h.arrayLength > 0) {
            auto* l = new QHBoxLayout(editors);
            l->setContentsMargins(0, 0, 0, 0);
            l->addWidget(new QLabel(QString("%1 x %2 (from key files or code)").arg(h.arrayLength).arg(QString::fromStdString(h.typeName))));
            row.key->setEnabled(false);
        } else if (k.kind() == graph::KnobKind::Text && h.typeName == "display") {
            // A display and a view of the config: the knob holds "display\nview".
            auto* l = new QHBoxLayout(editors);
            l->setContentsMargins(0, 0, 0, 0);
            const auto config = color::Config::current();
            auto* display = new QComboBox;
            auto* view = new QComboBox;
            display->setObjectName("display");
            view->setObjectName("view");
            for (const std::string& d : config->displays()) display->addItem(QString::fromStdString(d));
            display->setToolTip("A display of the OCIO config (" + QString::fromStdString(config->source()) + ")");
            const QString name = QString::fromStdString(k.name());
            auto apply = [this, name] {
                Row* rr = rowFor(name);
                if (!rr || !rr->display) return;
                node_->aboutToChange();
                (void)rr->knob->setTextLink({});  // a value chosen replaces a link
                rr->knob->setText((rr->display->currentText() + "\n" + rr->view->currentText()).toStdString());
                node_->notifyChanged();
            };
            connect(display, &QComboBox::currentTextChanged, this, [this, name, apply](const QString& d) {
                Row* rr = rowFor(name);
                if (!rr || !rr->view) return;
                {
                    const QSignalBlocker block(rr->view);
                    rr->view->clear();
                    const auto cfg = color::Config::current();
                    for (const std::string& v : cfg->views(d.toStdString())) rr->view->addItem(QString::fromStdString(v));
                    rr->view->setCurrentText(QString::fromStdString(cfg->defaultView(d.toStdString())));
                }
                apply();
            });
            connect(view, &QComboBox::currentTextChanged, this, [apply](const QString&) { apply(); });
            l->addWidget(display, 1);
            l->addWidget(view, 1);
            row.display = display;
            row.view = view;
            row.key->setEnabled(false);
            row.key->setToolTip("A display isn't animatable");
        } else if (k.kind() == graph::KnobKind::Text && h.typeName == "channel") {
            // A channel: the input's channels (`from`, else the first input), the default first;
            // editable, so a channel the input doesn't have yet can be typed.
            auto* l = new QHBoxLayout(editors);
            l->setContentsMargins(0, 0, 0, 0);
            auto* box = new QComboBox;
            box->setObjectName("channel");
            box->setEditable(true);
            box->setInsertPolicy(QComboBox::NoInsert);
            box->setToolTip(QString("A channel of the input '%1'; type a name for one it doesn't have yet")
                                .arg(QString::fromStdString(h.from.empty() ? std::string("(the first input)") : h.from)));
            const QString name = QString::fromStdString(k.name());
            auto set = [this, name](const QString& channel) {
                Row* rr = rowFor(name);
                if (!rr || !rr->text || QString::fromStdString(rr->knob->text()) == channel) return;
                node_->aboutToChange();
                (void)rr->knob->setTextLink({});  // a value chosen replaces a link
                rr->knob->setText(channel.toStdString());
                node_->notifyChanged();
            };
            connect(box, qOverload<int>(&QComboBox::activated), this, [this, name, set](int i) {
                Row* rr = rowFor(name);
                if (rr && rr->text) set(rr->text->itemData(i).toString());
            });
            connect(box->lineEdit(), &QLineEdit::editingFinished, this, [this, name, set] {
                Row* rr = rowFor(name);
                if (!rr || !rr->text) return;
                const QString typed = rr->text->currentText().trimmed();
                const int i = rr->text->findText(typed);
                set(i >= 0 ? rr->text->itemData(i).toString() : typed);
            });
            l->addWidget(box, 1);
            row.text = box;
            row.key->setEnabled(false);  // not animatable
            row.key->setToolTip("A channel isn't animatable");
        } else if (k.kind() == graph::KnobKind::Text) {
            // A colorspace: the config's colorspaces, the script's default first.
            auto* l = new QHBoxLayout(editors);
            l->setContentsMargins(0, 0, 0, 0);
            auto* box = new QComboBox;
            const auto config = color::Config::current();
            const std::string def = k.defaultText().empty() ? config->workingSpace() : k.defaultText();
            box->addItem(QString("default (%1)").arg(QString::fromStdString(def)), QString());
            for (const std::string& c : config->colorSpaces()) box->addItem(QString::fromStdString(c), QString::fromStdString(c));
            box->setToolTip("A colorspace of the OCIO config (" + QString::fromStdString(config->source()) + ")");
            const QString name = QString::fromStdString(k.name());
            connect(box, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, name](int) {
                Row* rr = rowFor(name);
                if (!rr || !rr->text) return;
                node_->aboutToChange();
                (void)rr->knob->setTextLink({});  // a value chosen replaces a link
                rr->knob->setText(rr->text->currentData().toString().toStdString());
                node_->notifyChanged();
            });
            l->addWidget(box, 1);
            row.text = box;
            row.key->setEnabled(false);  // not animatable
            row.key->setToolTip("A colorspace isn't animatable");
        } else if (h.typeName == "camera" && k.components() == expr::kCameraComponents) {
            // translate / rotate (x y z), the rotation order, focal and haperture, labelled.
            auto* g = new QGridLayout(editors);
            g->setContentsMargins(0, 0, 0, 0);
            g->setHorizontalSpacing(4);
            const QString name = QString::fromStdString(k.name());
            row.fields.assign(expr::kCameraComponents, nullptr);
            auto sub = [&](const char* text, int gr, int gc = 0) {
                auto* l = new QLabel(text);
                l->setStyleSheet("color: #a0a0a8;");
                g->addWidget(l, gr, gc, Qt::AlignRight);
            };
            auto number = [&](int i, int gr, int gc, double step) {
                auto* d = new QDoubleSpinBox;
                d->setRange(-1e12, 1e12);
                d->setDecimals(4);
                d->setKeyboardTracking(false);
                d->setSingleStep(step);
                d->setMinimumWidth(70);
                connect(d, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this, i, name](double v) {
                    if (Row* rr = rowFor(name)) apply(*rr, i, v);
                });
                g->addWidget(d, gr, gc);
                row.fields[static_cast<std::size_t>(i)] = d;
            };
            sub("translate", 0);
            for (int i = 0; i < 3; ++i) number(expr::kCamTx + i, 0, 1 + i, 1.0);
            sub("rotate", 1);
            for (int i = 0; i < 3; ++i) number(expr::kCamRx + i, 1, 1 + i, 1.0);
            sub("order", 2);
            auto* order = new QComboBox;
            for (std::string_view o : expr::kRotOrderNames) order->addItem(QString::fromUtf8(o.data(), int(o.size())).toUpper());
            order->setToolTip("Rotation order: ZXY rotates about Z first, then X, then Y (Nuke's default)");
            connect(order, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, name](int v) {
                if (Row* rr = rowFor(name)) apply(*rr, expr::kCamOrder, v);
            });
            g->addWidget(order, 2, 1);
            row.fields[expr::kCamOrder] = order;
            sub("focal", 3);
            number(expr::kCamFocal, 3, 1, 1.0);
            sub("haperture", 3, 2);
            number(expr::kCamHaperture, 3, 3, 0.1);
            for (int c = 1; c <= 3; ++c) g->setColumnStretch(c, 1);
        } else if (h.typeName == "circle" && k.components() == expr::kCircleComponents) {
            // center (x y), radius (w h), rotation (turns), labelled; dragged in the viewer too.
            auto* g = new QGridLayout(editors);
            g->setContentsMargins(0, 0, 0, 0);
            g->setHorizontalSpacing(4);
            const QString name = QString::fromStdString(k.name());
            row.fields.assign(expr::kCircleComponents, nullptr);
            auto sub = [&](const char* text, int gr) {
                auto* l = new QLabel(text);
                l->setStyleSheet("color: #a0a0a8;");
                g->addWidget(l, gr, 0, Qt::AlignRight);
            };
            auto number = [&](int i, int gr, int gc, double step, const char* tip) {
                auto* d = new QDoubleSpinBox;
                d->setRange(-1e12, 1e12);
                d->setDecimals(i == expr::kCircleRotation ? 4 : 2);
                d->setKeyboardTracking(false);
                d->setSingleStep(step);
                d->setMinimumWidth(70);
                d->setToolTip(tip);
                connect(d, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this, i, name](double v) {
                    if (Row* rr = rowFor(name)) apply(*rr, i, v);
                });
                d->setContextMenuPolicy(Qt::CustomContextMenu);
                connect(d, &QWidget::customContextMenuRequested, this, [this, i, d, name](const QPoint& p) {
                    if (Row* rr = rowFor(name)) menu(*rr, d->mapToGlobal(p), i);
                });
                g->addWidget(d, gr, gc);
                row.fields[static_cast<std::size_t>(i)] = d;
            };
            sub("center", 0);
            number(expr::kCircleCx, 0, 1, 1.0, "Center x (pixels)");
            number(expr::kCircleCy, 0, 2, 1.0, "Center y (pixels, up)");
            sub("radius", 1);
            number(expr::kCircleRx, 1, 1, 1.0, "Radius along the circle's own x (pixels)");
            number(expr::kCircleRy, 1, 2, 1.0, "Radius along the circle's own y (pixels)");
            sub("rotation", 2);
            number(expr::kCircleRotation, 2, 1, 0.01, "Rotation in turns: 1 = 360 degrees, counter-clockwise");
            for (int c = 1; c <= 2; ++c) g->setColumnStretch(c, 1);
        } else {
            auto* g = new QGridLayout(editors);
            g->setContentsMargins(0, 0, 0, 0);
            g->setHorizontalSpacing(4);
            const bool scalar = k.components() == 1;
            for (int i = 0; i < k.components(); ++i) {
                QWidget* field = nullptr;
                if (k.kind() == graph::KnobKind::Bool) {
                    auto* c = new QCheckBox;
                    connect(c, &QCheckBox::toggled, this, [this, i, name = QString::fromStdString(k.name())](bool on) {
                        if (Row* rr = rowFor(name)) apply(*rr, i, on ? 1.0 : 0.0);
                    });
                    field = c;
                } else if (!h.choices.empty()) {  // `param choice`: a menu of the options, the value their index
                    auto* c = new QComboBox;
                    for (const std::string& o : h.choices) c->addItem(QString::fromStdString(o));
                    connect(c, qOverload<int>(&QComboBox::activated), this, [this, i, name = QString::fromStdString(k.name())](int v) {
                        if (Row* rr = rowFor(name)) apply(*rr, i, v);
                    });
                    field = c;
                } else if (k.kind() == graph::KnobKind::Int) {
                    auto* s = new QSpinBox;
                    s->setRange(std::numeric_limits<int>::min(), std::numeric_limits<int>::max());
                    s->setKeyboardTracking(false);
                    connect(s, qOverload<int>(&QSpinBox::valueChanged), this, [this, i, name = QString::fromStdString(k.name())](int v) {
                        if (Row* rr = rowFor(name)) apply(*rr, i, v);
                    });
                    field = s;
                } else {
                    auto* s = new QDoubleSpinBox;
                    s->setRange(-1e12, 1e12);
                    s->setDecimals(4);
                    s->setKeyboardTracking(false);
                    s->setSingleStep(h.hasRange ? (h.rangeHi - h.rangeLo) / 100.0 : 0.01);
                    connect(s, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this, i, name = QString::fromStdString(k.name())](double v) {
                        if (Row* rr = rowFor(name)) apply(*rr, i, v);
                    });
                    field = s;
                }
                field->setMinimumWidth(70);
                // Right-click: expressions on this component, then the key actions.
                field->setContextMenuPolicy(Qt::CustomContextMenu);
                connect(field, &QWidget::customContextMenuRequested, this, [this, i, field, name = QString::fromStdString(k.name())](const QPoint& p) {
                    if (Row* rr = rowFor(name)) menu(*rr, field->mapToGlobal(p), i);
                });
                // Matrices: rows of fields; vectors and scalars: one line.
                const int gr = h.cols > 1 ? i / h.cols : 0, gc = h.cols > 1 ? i % h.cols : i;
                g->addWidget(field, gr, gc + (scalar ? 1 : 0));
                row.fields.push_back(field);
            }
            if (scalar && k.kind() != graph::KnobKind::Bool && h.choices.empty()) {
                row.slider = new QSlider(Qt::Horizontal);
                row.slider->setRange(0, kSliderSteps);
                row.sliderLo = h.rangeLo;
                row.sliderHi = h.rangeHi;
                g->addWidget(row.slider, 0, 0);
                g->setColumnStretch(0, 3);
                g->setColumnStretch(1, 1);
                connect(row.slider, &QSlider::valueChanged, this, [this, name = QString::fromStdString(k.name())](int s) {
                    Row* rr = rowFor(name);
                    if (!rr) return;
                    double v = rr->sliderLo + (rr->sliderHi - rr->sliderLo) * s / kSliderSteps;
                    if (rr->knob->kind() == graph::KnobKind::Int) v = std::round(v);
                    apply(*rr, 0, v);
                });
            }
        }
        // A colour param: a swatch after its fields (the colour as the viewer shows it), click to pick.
        if (h.color && k.components() >= 3 && h.arrayLength == 0 && k.kind() == graph::KnobKind::Real) {
            row.swatch = new QToolButton;
            row.swatch->setObjectName("swatch");
            row.swatch->setFixedSize(28, 20);
            row.swatch->setToolTip("The colour as the viewer's display shows it; click to pick (in display values)");
            if (auto* g = qobject_cast<QGridLayout*>(editors->layout())) g->addWidget(row.swatch, 0, g->columnCount());
            connect(row.swatch, &QToolButton::clicked, this, [this, name = QString::fromStdString(k.name())] {
                Row* rr = rowFor(name);
                if (!rr) return;
                const QColor picked = QColorDialog::getColor(rr->swatch->property("swatch").value<QColor>(), this,
                                                             "Colour of " + QString::fromStdString(rr->knob->hints().label.empty() ? rr->knob->name() : rr->knob->hints().label));
                if (picked.isValid()) setColorFromDisplay(name, picked);
            });
            row.dropper = new QToolButton;
            row.dropper->setObjectName("eyedropper");
            row.dropper->setText("Pick");
            row.dropper->setCheckable(true);
            row.dropper->setChecked(QString::fromStdString(k.name()) == colorPicking_);
            row.dropper->setToolTip("Pick the colour in the viewer: click a pixel, or drag a box for its average (scene-linear values); Escape stops");
            if (auto* g = qobject_cast<QGridLayout*>(editors->layout())) g->addWidget(row.dropper, 0, g->columnCount());
            connect(row.dropper, &QToolButton::toggled, this, [this, name = QString::fromStdString(k.name())](bool on) {
                setColorPicking(on ? name : QString());
                Q_EMIT colorPickToggled(name, on);
            });
        }
        if (!h.tooltip.empty())
            for (QWidget* f : row.fields)
                if (f) f->setToolTip(QString::fromStdString(h.tooltip));
        grid_->addWidget(editors, r, 2);
        const QString name = QString::fromStdString(k.name());
        connect(row.key, &QToolButton::clicked, this, [this, name] {
            if (Row* rr = rowFor(name)) keyPressed(*rr);
        });
        auto popup = [this, name](QWidget* from) {
            return [this, name, from](const QPoint& p) {
                if (Row* rr = rowFor(name)) menu(*rr, from->mapToGlobal(p));
            };
        };
        connect(row.label, &QLabel::customContextMenuRequested, this, popup(row.label));
        for (QComboBox* c : {row.text, row.display, row.view}) {  // text params: Set link... on the menus too
            if (!c) continue;
            c->setContextMenuPolicy(Qt::CustomContextMenu);
            connect(c, &QComboBox::customContextMenuRequested, this, popup(c));
        }
        connect(row.key, &QToolButton::customContextMenuRequested, this, popup(row.key));
        rows_.push_back(row);
        ++r;
    }
    hiddenButton_->setVisible(hidden > 0);
    hiddenButton_->setText(showHidden_ ? QString("Hide %1 hidden").arg(hidden) : QString("Show %1 hidden").arg(hidden));
    // The path being edited: still checked if its row is there, else editing stops.
    if (!pathEditing_.isEmpty()) {
        const bool still = std::any_of(rows_.begin(), rows_.end(), [&](const Row& x) { return x.edit && QString::fromStdString(x.knob->name()) == pathEditing_; });
        if (still) {
            for (Row& x : rows_)
                if (x.edit) {
                    const QSignalBlocker block(x.edit);
                    x.edit->setChecked(QString::fromStdString(x.knob->name()) == pathEditing_);
                }
        } else {
            setPathEditing({});
        }
    }
    updateValues();
}

bool KnobsWidget::onKey(const graph::Knob& k) const {
    for (int i = 0; i < k.components(); ++i)
        for (const graph::Key& key : k.curve(i).keys())
            if (key.frame == frame_) return true;
    return false;
}

void KnobsWidget::setPathEditing(const QString& knob) {
    const QString before = pathEditing_;
    pathEditing_ = knob;
    for (Row& row : rows_)
        if (row.edit) {
            const QSignalBlocker block(row.edit);
            row.edit->setChecked(QString::fromStdString(row.knob->name()) == knob);
        }
    if (!before.isEmpty() && before != knob) Q_EMIT pathEditToggled(before, false);
    if (!knob.isEmpty() && before != knob) Q_EMIT pathEditToggled(knob, true);
}

void KnobsWidget::setPathSelection(std::vector<int> points) {
    pathSelection_ = std::move(points);
    updateValues();
}

int KnobsWidget::pathShape(const Row& row) const {
    const graph::Knob& k = *row.knob;
    if (QString::fromStdString(k.name()) != pathEditing_) return -1;
    for (int i : pathSelection_)
        if (i < k.pathPoints()) return k.shapeOf(i);
    return -1;
}

void KnobsWidget::setPathPoints(Row& row, int component, double v) {
    graph::Knob& k = *row.knob;
    const int n = k.pathPoints();
    if (n == 0) return;
    const bool editing = QString::fromStdString(k.name()) == pathEditing_;
    std::vector<int> pts;
    if (editing)
        for (int i : pathSelection_)
            if (i < n) pts.push_back(i);
    if (pts.empty())
        for (int i = 0; i < n; ++i) pts.push_back(i);
    std::vector<double> values(std::size_t(k.components()));
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto x = known(k, int(i));
        if (!x) return updateValues();  // not measured yet: nothing to write back
        values[i] = *x;
    }
    bool changed = false;
    for (int i : pts) {
        double& x = values[std::size_t(i) * graph::kPathComponents + std::size_t(component)];
        changed |= x != v;
        x = v;
    }
    if (!changed) return;
    node_->aboutToChange();
    if (k.animated()) k.setKeys(frame_, values);  // the whole shape keyed, as the viewer's edits
    else k.setValues(values);
    node_->notifyChanged();
    updateValues();
}

std::optional<double> KnobsWidget::known(const graph::Knob& k, int i) const {
    if (!evaluator_) return k.value(frame_, i);
    graph::RenderContext ctx;
    ctx.frame = frame_;
    ctx.measures = &evaluator_->knownMeasures();
    return k.knownValue(frame_, i, ctx);
}

void KnobsWidget::setMeasures(const render::Evaluator* evaluator) {
    evaluator_ = evaluator;
    updateValues();
}

void KnobsWidget::refreshMeasured() { updateValues(true); }

void KnobsWidget::setMeasureError(const QString& error) {
    if (error == measureError_) return;
    measureError_ = error;
    updateValues(true);
}

QString KnobsWidget::withError(const QString& tip) const {
    if (measureError_.isEmpty()) return tip;
    return "Couldn't be measured: " + measureError_ + (tip.isEmpty() ? "" : "\n" + tip);
}

void KnobsWidget::rebuildOutputs() {
    while (QLayoutItem* item = outputGrid_->takeAt(0)) {
        delete item->widget();
        delete item->layout();
        delete item;
    }
    outputs_.clear();
    const graph::Measurable* m = node_ ? node_->measurable() : nullptr;
    int r = 0;
    for (const graph::NodeOutput& o : m ? m->outputs() : std::vector<graph::NodeOutput>{}) {
        if (o.hidden) continue;
        OutputRow row;
        row.name = QString::fromStdString(o.name);
        row.first = o.first;
        row.integer = o.integer;
        row.label = new QLabel(QString::fromStdString(o.label.empty() ? o.name : o.label));
        const QString what = QString("%1 %2 (measured)").arg(QString::fromStdString(o.typeName), row.name);
        row.label->setToolTip(o.tooltip.empty() ? what : QString::fromStdString(o.tooltip) + "\n" + what);
        outputGrid_->addWidget(row.label, r, 0, Qt::AlignVCenter | Qt::AlignRight);
        auto* fields = new QWidget;
        auto* l = new QHBoxLayout(fields);
        l->setContentsMargins(0, 0, 0, 0);
        l->setSpacing(4);
        for (int i = 0; i < o.components; ++i) {
            auto* f = new QLineEdit;
            f->setObjectName("output");
            f->setReadOnly(true);  // selectable, for copying
            f->setMinimumWidth(70);
            f->setStyleSheet("QLineEdit { color: #9a9aa2; background: transparent; border: 1px solid #45454b; }");
            f->setToolTip(row.label->toolTip());
            l->addWidget(f, 1);
            row.fields.push_back(f);
        }
        outputGrid_->addWidget(fields, r, 1);
        outputs_.push_back(row);
        ++r;
    }
    measuredHeading_->setVisible(!outputs_.empty());
}

void KnobsWidget::updateOutputs() {
    if (outputs_.empty()) return;
    std::shared_ptr<const graph::MeasureValues> values;
    if (evaluator_) {
        graph::RenderContext ctx;
        ctx.frame = frame_;
        values = evaluator_->knownMeasures().values(*node_, ctx);
    }
    waiting_ |= !values;
    for (OutputRow& row : outputs_)
        for (std::size_t i = 0; i < row.fields.size(); ++i) {
            const double v = values ? values->at(std::size_t(row.first) + i) : 0.0;
            const QString text = !values ? dash() : row.integer ? QString::number(v, 'f', 0) : QString::number(v, 'g', 7);
            if (row.fields[i]->text() != text) row.fields[i]->setText(text);  // a selection stays
            row.fields[i]->setToolTip(values ? row.label->toolTip() : withError(row.label->toolTip()));
        }
}

void KnobsWidget::updateValues(bool measuredOnly) {
    waiting_ = false;
    updateOutputs();
    for (Row& row : rows_) {
        const graph::Knob& k = *row.knob;
        bool reaches = false;
        for (int c = 0; c < k.components() && !reaches; ++c) reaches = k.reachesOutput(c);
        const bool did = std::exchange(row.measured, reaches);  // its source may have gone since
        if (measuredOnly && !reaches && !did) continue;
        updateSwatch(row);
        if (row.summary) {
            const int shapes = int(k.shapes().size());
            row.summary->setText(QString("%1 point%2").arg(k.pathPoints()).arg(k.pathPoints() == 1 ? "" : "s") +
                                 (shapes > 1 ? QString(", %1 shapes").arg(shapes) : QString()));
            if (auto* c = qobject_cast<QCheckBox*>(row.closed)) {
                const QSignalBlocker block(c);
                const int sh = pathShape(row);
                c->setChecked(k.closed(sh >= 0 ? sh : 0));
                c->setToolTip(shapes > 1 ? (sh >= 0 ? QString("Closes shape %1 (the selected point's)").arg(sh + 1)
                                                    : QString("Closes every shape (select a point in the viewer for one)"))
                                         : QString());
            }
            const QString st = !k.animated() ? "constant" : onKey(k) ? "key" : "animated";
            row.key->setStyleSheet(st == "key" ? "color: #6fd0e0;" : st == "animated" ? "color: #7f9be0;" : QString());
            // Width and feather: the first selected point's (the first point's without one).
            int first = 0;
            if (QString::fromStdString(k.name()) == pathEditing_)
                for (int i : pathSelection_)
                    if (i < k.pathPoints()) {
                        first = i;
                        break;
                    }
            const bool any = k.pathPoints() > 0;
            for (auto [box, comp] : {std::pair{row.width, 6}, std::pair{row.feather, 7}}) {
                const QSignalBlocker block(box);
                box->setEnabled(any);
                if (any && !box->hasFocus()) {
                    const auto v = known(k, first * graph::kPathComponents + comp);
                    if (v) box->setValue(*v);
                    else box->setEnabled(false);
                }
            }
            for (int i = 0; i < k.components(); ++i) waiting_ |= k.reachesOutput(i) && !known(k, i);
            continue;
        }
        if (row.display) {
            const QSignalBlocker b1(row.display), b2(row.view);
            const auto config = color::Config::current();
            const std::string t = k.textValue();  // a link's: the linked param's
            const std::size_t nl = t.find('\n');
            std::string d = nl == std::string::npos ? std::string() : t.substr(0, nl);
            std::string v = nl == std::string::npos ? std::string() : t.substr(nl + 1);
            if (d.empty()) d = config->defaultDisplay();
            if (v.empty()) v = config->defaultView(d);
            row.display->setCurrentText(QString::fromStdString(d));
            row.view->clear();
            for (const std::string& x : config->views(d)) row.view->addItem(QString::fromStdString(x));
            row.view->setCurrentText(QString::fromStdString(v));
            linkLook(row.display, k), linkLook(row.view, k);
            continue;
        }
        if (row.text && k.hints().typeName == "channel") {
            // The input's channels now (connections change), the default first.
            const QSignalBlocker block(row.text);
            const QString t = QString::fromStdString(k.textLink().empty() ? k.text() : k.textValue());
            row.text->clear();
            row.text->addItem(QString("default (%1)").arg(QString::fromStdString(k.defaultText())), QString());
            for (const QString& c : channelsFor(k)) row.text->addItem(c, c);
            int i = row.text->findData(t);
            if (i < 0) {
                row.text->addItem(t + " (not in the input)", t);
                i = row.text->count() - 1;
            }
            row.text->setCurrentIndex(i);
            linkLook(row.text, k);
            continue;
        }
        if (row.text) {
            const QSignalBlocker block(row.text);
            const QString t = QString::fromStdString(k.textLink().empty() ? k.text() : k.textValue());
            int i = row.text->findData(t);
            if (i < 0) {  // not in the config (a scene from elsewhere): shown so it stays visible
                row.text->addItem(t + " (not in the config)", t);
                i = row.text->count() - 1;
            }
            row.text->setCurrentIndex(i);
            linkLook(row.text, k);
            continue;
        }
        const QString st = !k.animated() ? "constant" : onKey(k) ? "key" : "animated";
        row.key->setStyleSheet(st == "key" ? "color: #6fd0e0;" : st == "animated" ? "color: #7f9be0;" : QString());
        for (std::size_t i = 0; i < row.fields.size(); ++i) {
            QWidget* f = row.fields[i];
            const auto value = known(k, static_cast<int>(i));
            const double v = value.value_or(0.0);
            row.unknown.resize(row.fields.size());
            row.unknown[i] = !value;
            const QSignalBlocker block(f);
            // A dash (a box's special text shows at its minimum) while the value isn't known.
            auto show = [&](auto* box, auto number) {
                box->setSpecialValueText(value ? QString() : dash());
                box->setValue(value ? number : box->minimum());
            };
            if (auto* c = qobject_cast<QCheckBox*>(f)) {
                c->setTristate(!value);
                c->setCheckState(!value ? Qt::PartiallyChecked : v != 0.0 ? Qt::Checked : Qt::Unchecked);
            } else if (auto* s = qobject_cast<QSpinBox*>(f)) show(s, static_cast<int>(v));
            else if (auto* d = qobject_cast<QDoubleSpinBox*>(f)) show(d, v);
            else if (auto* o = qobject_cast<QComboBox*>(f); o && !value) o->setCurrentIndex(-1);
            else if (auto* o = qobject_cast<QComboBox*>(f))  // a camera's rotation order, a choice
                o->setCurrentIndex(std::isnan(v) ? 0 : static_cast<int>(std::clamp(std::round(v), 0.0, double(o->count() - 1))));
            const std::string& ex = k.expression(static_cast<int>(i));
            if (!qobject_cast<QCheckBox*>(f)) tint(f, !ex.empty() ? QString("expression") : k.animated(static_cast<int>(i)) ? st : QString("constant"));
            const QString tip = ex.empty() ? QString() : "= " + QString::fromStdString(ex);
            f->setToolTip(value ? tip : withError(tip));
        }
        if (!row.fields.empty()) {
            waiting_ |= row.waits();
            row.key->setEnabled(!row.waits() || onKey(k));  // a dash can't be keyed
        }
        if (row.slider) row.slider->setEnabled(!row.waits());
        if (row.slider && !row.waits()) {
            const double v = known(k, 0).value_or(0.0);
            // Without a range hint: 0..1, widened to show the value.
            if (!k.hints().hasRange) {
                row.sliderLo = std::min(0.0, std::floor(v));
                row.sliderHi = std::max({1.0, std::ceil(v), row.sliderLo + 1.0});
            }
            const QSignalBlocker block(row.slider);
            row.slider->setValue(static_cast<int>(std::lround(std::clamp((v - row.sliderLo) / (row.sliderHi - row.sliderLo), 0.0, 1.0) * kSliderSteps)));
        }
    }
}

void KnobsWidget::apply(Row& row, int i, double v) {
    if (row.unknown[static_cast<std::size_t>(i)]) return updateValues();  // shows a dash: no value to change yet
    graph::Knob& k = *row.knob;
    node_->aboutToChange();  // stops a background render reading the knob
    if (k.animated()) k.setKey(frame_, i, v);  // auto-key, as in Nuke
    else k.setValue(i, v);
    node_->notifyChanged();  // re-renders; refresh() then shows the new state
    updateValues();
}

std::optional<std::vector<double>> KnobsWidget::knownValues(const graph::Knob& k) const {
    std::vector<double> out;
    for (int i = 0; i < k.components(); ++i) {
        const auto v = known(k, i);
        if (!v) return std::nullopt;
        out.push_back(*v);
    }
    return out;
}

bool KnobsWidget::keyPressed(Row& row) {
    graph::Knob& k = *row.knob;
    const bool remove = onKey(k);
    const auto now = knownValues(k);
    if (!remove && !now) return false;  // shows a dash: no value to key yet
    node_->aboutToChange();
    for (int i = 0; i < k.components(); ++i) {
        if (remove) k.removeKey(frame_, i);
        else k.setKey(frame_, i, (*now)[std::size_t(i)]);
    }
    node_->notifyChanged();
    updateValues();
    return true;
}

void KnobsWidget::menu(Row& row, const QPoint& globalPos, int component) {
    graph::Knob& k = *row.knob;
    QMenu m(this);
    QAction* setExpr = nullptr;
    QAction* removeExpr = nullptr;
    if (k.kind() == graph::KnobKind::Text) {  // a colorspace or display: a link to another of its kind
        QAction* setLink = m.addAction("Set link...");
        QAction* removeLink = m.addAction("Remove link");
        removeLink->setEnabled(!k.textLink().empty());
        QAction* chosen = m.exec(globalPos);
        const QString name = QString::fromStdString(k.name());
        if (chosen == setLink) {
            bool ok = false;
            const QString text = QInputDialog::getText(this, "Link", QString("%1 shows another %2 param, e.g. grade.%1:").arg(name, QString::fromStdString(k.hints().typeName)),
                                                       QLineEdit::Normal, QString::fromStdString(k.textLink()), &ok);
            if (!ok) return;
            if (const QString err = setExpression(name, -1, text); !err.isEmpty()) QMessageBox::warning(this, "Link", err);
        } else if (chosen == removeLink) {
            setExpression(name, -1, {});
        }
        return;
    }
    if (component >= 0) {
        setExpr = m.addAction("Set expression...");
        removeExpr = m.addAction("Remove expression");
        removeExpr->setEnabled(!k.expression(component).empty());
        m.addSeparator();
    }
    QAction* set = m.addAction("Set key");
    QAction* del = m.addAction("Delete key");
    del->setEnabled(onKey(k));
    QAction* clear = m.addAction("Remove animation");
    clear->setEnabled(k.animated());
    if (!knownValues(k)) {  // shows a dash: no value to key or keep yet
        set->setEnabled(false);
        clear->setEnabled(false);
    }
    QAction* chosen = m.exec(globalPos);
    if (!chosen) return;
    const QString name = QString::fromStdString(k.name());
    if (chosen == setExpr) {
        const QStringList words = expressionCompletions();
        QInputDialog dlg(this);
        dlg.setWindowTitle("Expression");
        dlg.setLabelText(QString("%1 (component %2), e.g. other.%1 * 2 + frame * 0.1:").arg(name).arg(component));
        dlg.setTextValue(QString::fromStdString(k.expression(component)));
        if (auto* edit = dlg.findChild<QLineEdit*>()) {
            auto* completer = new QCompleter(words, edit);
            completer->setCaseSensitivity(Qt::CaseInsensitive);
            edit->setCompleter(completer);
        }
        if (dlg.exec() != QDialog::Accepted) return;
        const QString text = dlg.textValue();
        if (const QString err = setExpression(name, component, text); !err.isEmpty()) QMessageBox::warning(this, "Expression", err);
        return;
    }
    if (chosen == removeExpr) {
        setExpression(name, component, {});
        return;
    }
    const auto now = knownValues(k);  // as they are now: the menu was open meanwhile
    if (chosen != del && !now) return;
    node_->aboutToChange();
    if (chosen == set) {
        for (int i = 0; i < k.components(); ++i) k.setKey(frame_, i, (*now)[std::size_t(i)]);
    } else if (chosen == del) {
        for (int i = 0; i < k.components(); ++i) k.removeKey(frame_, i);
    } else if (chosen == clear) {
        k.setValues(*now);  // constants at this frame's values
    }
    node_->notifyChanged();
    updateValues();
}

namespace {
// SVG lengths and number lists: "12", "12.5px", "1e2"; units other than px are taken as user units.
double svgNumber(const QString& text, bool* ok = nullptr) {
    QString t = text.trimmed();
    if (t.endsWith("px")) t.chop(2);
    return t.toDouble(ok);
}
std::vector<double> svgNumbers(const QString& text) {
    std::vector<double> out;
    static const QRegularExpression number(R"([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)");
    for (auto it = number.globalMatch(text); it.hasNext();) out.push_back(it.next().captured(0).toDouble());
    return out;
}
// An SVG transform: x' = a x + c y + e, y' = b x + d y + f.
struct SvgMatrix {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    bool identity() const { return a == 1 && b == 0 && c == 0 && d == 1 && e == 0 && f == 0; }
    SvgMatrix operator*(const SvgMatrix& m) const {  // this after m
        return {a * m.a + c * m.b, b * m.a + d * m.b, a * m.c + c * m.d, b * m.c + d * m.d, a * m.e + c * m.f + e, b * m.e + d * m.f + f};
    }
};
// A transform attribute ("translate(10 20) rotate(30, 5, 5) scale(2)"): the list applied right
// to left; nullopt for an unknown function or a wrong number of arguments.
std::optional<SvgMatrix> svgTransform(const QString& text) {
    SvgMatrix m;
    static const QRegularExpression item(R"(([A-Za-z]+)\s*\(([^)]*)\))");
    constexpr double rad = 3.14159265358979323846 / 180.0;
    QString rest = text;
    for (auto it = item.globalMatch(text); it.hasNext();) {
        const auto match = it.next();
        const QString fn = match.captured(1);
        const std::vector<double> v = svgNumbers(match.captured(2));
        SvgMatrix t;
        if (fn == "matrix" && v.size() == 6) t = {v[0], v[1], v[2], v[3], v[4], v[5]};
        else if (fn == "translate" && (v.size() == 1 || v.size() == 2)) t = {1, 0, 0, 1, v[0], v.size() == 2 ? v[1] : 0.0};
        else if (fn == "scale" && (v.size() == 1 || v.size() == 2)) t = {v[0], 0, 0, v.size() == 2 ? v[1] : v[0], 0, 0};
        else if (fn == "rotate" && (v.size() == 1 || v.size() == 3)) {
            const double cs = std::cos(v[0] * rad), sn = std::sin(v[0] * rad);
            t = {cs, sn, -sn, cs, 0, 0};
            if (v.size() == 3) t = SvgMatrix{1, 0, 0, 1, v[1], v[2]} * t * SvgMatrix{1, 0, 0, 1, -v[1], -v[2]};
        } else if (fn == "skewX" && v.size() == 1) t = {1, 0, std::tan(v[0] * rad), 1, 0, 0};
        else if (fn == "skewY" && v.size() == 1) t = {1, std::tan(v[0] * rad), 0, 1, 0, 0};
        else return std::nullopt;
        m = m * t;
        rest.replace(match.captured(0), " ");
    }
    if (!rest.trimmed().remove(',').trimmed().isEmpty()) return std::nullopt;  // text that isn't a transform
    return m;
}
// Points and handles through m (handles by its linear part), then y flipped about `height`.
void svgPlace(graph::ShapePoints& s, const SvgMatrix& m, double height) {
    for (std::size_t i = 0; i + graph::kPathComponents <= s.points.size(); i += graph::kPathComponents) {
        double* p = &s.points[i];
        const double x = p[0], y = p[1];
        p[0] = m.a * x + m.c * y + m.e;
        p[1] = m.b * x + m.d * y + m.f;
        for (int h = 2; h <= 4; h += 2) {
            const double hx = p[h], hy = p[h + 1];
            p[h] = m.a * hx + m.c * hy;
            p[h + 1] = m.b * hx + m.d * hy;
        }
        if (height > 0.0) {
            p[1] = height - p[1];
            p[3] = -p[3];
            p[5] = -p[5];
        }
    }
}
}  // namespace

QString KnobsWidget::importSvg(const QString& knob, const QString& file, QString* note) {
    if (!node_) return "no node";
    const graph::Knob* k = node_->knob(knob.toStdString());
    if (!k || k->kind() != graph::KnobKind::Path) return QString("'%1' is not a path param").arg(knob);
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) return QString("can't read %1: %2").arg(file, f.errorString());
    QXmlStreamReader xml(&f);
    double height = 0.0;  // y flips to height - y (the viewBox's bottom edge, or the height)
    std::vector<graph::ShapePoints> shapes;
    // Per open element: the transform from its units to the file's (nullopt: one that couldn't be read).
    std::vector<std::optional<SvgMatrix>> stack;
    int skipped = 0;
    QString error;
    while (!xml.atEnd() && error.isEmpty()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::EndElement) {
            if (!stack.empty()) stack.pop_back();
            continue;
        }
        if (token != QXmlStreamReader::StartElement) continue;
        const auto a = xml.attributes();
        std::optional<SvgMatrix> m = stack.empty() ? std::optional<SvgMatrix>(SvgMatrix{}) : stack.back();
        if (m && a.hasAttribute("transform")) {
            const auto t = svgTransform(a.value("transform").toString());
            m = t ? std::optional<SvgMatrix>(*m * *t) : std::nullopt;
        }
        stack.push_back(m);
        const QStringView tag = xml.name();
        if (tag == u"svg" && stack.size() == 1) {
            const std::vector<double> vb = svgNumbers(a.value("viewBox").toString());
            if (vb.size() == 4) height = vb[1] + vb[3];
            else if (bool ok = false; a.hasAttribute("height")) {
                const double h = svgNumber(a.value("height").toString(), &ok);
                if (ok) height = h;
            }
            continue;
        }
        const bool shapeTag = tag == u"path" || tag == u"rect" || tag == u"circle" || tag == u"ellipse" || tag == u"polygon" ||
                              tag == u"polyline" || tag == u"line";
        if (!shapeTag) continue;
        if (!m) {
            ++skipped;
            continue;
        }
        auto num = [&](const char* name) { return svgNumber(a.value(QLatin1String(name)).toString()); };
        // Built in the file's units (y down), then placed: transformed and flipped. Generated shapes
        // are reversed first, so after the flip they go counter-clockwise as tc.path's do (a rect
        // starts at its top-left corner, an ellipse at its rightmost point).
        std::vector<graph::ShapePoints> got;
        bool generated = true;
        if (tag == u"path") {
            std::string err;
            got = graph::svgShapes(a.value("d").toString().toStdString(), 0.0, err);
            if (!err.empty()) error = QString("a path's data: %1").arg(QString::fromStdString(err));
            generated = false;
        } else if (tag == u"rect") {
            const double w = num("width"), h = num("height");
            if (w <= 0.0 || h <= 0.0) continue;
            const double r = a.hasAttribute("rx") ? num("rx") : a.hasAttribute("ry") ? num("ry") : 0.0;
            got.push_back(graph::rectShape(num("x"), num("y"), w, h, r));
        } else if (tag == u"circle") {
            got.push_back(graph::ellipseShape(num("cx"), num("cy"), num("r"), num("r")));
        } else if (tag == u"ellipse") {
            got.push_back(graph::ellipseShape(num("cx"), num("cy"), num("rx"), num("ry")));
        } else {  // polygon, polyline, line: the file's point order
            std::vector<double> xy = tag == u"line" ? std::vector<double>{num("x1"), num("y1"), num("x2"), num("y2")}
                                                     : svgNumbers(a.value("points").toString());
            if (xy.size() % 2) xy.pop_back();
            if (xy.size() < 4) continue;
            got.push_back(graph::polygonShape(xy, tag == u"polygon"));
            generated = false;
        }
        for (auto& sh : got) {
            if (generated && height > 0.0) sh = graph::reversedShape(sh);
            svgPlace(sh, *m, height);
            shapes.push_back(std::move(sh));
        }
    }
    if (error.isEmpty() && xml.hasError()) error = QString("%1 isn't valid SVG: %2").arg(file, xml.errorString());
    if (!error.isEmpty()) return error;
    std::vector<double> points;
    std::vector<graph::PathShape> list;
    for (const auto& sh : shapes) {
        if (sh.count() == 0) continue;
        points.insert(points.end(), sh.points.begin(), sh.points.end());
        list.push_back({sh.count(), sh.closed});
    }
    if (list.empty()) return QString("%1 has no shapes to import%2").arg(file, skipped ? " (only ones with unreadable transforms)" : "");
    try {
        node_->setParamPath(knob.toStdString(), points, std::nullopt, &list);
    } catch (const std::exception& e) {
        return QString::fromStdString(e.what());
    }
    if (note)
        *note = skipped ? QString("%1 shape%2 under a transform that couldn't be read skipped").arg(skipped).arg(skipped == 1 ? "" : "s")
                        : QString();
    refresh();
    return {};
}

QStringList KnobsWidget::expressionCompletions() const {
    QStringList words;
    for (const char* f : {"sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sqrt", "exp", "log", "pow", "abs", "floor",
                          "ceil", "round", "fract", "sign", "min", "max", "clamp", "lerp", "mix", "mod", "pi", "frame"})
        words << f;
    if (node_ && node_->graph()) {
        for (const graph::Node* n : node_->graph()->nodes()) {
            const auto* e = dynamic_cast<const nodes::Script*>(n);
            if (!e) continue;
            for (const auto& kn : e->knobs()) {
                if (kn->kind() == graph::KnobKind::Text || kn->kind() == graph::KnobKind::Path) continue;
                const QString base = QString::fromStdString(n->name() + "." + kn->name());
                words << base;
                if (kn->components() > 1 && kn->components() <= 4)
                    for (int c = 0; c < kn->components(); ++c) words << base + "." + QChar("xyzw"[c]);
            }
            if (const graph::Measurable* m = n->measurable(); m && n != node_)  // a node can't read its own
                for (const graph::NodeOutput& o : m->outputs()) {
                    const QString base = QString::fromStdString(n->name() + "." + o.name);
                    words << base;
                    for (int c = 0; o.components > 1 && c < o.components; ++c) words << base + "." + QChar("xyzw"[c]);
                }
        }
    }
    words.removeDuplicates();
    words.sort(Qt::CaseInsensitive);
    return words;
}

// A linked text param's menus: purple, the link as tooltip (choosing a value replaces the link).
void KnobsWidget::linkLook(QComboBox* box, const graph::Knob& k) {
    const bool linked = !k.textLink().empty();
    tint(box, linked ? QString("expression") : QString("constant"));
    if (linked) box->setToolTip("= " + QString::fromStdString(k.textLink()));
}

QString KnobsWidget::setExpression(const QString& knob, int i, const QString& text) {
    if (!node_) return "no node";
    const std::string err = node_->setParamExpression(knob.toStdString(), i, text.toStdString());
    updateValues();
    return QString::fromStdString(err);
}

bool KnobsWidget::focusKnob(const QString& name) {
    QLabel* rowLabel = nullptr;
    QWidget* target = nullptr;
    if (Row* r = rowFor(name)) {
        target = rowLabel = r->label;
        if (!r->fields.empty()) target = r->fields.front();
        else if (r->text) target = r->text;
        else if (r->display) target = r->display;
    }
    for (const OutputRow& r : outputs_)
        if (r.name == name) rowLabel = r.label, target = r.fields.front();
    if (!rowLabel) return false;
    for (QWidget* p = parentWidget(); p; p = p->parentWidget())
        if (auto* area = qobject_cast<QScrollArea*>(p)) {
            area->ensureWidgetVisible(rowLabel, 20, 60);
            break;
        }
    target->setFocus(Qt::OtherFocusReason);
    // A short flash of the label.
    rowLabel->setStyleSheet("QLabel { background: #7a6420; border-radius: 3px; }");
    QPointer<QLabel> label = rowLabel;
    QTimer::singleShot(900, label, [label] {
        if (label) label->setStyleSheet(QString());
    });
    return true;
}

bool KnobsWidget::flashing(const QString& name) const {
    for (const OutputRow& r : outputs_)
        if (r.name == name) return !r.label->styleSheet().isEmpty();
    for (const Row& r : rows_)
        if (QString::fromStdString(r.knob->name()) == name) return !r.label->styleSheet().isEmpty();
    return false;
}

KnobsWidget::Row* KnobsWidget::rowFor(const QString& name) {
    for (Row& r : rows_)
        if (QString::fromStdString(r.knob->name()) == name) return &r;
    return nullptr;
}

bool KnobsWidget::edit(const QString& knob, int i, double v) {
    Row* r = rowFor(knob);
    if (!r || i < 0 || i >= static_cast<int>(r->fields.size())) return false;
    const bool waits = r->unknown[static_cast<std::size_t>(i)];
    apply(*r, i, v);
    return !waits;
}

bool KnobsWidget::toggleKey(const QString& knob) {
    Row* r = rowFor(knob);
    return r && keyPressed(*r);
}

double KnobsWidget::shown(const QString& knob, int i) const {
    for (const Row& r : rows_) {
        if (QString::fromStdString(r.knob->name()) != knob || i < 0 || i >= static_cast<int>(r.fields.size())) continue;
        if (r.unknown[static_cast<std::size_t>(i)]) return std::numeric_limits<double>::quiet_NaN();
        QWidget* f = r.fields[static_cast<std::size_t>(i)];
        if (auto* c = qobject_cast<QCheckBox*>(f)) return c->isChecked() ? 1.0 : 0.0;
        if (auto* s = qobject_cast<QSpinBox*>(f)) return s->value();
        if (auto* d = qobject_cast<QDoubleSpinBox*>(f)) return d->value();
        if (auto* o = qobject_cast<QComboBox*>(f)) return o->currentIndex();
    }
    return std::numeric_limits<double>::quiet_NaN();
}

QString KnobsWidget::shownOutput(const QString& name) const {
    QStringList out;
    for (const OutputRow& r : outputs_)
        if (r.name == name)
            for (const QLineEdit* f : r.fields) out << f->text();
    return out.contains(dash()) ? dash() : out.join(", ");
}

QString KnobsWidget::state(const QString& knob) const {
    for (const Row& r : rows_)
        if (QString::fromStdString(r.knob->name()) == knob) return !r.knob->animated() ? "constant" : onKey(*r.knob) ? "key" : "animated";
    return {};
}

QStringList KnobsWidget::channelsFor(const graph::Knob& k) const {
    QStringList out;
    if (!node_) return out;
    int in = node_->inputCount() > 0 ? 0 : -1;
    if (!k.hints().from.empty())
        for (int i = 0; i < node_->inputCount(); ++i)
            if (node_->inputLabel(i) == k.hints().from) in = i;
    const graph::Node* source = in >= 0 ? node_->input(in) : nullptr;
    if (!source) return out;
    try {
        for (const std::string& c : source->getChannels(graph::RenderContext{frame_})) out << QString::fromStdString(c);
    } catch (const std::exception&) {
    }
    return out;
}

bool KnobsWidget::editText(const QString& knob, const QString& text) {
    Row* r = rowFor(knob);
    if (!r || !r->text) return false;
    int i = r->text->findData(text);
    if (i < 0) return false;
    r->text->setCurrentIndex(i);
    return true;
}

QString KnobsWidget::shownText(const QString& knob) const {
    for (const Row& r : rows_)
        if (r.text && QString::fromStdString(r.knob->name()) == knob) return r.text->currentData().toString();
    return {};
}

}  // namespace tc::app
