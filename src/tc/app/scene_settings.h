#pragma once

#include <QWidget>

#include "tc/graph/graph.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QDoubleSpinBox;
class QSpinBox;

namespace tc::app {

// The scene's settings (2026-12-15, as Nuke's Project Settings), a panel in the properties bin
// (PropertiesBin::openScene, S in the node graph, Edit > Scene Settings...):
//   Format: the graph's scene format (Graph::setFormat; one undo step per edit), as a preset or a
//   width and height. Expression nodes without a first input and a format of their own follow it.
//   Frame range and fps: the timeline's, kept in step both ways (MainWindow wires them; like the
//   timeline's fields they mark the scene modified, no undo step).
//   OCIO config: the graph's setting (Graph::setOcio; one undo step): Default, one of OCIO's
//   built-in configs, or a file (a relative path is from the scene file's folder). MainWindow
//   loads it and shows what it uses in the status line (setOcioStatus).
class SceneSettings final : public QWidget, public graph::GraphListener {
    Q_OBJECT
public:
    struct Preset {
        const char* name;
        int width, height;
    };
    // HD, UHD, 2K / 4K DCI, 720p, square 1K / 2K.
    static const std::vector<Preset>& presets();

    explicit SceneSettings(graph::Graph& graph, QWidget* parent = nullptr);
    ~SceneSettings() override;

    // From the timeline: show without emitting the *Edited signals.
    void setRange(int first, int last);
    void setFps(double fps);
    // What the config setting gave ("ACES ... (ocio://default)", or an error in red).
    void setOcioStatus(const QString& text, bool error);

    // Tests: the fields.
    QComboBox* presetBox() const { return preset_; }
    QSpinBox* widthBox() const { return width_; }
    QSpinBox* heightBox() const { return height_; }
    QSpinBox* firstBox() const { return first_; }
    QSpinBox* lastBox() const { return last_; }
    QDoubleSpinBox* fpsBox() const { return fps_; }
    QComboBox* ocioBox() const { return ocio_; }
    QLineEdit* ocioPathField() const { return ocioPath_; }
    QLabel* ocioStatusLabel() const { return ocioStatus_; }

Q_SIGNALS:
    void rangeEdited(int first, int last);
    void fpsEdited(double fps);

private:
    void formatChanged() override;  // the graph's (an edit here, undo, a scene opened)
    void ocioChanged() override;
    void refreshOcio();
    void refresh();
    void applySize();

    graph::Graph& graph_;
    QComboBox* preset_;
    QSpinBox* width_;
    QSpinBox* height_;
    QSpinBox* first_;
    QSpinBox* last_;
    QDoubleSpinBox* fps_;
    QComboBox* ocio_;
    QLineEdit* ocioPath_;
    QLabel* ocioStatus_;
};

}  // namespace tc::app
