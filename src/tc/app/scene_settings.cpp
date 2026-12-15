#include "tc/app/scene_settings.h"

#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QLineEdit>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QSpinBox>

#include <algorithm>

#include "tc/color/color.h"

namespace tc::app {

const std::vector<SceneSettings::Preset>& SceneSettings::presets() {
    static const std::vector<Preset> p = {
        {"HD 1920x1080", 1920, 1080},   {"UHD 3840x2160", 3840, 2160},  {"2K DCI 2048x1080", 2048, 1080},
        {"4K DCI 4096x2160", 4096, 2160}, {"720p 1280x720", 1280, 720}, {"Square 1K 1024x1024", 1024, 1024},
        {"Square 2K 2048x2048", 2048, 2048},
    };
    return p;
}

SceneSettings::SceneSettings(graph::Graph& graph, QWidget* parent) : QWidget(parent), graph_(graph) {
    auto* form = new QFormLayout(this);
    form->setContentsMargins(4, 4, 4, 4);

    preset_ = new QComboBox;
    preset_->setObjectName("scenePreset");
    for (const Preset& p : presets()) preset_->addItem(p.name);
    preset_->addItem("Custom");
    preset_->setToolTip("The scene format: the image of Expression nodes without a first input and without a format of their own");
    form->addRow("Format", preset_);

    auto* size = new QHBoxLayout;
    width_ = new QSpinBox;
    height_ = new QSpinBox;
    width_->setObjectName("sceneWidth");
    height_->setObjectName("sceneHeight");
    for (QSpinBox* s : {width_, height_}) {
        s->setRange(1, 65536);
        s->setKeyboardTracking(false);  // one edit per Enter, not per digit
    }
    size->addWidget(width_, 1);
    size->addWidget(new QLabel("x"));
    size->addWidget(height_, 1);
    form->addRow("Size", size);

    auto* range = new QHBoxLayout;
    first_ = new QSpinBox;
    last_ = new QSpinBox;
    first_->setObjectName("sceneFirst");
    last_->setObjectName("sceneLast");
    for (QSpinBox* s : {first_, last_}) {
        s->setRange(-1000000, 1000000);
        s->setKeyboardTracking(false);
    }
    range->addWidget(first_, 1);
    range->addWidget(new QLabel("to"));
    range->addWidget(last_, 1);
    form->addRow("Frame range", range);

    fps_ = new QDoubleSpinBox;
    fps_->setObjectName("sceneFps");
    fps_->setRange(1.0, 120.0);
    fps_->setDecimals(3);
    fps_->setKeyboardTracking(false);
    form->addRow("Frames per second", fps_);

    // OCIO config: Default, OCIO's built-in configs (their URIs as item data), File...
    ocio_ = new QComboBox;
    ocio_->setObjectName("sceneOcio");
    ocio_->addItem("Default ($OCIO, else OCIO's built-in config)", QString());
    for (const auto& [uri, name] : color::Config::builtinConfigs())
        ocio_->addItem(QString::fromStdString(name), QString::fromStdString(uri));
    ocio_->addItem("File...", QString("\x01file"));
    ocio_->setToolTip("The scene's OCIO config, saved in the scene; tc-render --ocio overrides it");
    form->addRow("OCIO config", ocio_);
    ocioPath_ = new QLineEdit;
    ocioPath_->setObjectName("sceneOcioPath");
    ocioPath_->setPlaceholderText("default");
    ocioPath_->setToolTip("A config file (a relative path is from the scene file's folder) or an OCIO URI (ocio://...); empty: the default");
    form->addRow("", ocioPath_);
    ocioStatus_ = new QLabel;
    ocioStatus_->setObjectName("sceneOcioStatus");
    ocioStatus_->setWordWrap(true);
    form->addRow("", ocioStatus_);
    connect(ocio_, qOverload<int>(&QComboBox::activated), this, [this](int i) {
        const QString data = ocio_->itemData(i).toString();
        if (data == "\x01file") {
            const QString path = QFileDialog::getOpenFileName(this, "OCIO config", QString(), "OCIO configs (*.ocio *.ocioz);;All files (*)");
            if (path.isEmpty()) {
                refreshOcio();
                return;
            }
            graph_.setOcio(path.toStdString());
            return;
        }
        graph_.setOcio(data.toStdString());
    });
    connect(ocioPath_, &QLineEdit::editingFinished, this, [this] { graph_.setOcio(ocioPath_->text().trimmed().toStdString()); });

    connect(preset_, qOverload<int>(&QComboBox::activated), this, [this](int i) {
        if (i < 0 || i >= int(presets().size())) return;  // Custom: the size fields say
        graph_.setFormat(core::Box2i{0, 0, presets()[std::size_t(i)].width, presets()[std::size_t(i)].height});
    });
    connect(width_, qOverload<int>(&QSpinBox::valueChanged), this, &SceneSettings::applySize);
    connect(height_, qOverload<int>(&QSpinBox::valueChanged), this, &SceneSettings::applySize);
    // A first past the last pushes the last along (and the other way round).
    connect(first_, qOverload<int>(&QSpinBox::valueChanged), this,
            [this](int f) { Q_EMIT rangeEdited(f, std::max(f, last_->value())); });
    connect(last_, qOverload<int>(&QSpinBox::valueChanged), this,
            [this](int l) { Q_EMIT rangeEdited(std::min(l, first_->value()), l); });
    connect(fps_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double v) { Q_EMIT fpsEdited(v); });

    graph_.addListener(this);
    refresh();
    refreshOcio();
}

void SceneSettings::ocioChanged() { refreshOcio(); }

void SceneSettings::refreshOcio() {
    const QString setting = QString::fromStdString(graph_.ocio());
    const QSignalBlocker a(ocio_), b(ocioPath_);
    int index = ocio_->findData(setting);
    if (index < 0) index = ocio_->findData(QString("\x01file"));
    ocio_->setCurrentIndex(index);
    ocioPath_->setText(setting);
}

void SceneSettings::setOcioStatus(const QString& text, bool error) {
    ocioStatus_->setText(text);
    ocioStatus_->setStyleSheet(error ? "color: rgb(230, 90, 80);" : "color: rgb(140, 145, 155);");
}

SceneSettings::~SceneSettings() { graph_.removeListener(this); }

void SceneSettings::applySize() {
    const core::Box2i f = graph_.format();
    // Keeps the origin of a format that doesn't start at (0, 0).
    graph_.setFormat(core::Box2i{f.x1, f.y1, f.x1 + width_->value(), f.y1 + height_->value()});
}

void SceneSettings::formatChanged() { refresh(); }

void SceneSettings::refresh() {
    const core::Box2i f = graph_.format();
    const QSignalBlocker a(width_), b(height_), c(preset_);
    width_->setValue(f.width());
    height_->setValue(f.height());
    int index = int(presets().size());  // Custom
    for (std::size_t i = 0; i < presets().size(); ++i)
        if (f.x1 == 0 && f.y1 == 0 && f.width() == presets()[i].width && f.height() == presets()[i].height) index = int(i);
    preset_->setCurrentIndex(index);
}

void SceneSettings::setRange(int first, int last) {
    const QSignalBlocker a(first_), b(last_);
    first_->setValue(first);
    last_->setValue(last);
}

void SceneSettings::setFps(double fps) {
    const QSignalBlocker a(fps_);
    fps_->setValue(fps);
}

}  // namespace tc::app
