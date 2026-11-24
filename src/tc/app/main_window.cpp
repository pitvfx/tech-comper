#include "tc/app/main_window.h"

#include <QAction>
#include <QDockWidget>
#include <QKeySequence>
#include <QLabel>
#include <QMenuBar>
#include <QSpinBox>
#include <QSplitter>
#include <QTimer>
#include <QToolBar>

#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_panel.h"
#include "tc/app/viewer_panel.h"
#include "tc/nodes/expression.h"

namespace tc::app {

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent),
      cache_(std::make_unique<render::TileCache>(std::size_t{2} << 30)),
      evaluator_(std::make_unique<render::Evaluator>(*cache_)),
      graph_(std::make_unique<graph::Graph>()) {
    setWindowTitle("tech-comper");
    resize(1500, 950);

    // The viewer above the node graph, as in Nuke.
    scene_ = new NodeGraphScene(*graph_, this);
    view_ = new NodeGraphView(scene_);
    viewer_ = new ViewerPanel(*evaluator_);
    auto* split = new QSplitter(Qt::Vertical, this);
    split->addWidget(viewer_);
    split->addWidget(view_);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 2);
    split->setSizes({560, 360});
    setCentralWidget(split);
    connect(scene_, &NodeGraphScene::selectedNodeChanged, viewer_, &ViewerPanel::nodeSelected);
    connect(scene_, &NodeGraphScene::nodeAboutToBeRemoved, viewer_, &ViewerPanel::nodeAboutToBeRemoved);
    connect(scene_, &NodeGraphScene::graphChanged, viewer_, &ViewerPanel::scheduleRefresh);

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
        viewer_->setFrame(f);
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
    // Items and the viewer reference graph nodes (the viewer also pins cached tiles): both go
    // before the graph and the cache.
    delete centralWidget();
    delete scene_;
    scene_ = nullptr;
}

void MainWindow::buildStartGraph() {
    // Something to look at: a Read feeding an Expression.
    graph::Node* read = nullptr;
    if (NodeGraphScene::nodeTypes().contains("Read")) read = scene_->createNode("Read", QPointF(0, 0));
    graph::Node* expr = scene_->createNode("Expression", QPointF(0, 140));
    if (read && expr) graph_->connect(*expr, 0, read);
    // And a generator, shown in the viewer: no file needed to see pixels.
    if (graph::Node* ramp = scene_->createNode("Expression", QPointF(220, 0))) {
        static_cast<nodes::Expression*>(ramp)->setSource(
            "// A test pattern: a colour ramp with a moving circle.\n"
            "param float speed = 8.0 [0, 40] \"Speed\";\n"
            "param float radius = 200.0 [10, 500] \"Radius\";\n"
            "param vec3 disc = vec3(0.4, 0.6, 1.0) [0, 1] \"Disc colour\";\n"
            "vec2 c = vec2(960.0 + float(frame) * speed, 540.0);\n"
            "float d = length(vec2(float(x), float(y)) - c);\n"
            "out = vec4(float(x) / float(width), float(y) / float(height), 0.25, 1.0);\n"
            "if (d < radius) out.rgb = disc;\n");
        scene_->clearSelection();
        scene_->itemFor(ramp)->setSelected(true);
    }
}

}  // namespace tc::app
