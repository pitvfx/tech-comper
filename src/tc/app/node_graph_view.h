#pragma once

#include <QGraphicsView>

#include "tc/graph/node.h"

namespace tc::app {

class NodeGraphScene;

// The node graph's view: wheel zooms around the cursor, middle-drag or Alt+drag pans, F frames
// the selection (or everything), Delete/Backspace removes the selected nodes, Tab or right-click
// opens the create menu (type to filter, Enter picks) and puts the new node at the cursor
// (nodeCreated), 1 asks to view the selected node (viewRequested), 2 to compare the viewed node
// with it (compareRequested).
class NodeGraphView final : public QGraphicsView {
    Q_OBJECT
public:
    explicit NodeGraphView(NodeGraphScene* scene, QWidget* parent = nullptr);
    NodeGraphScene* graphScene() const { return scene_; }

    void frameNodes(bool selectedOnly);
    // The create menu at a view position (global screen position for the popup).
    void showCreateMenu(QPoint viewPos);

Q_SIGNALS:
    void nodeCreated(tc::graph::Node* node);  // from the create menu
    void viewRequested();                     // key 1
    void compareRequested();                  // key 2
    // Ctrl+C / X / V / D: copy, cut, paste, duplicate the selected nodes (MainWindow does them).
    void copyRequested();
    void cutRequested();
    void pasteRequested();
    void duplicateRequested();
    // D: disable / enable the selected nodes (MainWindow does it).
    void disableRequested();
    // S: open the scene settings (MainWindow does it).
    void sceneSettingsRequested();
    // Right-click on a macro node > Convert to Expression.
    void convertMacroRequested(tc::graph::Node* node);

protected:
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    bool focusNextPrevChild(bool) override { return false; }  // Tab opens the create menu

private:
    NodeGraphScene* scene_;
    bool panning_ = false;
    QPoint lastPan_;
};

}  // namespace tc::app
