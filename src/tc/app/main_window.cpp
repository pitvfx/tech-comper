#include "tc/app/main_window.h"

#include <QAction>
#include <QDockWidget>
#include <QKeySequence>
#include <QLabel>
#include <QMenuBar>
#include <QSpinBox>
#include <QTimer>
#include <QToolBar>

#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/properties_panel.h"

namespace tc::app {

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent), graph_(std::make_unique<graph::Graph>()) {
    setWindowTitle("tech-comper");
    resize(1500, 900);

    scene_ = new NodeGraphScene(*graph_, this);
    view_ = new NodeGraphView(scene_, this);
    setCentralWidget(view_);

    properties_ = new PropertiesPanel(*graph_, this);
    auto* dock = new QDockWidget("Properties", this);
    dock->setObjectName("properties");
    dock->setWidget(properties_);
    addDockWidget(Qt::RightDockWidgetArea, dock);
    resizeDocks({dock}, {460}, Qt::Horizontal);
    connect(scene_, &NodeGraphScene::selectedNodeChanged, properties_, &PropertiesPanel::showNode);
    connect(scene_, &NodeGraphScene::nodeUpdated, properties_, &PropertiesPanel::nodeUpdated);
    connect(scene_, &NodeGraphScene::nodeAboutToBeRemoved, properties_, &PropertiesPanel::nodeAboutToBeRemoved);

    auto* bar = addToolBar("Frame");
    bar->setObjectName("frame");
    bar->addWidget(new QLabel(" Frame "));
    auto* frame = new QSpinBox;
    frame->setRange(-100000, 100000);
    frame->setValue(1);
    bar->addWidget(frame);
    connect(frame, qOverload<int>(&QSpinBox::valueChanged), this, [this](int f) {
        scene_->setFrame(f);
        properties_->setFrame(f);
    });

    QMenu* file = menuBar()->addMenu("&File");
    file->addAction("&Quit", this, &QWidget::close, QKeySequence::Quit);
    QMenu* edit = menuBar()->addMenu("&Edit");
    // No shortcut here: Delete in the graph view deletes nodes; elsewhere (text fields) it must not.
    edit->addAction("&Delete selected nodes", scene_, &NodeGraphScene::deleteSelected);
    QMenu* viewMenu = menuBar()->addMenu("&View");
    viewMenu->addAction("&Frame all", this, [this] { view_->frameNodes(false); });
    viewMenu->addAction(dock->toggleViewAction());

    buildStartGraph();
    QTimer::singleShot(0, this, [this] { view_->frameNodes(false); });
}

MainWindow::~MainWindow() {
    // Items reference graph nodes: the scene goes before the graph.
    delete scene_;
    scene_ = nullptr;
}

void MainWindow::buildStartGraph() {
    // Something to look at: a Read feeding an Expression.
    graph::Node* read = nullptr;
    if (NodeGraphScene::nodeTypes().contains("Read")) read = scene_->createNode("Read", QPointF(0, 0));
    graph::Node* expr = scene_->createNode("Expression", QPointF(0, 140));
    if (read && expr) graph_->connect(*expr, 0, read);
}

}  // namespace tc::app
