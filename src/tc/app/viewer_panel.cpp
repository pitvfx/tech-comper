#include "tc/app/viewer_panel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include "tc/app/flow_layout.h"
#include "tc/app/viewer_widget.h"
#include "tc/color/color.h"

namespace tc::app {

ViewerPanel::ViewerPanel(render::Evaluator& evaluator, QWidget* parent) : QWidget(parent) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);

    // The toolbar wraps onto more lines when the viewer is narrow (a FlowLayout of groups, each a
    // label with its fields), so it never sets the window's minimum width: the properties dock
    // can take as much of the window as the user wants.
    auto* barHost = new QWidget;
    auto* bar = new FlowLayout(barHost, 12, 2);
    bar->setContentsMargins(6, 4, 6, 0);
    QHBoxLayout* g = nullptr;
    auto group = [&] {
        auto* w = new QWidget;
        g = new QHBoxLayout(w);
        g->setContentsMargins(0, 0, 0, 0);
        g->setSpacing(4);
        bar->addWidget(w);
    };
    group();
    g->addWidget(new QLabel("Channel"));
    channel_ = new QComboBox;
    channel_->setMinimumContentsLength(14);
    g->addWidget(channel_);
    group();
    g->addWidget(new QLabel("Exposure"));
    exposure_ = new QDoubleSpinBox;
    exposure_->setRange(-20.0, 20.0);
    exposure_->setSingleStep(0.5);
    exposure_->setDecimals(1);
    g->addWidget(exposure_);
    g->addWidget(new QLabel("Gamma"));
    gamma_ = new QDoubleSpinBox;
    gamma_->setRange(0.1, 5.0);
    gamma_->setSingleStep(0.1);
    gamma_->setValue(1.0);
    g->addWidget(gamma_);
    // OCIO: the display transform from the working space (color::Config::current()).
    group();
    g->addWidget(new QLabel("Display"));
    display_ = new QComboBox;
    display_->setObjectName("display");
    g->addWidget(display_);
    view_ = new QComboBox;
    view_->setObjectName("view");
    view_->setMinimumContentsLength(12);
    view_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    g->addWidget(view_);
    exact_ = new QCheckBox("Exact");
    exact_->setObjectName("exact");
    g->addWidget(exact_);
    // Compare with B (key 2 in the node graph): wipe (W), difference, side by side, wipe up/down.
    group();
    compare_ = new QComboBox;
    compare_->setObjectName("compare");
    compare_->addItems({"Compare off", "Wipe", "Difference", "Side by side", "Wipe up/down", "Difference (linear)"});
    compare_->setToolTip("Compare the viewed node (A) with B: select a node and press 2 in the node graph");
    g->addWidget(compare_);
    compareLabel_ = new QLabel;
    // Text labels clip instead of widening the window: a QLabel's minimum width is its text's,
    // and long status or inspector lines had made the window wider than a 1920 px screen
    // (so it couldn't be maximised).
    compareLabel_->setMaximumWidth(220);
    g->addWidget(compareLabel_);
    group();  // B's frame: its own group, so the compare row wraps between them
    compareOffset_ = new QSpinBox;
    compareOffset_->setObjectName("compareOffset");
    compareOffset_->setRange(-100000, 100000);
    compareOffset_->setPrefix("B at frame +");
    compareOffset_->setToolTip("B shows the frame A shows plus this offset (-1: the previous frame; 0: the same frame)");
    compareOffset_->setEnabled(false);
    connect(compareOffset_, qOverload<int>(&QSpinBox::valueChanged), this,
            [this](int offset) { viewer_->setCompareFrameOffset(offset); });
    g->addWidget(compareOffset_);
    compareAbsolute_ = new QCheckBox("absolute");
    compareAbsolute_->setObjectName("compareAbsolute");
    compareAbsolute_->setToolTip("B shows this frame number, whatever frame A shows");
    compareAbsolute_->setEnabled(false);
    connect(compareAbsolute_, &QCheckBox::toggled, this, [this](bool on) {
        compareOffset_->setPrefix(on ? "B at frame " : "B at frame +");
        viewer_->setCompareAbsolute(on);
    });
    g->addWidget(compareAbsolute_);
    status_ = new QLabel;
    status_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    status_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    status_->setMinimumWidth(160);
    bar->addWidget(status_);
    bar->setStretchItem(bar->count() - 1);
    layout->addWidget(barHost);

    viewer_ = new ViewerWidget(evaluator);
    layout->addWidget(viewer_, 1);

    inspector_ = new QLabel(" ");
    inspector_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    inspector_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    inspector_->setContentsMargins(6, 0, 6, 4);
    inspector_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    layout->addWidget(inspector_);

    connect(channel_, &QComboBox::currentTextChanged, this, [this](const QString& c) {
        if (!c.isEmpty()) viewer_->setChannel(c);
    });
    connect(exposure_, qOverload<double>(&QDoubleSpinBox::valueChanged), viewer_, &ViewerWidget::setExposure);
    connect(gamma_, qOverload<double>(&QDoubleSpinBox::valueChanged), viewer_, &ViewerWidget::setGamma);
    {
        const auto config = color::Config::current();
        for (const std::string& d : config->displays()) display_->addItem(QString::fromStdString(d));
        display_->setCurrentText(viewer_->display());
        fillViews();
        QString tip = QString("OCIO config: %1").arg(QString::fromStdString(config->source()));
        if (const std::string why = color::Config::fallbackReason(); !why.empty()) tip += QString("\n(%1)").arg(QString::fromStdString(why));
        display_->setToolTip(tip);
        view_->setToolTip(tip);
    }
    connect(display_, &QComboBox::currentTextChanged, this, [this](const QString&) { fillViews(); });
    connect(view_, &QComboBox::currentTextChanged, this, [this](const QString& v) {
        if (!v.isEmpty()) viewer_->setDisplayView(display_->currentText(), v);
    });
    exact_->setEnabled(!color::Config::current()->isBuiltin());  // the built-in sRGB curve is exact already
    connect(exact_, &QCheckBox::toggled, viewer_, &ViewerWidget::setExactDisplay);
    // The tooltip says how the display runs now (GPU, LUT or OCIO's CPU processor).
    auto exactTip = [this] {
        exact_->setToolTip(QString("OCIO's CPU processor, bit for bit (slower on heavy views: ACES ~5x). Without it the display "
                                   "runs on the GPU when there is one and it is faster (OCIO's shader: the same values within "
                                   "an 8-bit step), else through a baked 129^3 LUT when that is faster (off by a step on a few "
                                   "percent of values, more near clips).\nNow: %1")
                               .arg(viewer_->displayPath()));
    };
    connect(viewer_, &ViewerWidget::displayChanged, this, exactTip);
    connect(exact_, &QCheckBox::toggled, this, exactTip);
    exactTip();
    connect(compare_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int i) {
        if (i > 0 && !viewer_->compareNode()) {  // nothing to compare with yet
            const QSignalBlocker block(compare_);
            compare_->setCurrentIndex(0);
            return;
        }
        viewer_->setCompare(ViewerWidget::Compare(i));
    });
    connect(viewer_, &ViewerWidget::viewMoved, this, [this] {
        {
            const QSignalBlocker block(compare_);
            compare_->setCurrentIndex(int(viewer_->compare()));
        }
        graph::Node* b = viewer_->compareNode();
        compareLabel_->setText(b ? QString("B: %1").arg(QString::fromStdString(b->name())) : QString());
        {
            const QSignalBlocker block(compareOffset_);
            compareOffset_->setValue(viewer_->compareFrameOffset());
        }
        compareOffset_->setEnabled(b != nullptr);
        compareAbsolute_->setEnabled(b != nullptr);
        {
            const QSignalBlocker block(compareAbsolute_);
            compareAbsolute_->setChecked(viewer_->compareAbsolute());
        }
        compareOffset_->setPrefix(viewer_->compareAbsolute() ? "B at frame " : "B at frame +");
        updateStatus();
    });
    connect(viewer_, &ViewerWidget::hovered, inspector_, &QLabel::setText);
    connect(viewer_, &ViewerWidget::rendered, this, [this] {
        updateChannels();
        updateStatus();
    });
    updateChannels();
}

void ViewerPanel::configChanged() {
    const auto config = color::Config::current();
    const QString keep = viewer_->display();
    {
        const QSignalBlocker block(display_);
        display_->clear();
        for (const std::string& d : config->displays()) display_->addItem(QString::fromStdString(d));
        display_->setCurrentText(display_->findText(keep) >= 0 ? keep : QString::fromStdString(config->defaultDisplay()));
    }
    QString tip = QString("OCIO config: %1").arg(QString::fromStdString(config->source()));
    display_->setToolTip(tip);
    view_->setToolTip(tip);
    exact_->setEnabled(!config->isBuiltin());
    fillViews();  // the viewer takes the display and view from the new config
}

void ViewerPanel::fillViews() {
    const auto config = color::Config::current();
    const QString keep = viewer_->displayView();
    const QSignalBlocker block(view_);
    view_->clear();
    const std::string display = display_->currentText().toStdString();
    for (const std::string& v : config->views(display)) view_->addItem(QString::fromStdString(v));
    if (view_->findText(keep) >= 0) view_->setCurrentText(keep);
    else view_->setCurrentText(QString::fromStdString(config->defaultView(display)));
    viewer_->setDisplayView(display_->currentText(), view_->currentText());
}

bool ViewerPanel::setDisplayView(const QString& display, const QString& view) {
    if (display_->findText(display) < 0) return false;
    {
        const QSignalBlocker block(display_);
        display_->setCurrentText(display);
    }
    const QSignalBlocker block(view_);
    view_->clear();
    for (const std::string& v : color::Config::current()->views(display.toStdString())) view_->addItem(QString::fromStdString(v));
    if (view_->findText(view) < 0) {
        fillViews();
        return false;
    }
    view_->setCurrentText(view);
    return viewer_->setDisplayView(display, view);
}

void ViewerPanel::showNode(graph::Node* node) { viewer_->setNode(node); }

void ViewerPanel::nodeAboutToBeRemoved(graph::Node* node) {
    viewer_->forgetNode(node);  // its paths: not edited or drawn any more
    if (viewer_->node() == node) viewer_->setNode(nullptr);
    if (viewer_->compareNode() == node) viewer_->setCompareNode(nullptr);
}

void ViewerPanel::setCompareNode(graph::Node* node) {
    viewer_->setCompareNode(node);
    if (node && viewer_->compare() == ViewerWidget::Compare::Off) viewer_->setCompare(ViewerWidget::Compare::Wipe);
    Q_EMIT viewer_->viewMoved();
}

void ViewerPanel::setFrame(double frame) { viewer_->setFrame(frame); }

void ViewerPanel::scheduleRefresh() {
    if (refreshPending_) return;
    refreshPending_ = true;
    QTimer::singleShot(0, this, [this] {
        refreshPending_ = false;
        viewer_->refresh();
    });
}

void ViewerPanel::updateChannels() {
    // RGB, R, G, B, A, then every channel of the node; keep the current choice when possible.
    const QString current = channel_->currentText();
    QStringList items{ViewerWidget::kRgb, "R", "G", "B", "A"};
    for (const QString& c : viewer_->channels())
        if (!c.startsWith("rgba.")) items << c;
    QStringList now;
    for (int i = 0; i < channel_->count(); ++i) now << channel_->itemText(i);
    if (now == items) return;
    const QSignalBlocker block(channel_);
    channel_->clear();
    channel_->addItems(items);
    const int keep = channel_->findText(current);
    channel_->setCurrentIndex(keep >= 0 ? keep : 0);
    if (keep < 0) viewer_->setChannel(channel_->currentText());
}

void ViewerPanel::updateStatus() {
    graph::Node* n = viewer_->node();
    if (!n) {
        status_->clear();
        return;
    }
    const core::Box2i b = viewer_->imageBox();
    // Zoomed out: every step-th pixel is rendered (1:step).
    const QString scale = viewer_->step() > 1 && !viewer_->renderedBox().empty() ? QString("   1:%1").arg(viewer_->step()) : QString();
    const QString time = viewer_->fromCache() ? QString("cached") : QString("%1 ms").arg(viewer_->renderMs(), 0, 'f', 1);
    const QString roi = viewer_->roi().empty() ? QString() : QString("   ROI %1 x %2").arg(viewer_->roi().width()).arg(viewer_->roi().height());
    status_->setText(QString("%1   %2 x %3%4   zoom %5%6   %7")
                         .arg(QString::fromStdString(n->name()))
                         .arg(b.width())
                         .arg(b.height())
                         .arg(scale)
                         .arg(viewer_->zoomText())
                         .arg(roi)
                         .arg(time));
}

}  // namespace tc::app
