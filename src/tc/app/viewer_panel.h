#pragma once

#include <QWidget>

#include "tc/graph/node.h"

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QCheckBox;
class QSpinBox;

namespace tc::render {
class Evaluator;
}

namespace tc::app {

class ViewerWidget;

// The viewer with its controls: channel, exposure, gamma, the render time, and the pixel
// inspector under the image. It shows the node it is told to (key 1 in the node graph: the
// selected node); selecting or editing other nodes doesn't change it.
class ViewerPanel final : public QWidget {
    Q_OBJECT
public:
    ViewerPanel(render::Evaluator& evaluator, QWidget* parent = nullptr);

    ViewerWidget* viewer() const { return viewer_; }
    // Shows `node` (null: nothing).
    void showNode(graph::Node* node);
    void nodeAboutToBeRemoved(graph::Node* node);
    void setFrame(double frame);
    // Something in the graph changed: re-render once the edit is done (coalesced).
    void scheduleRefresh();
    // The OCIO display and view (the Display / View menus); false if the config lacks them.
    bool setDisplayView(const QString& display, const QString& view);
    // Compare with `node` (B; null: compare off). Turns on Wipe when compare was off.
    void setCompareNode(graph::Node* node);
    // color::Config::current() was replaced (a scene's OCIO config): the display and view menus
    // refill from it, keeping the display and view where the new config has them.
    void configChanged();

private:
    void updateChannels();
    void fillViews();  // the views of the chosen display, keeping the view if it has it
    void updateStatus();

    ViewerWidget* viewer_;
    QComboBox* channel_;
    QComboBox* display_;
    QComboBox* view_;
    QCheckBox* exact_;
    QDoubleSpinBox* exposure_;
    QDoubleSpinBox* gamma_;
    QLabel* status_;
    QComboBox* compare_;
    QLabel* compareLabel_;
    QSpinBox* compareOffset_;
    QCheckBox* compareAbsolute_;
    QLabel* inspector_;
    bool refreshPending_ = false;
};

}  // namespace tc::app
