#pragma once

#include <QMainWindow>

#include <memory>

#include "tc/graph/graph.h"

namespace tc::app {

class NodeGraphScene;
class NodeGraphView;
class PropertiesPanel;

// The application window: the node graph in the middle, the selected node's properties docked
// on the right, the current frame in the toolbar.
class MainWindow final : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    graph::Graph& graph() { return *graph_; }
    NodeGraphScene* scene() const { return scene_; }
    NodeGraphView* view() const { return view_; }
    PropertiesPanel* properties() const { return properties_; }

private:
    void buildStartGraph();

    std::unique_ptr<graph::Graph> graph_;
    NodeGraphScene* scene_ = nullptr;
    NodeGraphView* view_ = nullptr;
    PropertiesPanel* properties_ = nullptr;
};

}  // namespace tc::app
