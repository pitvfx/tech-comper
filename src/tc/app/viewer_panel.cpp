#include "tc/app/viewer_panel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QTimer>
#include <QVBoxLayout>

#include "tc/app/viewer_widget.h"

namespace tc::app {

ViewerPanel::ViewerPanel(render::Evaluator& evaluator, QWidget* parent) : QWidget(parent) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);

    auto* bar = new QHBoxLayout;
    bar->setContentsMargins(6, 4, 6, 0);
    bar->addWidget(new QLabel("Channel"));
    channel_ = new QComboBox;
    channel_->setMinimumContentsLength(14);
    bar->addWidget(channel_);
    bar->addSpacing(12);
    bar->addWidget(new QLabel("Exposure"));
    exposure_ = new QDoubleSpinBox;
    exposure_->setRange(-20.0, 20.0);
    exposure_->setSingleStep(0.5);
    exposure_->setDecimals(1);
    bar->addWidget(exposure_);
    bar->addWidget(new QLabel("Gamma"));
    gamma_ = new QDoubleSpinBox;
    gamma_->setRange(0.1, 5.0);
    gamma_->setSingleStep(0.1);
    gamma_->setValue(1.0);
    bar->addWidget(gamma_);
    bar->addSpacing(12);
    lock_ = new QCheckBox("Lock");
    lock_->setToolTip("Keep showing this node when the selection changes");
    bar->addWidget(lock_);
    bar->addStretch();
    status_ = new QLabel;
    bar->addWidget(status_);
    layout->addLayout(bar);

    viewer_ = new ViewerWidget(evaluator);
    layout->addWidget(viewer_, 1);

    inspector_ = new QLabel(" ");
    inspector_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    inspector_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    inspector_->setContentsMargins(6, 0, 6, 4);
    layout->addWidget(inspector_);

    connect(channel_, &QComboBox::currentTextChanged, this, [this](const QString& c) {
        if (!c.isEmpty()) viewer_->setChannel(c);
    });
    connect(exposure_, qOverload<double>(&QDoubleSpinBox::valueChanged), viewer_, &ViewerWidget::setExposure);
    connect(gamma_, qOverload<double>(&QDoubleSpinBox::valueChanged), viewer_, &ViewerWidget::setGamma);
    connect(viewer_, &ViewerWidget::hovered, inspector_, &QLabel::setText);
    connect(viewer_, &ViewerWidget::rendered, this, [this] {
        updateChannels();
        updateStatus();
    });
    updateChannels();
}

bool ViewerPanel::locked() const { return lock_->isChecked(); }

void ViewerPanel::nodeSelected(graph::Node* node) {
    if (node && !locked()) viewer_->setNode(node);
}

void ViewerPanel::nodeAboutToBeRemoved(graph::Node* node) {
    if (viewer_->node() != node) return;
    lock_->setChecked(false);
    viewer_->setNode(nullptr);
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
    status_->setText(QString("%1   %2 x %3%4   %5 ms")
                         .arg(QString::fromStdString(n->name()))
                         .arg(b.width())
                         .arg(b.height())
                         .arg(scale)
                         .arg(viewer_->renderMs(), 0, 'f', 1));
}

}  // namespace tc::app
