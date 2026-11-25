#pragma once

#include <QWidget>

#include "tc/graph/node.h"

class QComboBox;
class QDoubleSpinBox;
class QLabel;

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

private:
    void updateChannels();
    void updateStatus();

    ViewerWidget* viewer_;
    QComboBox* channel_;
    QDoubleSpinBox* exposure_;
    QDoubleSpinBox* gamma_;
    QLabel* status_;
    QLabel* inspector_;
    bool refreshPending_ = false;
};

}  // namespace tc::app
