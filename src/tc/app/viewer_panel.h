#pragma once

#include <QWidget>

#include "tc/graph/node.h"

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;

namespace tc::render {
class Evaluator;
}

namespace tc::app {

class ViewerWidget;

// The viewer with its controls: channel, exposure, gamma, a lock (keep the node shown when the
// selection changes), the render time, and the pixel inspector under the image.
class ViewerPanel final : public QWidget {
    Q_OBJECT
public:
    ViewerPanel(render::Evaluator& evaluator, QWidget* parent = nullptr);

    ViewerWidget* viewer() const { return viewer_; }
    bool locked() const;

    // The selection changed: shown unless locked (null selections keep what's shown).
    void nodeSelected(graph::Node* node);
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
    QCheckBox* lock_;
    QLabel* status_;
    QLabel* inspector_;
    bool refreshPending_ = false;
};

}  // namespace tc::app
