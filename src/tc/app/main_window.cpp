#include "tc/app/main_window.h"

#include "tc/app/measure_runner.h"

#include "tc/app/path_editor.h"
#include "tc/app/knobs_widget.h"

#include <algorithm>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QDockWidget>
#include <QPlainTextEdit>
#include <QSettings>
#include <QActionGroup>
#include <QFile>
#include <QDir>
#include <QEventLoop>
#include <QKeySequence>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPushButton>
#include <QElapsedTimer>
#include <QMenuBar>
#include <QProgressDialog>
#include <QScopeGuard>
#include <QStatusBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>
#include <QSplitter>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>

#include "tc/app/crash_handler.h"
#include "tc/app/curve_editor.h"
#include "tc/app/recovery.h"
#include "tc/app/history_panel.h"
#include "tc/app/node_graph_scene.h"
#include "tc/app/node_graph_view.h"
#include "tc/app/node_item.h"
#include "tc/app/properties_bin.h"
#include "tc/app/scene_settings.h"
#include "tc/app/properties_panel.h"
#include "tc/app/python_console.h"
#include "tc/python/embed.h"
#include "tc/app/timeline.h"
#include "tc/app/viewer_panel.h"
#include "tc/app/viewer_widget.h"
#include "tc/nodes/script.h"
#include "tc/scene/macros.h"
#include "tc/scene/scene_file.h"
#ifdef TC_HAVE_IO
#include "tc/io/channel_names.h"
#include "tc/io/write.h"
#endif

#include <atomic>
#include <chrono>
#include <thread>

#include <cmath>

namespace tc::app {

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent),
      cache_(std::make_unique<render::TileCache>(std::size_t{2} << 30)),
      evaluator_(std::make_unique<render::Evaluator>(*cache_)),
      graph_(std::make_unique<graph::Graph>()),
      history_(std::make_unique<scene::History>(*graph_)) {
    setWindowTitle("tech-comper");
    resize(1500, 950);

    // The viewer above the node graph, as in Nuke.
    scene_ = new NodeGraphScene(*graph_, this);
    view_ = new NodeGraphView(scene_);
    viewer_ = new ViewerPanel(*evaluator_);
    timeline_ = new Timeline;
    auto* top = new QWidget;  // the viewer with its timeline under it
    auto* topLayout = new QVBoxLayout(top);
    topLayout->setContentsMargins(0, 0, 0, 0);
    topLayout->setSpacing(0);
    topLayout->addWidget(viewer_, 1);
    topLayout->addWidget(timeline_);
    auto* split = new QSplitter(Qt::Vertical, this);
    split->addWidget(top);
    // Below the viewer: the node graph and the curve editor, as tabs (as in Nuke).
    lowerTabs_ = new QTabWidget;
    lowerTabs_->setDocumentMode(true);
    lowerTabs_->setTabPosition(QTabWidget::North);
    curveEditor_ = new CurveEditor;
    lowerTabs_->addTab(view_, "Node Graph");
    lowerTabs_->addTab(curveEditor_, "Curve Editor");
    split->addWidget(lowerTabs_);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 2);
    split->setSizes({560, 360});
    setCentralWidget(split);
    // The viewer changes only when asked (key 1 / View selected node), never with the selection:
    // edit any node while looking at another.
    connect(view_, &NodeGraphView::viewRequested, this, &MainWindow::viewSelected);
    connect(view_, &NodeGraphView::compareRequested, this, &MainWindow::compareSelected);
    connect(scene_, &NodeGraphScene::nodeAboutToBeRemoved, viewer_, &ViewerPanel::nodeAboutToBeRemoved);
    connect(scene_, &NodeGraphScene::graphChanged, viewer_, &ViewerPanel::scheduleRefresh);
    // The viewer renders in the background: every edit stops that render first, so a node never
    // changes while it is read (a strip of rows at most to wait for).
    // The panels' measurements likewise.
    measures_ = new MeasureRunner(*evaluator_, this);
    graph_->setEditGuard([this] {
        stopMeasuring();
        viewer_->viewer()->stopRendering();
    });

    properties_ = new PropertiesBin(*graph_, this);
    properties_->setMeasures(evaluator_.get());
    auto* dock = new QDockWidget("Properties", this);
    dock->setObjectName("properties");
    dock->setWidget(properties_);
    addDockWidget(Qt::RightDockWidgetArea, dock);
    resizeDocks({dock}, {460}, Qt::Horizontal);
    // Panels open by double-clicking a node, and for nodes made from the create menu.
    connect(scene_, &NodeGraphScene::nodeDoubleClicked, properties_, &PropertiesBin::open);
    connect(view_, &NodeGraphView::convertMacroRequested, this, [this](graph::Node* n) { convertMacros({n}); });
    connect(view_, &NodeGraphView::nodeCreated, properties_, &PropertiesBin::open);
    connect(scene_, &NodeGraphScene::nodeUpdated, properties_, &PropertiesBin::nodeUpdated);
    connect(scene_, &NodeGraphScene::nodeAboutToBeRemoved, properties_, &PropertiesBin::nodeAboutToBeRemoved);
    // Measured values: any change can make the rows' values unknown (shown at once), and what the
    // panels then lack is measured in the background, after the viewer's own image.
    connect(scene_, &NodeGraphScene::graphChanged, this, [this] {
        properties_->clearMeasureErrors();
        properties_->refreshMeasured();
        scheduleMeasuring();
    });
    connect(properties_, &PropertiesBin::panelsChanged, this, &MainWindow::scheduleMeasuring);
    connect(viewer_->viewer(), &ViewerWidget::rendered, this, [this] {
        properties_->refreshMeasured();  // the render may have measured some itself
        scheduleMeasuring();
    });
    connect(measures_, &MeasureRunner::measured, this, [this](quint64 node, const QString& error) {
        properties_->setMeasureError(node, error);
        properties_->refreshMeasured();
        viewer_->viewer()->redraw();  // overlays that waited for a value
    });
    // The curve editor lists the nodes with open panels and follows their changes.
    connect(properties_, &PropertiesBin::panelsChanged, this, [this] {
        refreshCurveNodes();
        std::vector<nodes::Script*> list;
        for (PropertiesPanel* panel : properties_->panels())
            if (auto* e = dynamic_cast<nodes::Script*>(panel->node())) list.push_back(e);
        // Paths: the open panels' are drawn in the viewer; editing stops when its panel closes.
        ViewerWidget* v = viewer_->viewer();
        v->setPathOverlays(list);
        v->setCircleOverlays(list);  // circles: handles while their panel is open
        if (PathEditor* pe = v->pathEditor(); pe->node() && std::find(list.begin(), list.end(), pe->node()) == list.end())
            v->setPathEdit(nullptr, {});
        if (pickNode_ && std::find(list.begin(), list.end(), pickNode_) == list.end()) stopColorPick();
    });
    // A path row's Edit: one path at a time, in the viewer.
    connect(properties_, &PropertiesBin::pathEditToggled, this, [this](graph::Node* node, const QString& knob, bool on) {
        ViewerWidget* v = viewer_->viewer();
        auto* e = dynamic_cast<nodes::Script*>(node);
        if (on && e) {
            for (PropertiesPanel* panel : properties_->panels())
                if (panel->node() != node) panel->knobs()->setPathEditing({});
            v->setPathEdit(e, knob.toStdString());
            v->setFocus();
        } else if (v->pathEditor()->node() == e && v->pathEditor()->knobName() == knob.toStdString()) {
            v->setPathEdit(nullptr, {});
        }
    });
    // The eyedropper: one colour param at a time picks from the viewer.
    connect(properties_, &PropertiesBin::colorPickToggled, this, [this](graph::Node* node, const QString& knob, bool on) {
        if (on) {
            for (PropertiesPanel* panel : properties_->panels())
                if (panel->node() != node) panel->knobs()->setColorPicking({});
            pickNode_ = node;
            pickKnob_ = knob;
            viewer_->viewer()->setColorPick(true);
            viewer_->viewer()->setFocus();
        } else if (pickNode_ == node && pickKnob_ == knob) {
            stopColorPick();
        }
    });
    connect(viewer_->viewer(), &ViewerWidget::colorPicked, this, [this](double r, double g, double b, double) {
        for (PropertiesPanel* panel : properties_->panels())
            if (panel->node() == pickNode_) panel->knobs()->setPickedColor(pickKnob_, r, g, b);
    });
    connect(viewer_->viewer(), &ViewerWidget::colorPickEnded, this, [this] { stopColorPick(); });
    // Colour params' swatches show values as the viewer does (its display and view).
    connect(viewer_->viewer(), &ViewerWidget::displayChanged, this, [this] {
        ViewerWidget* v = viewer_->viewer();
        KnobsWidget::setColorLook(v->display(), v->displayView());
        for (PropertiesPanel* panel : properties_->panels()) panel->knobs()->refresh();
    });
    KnobsWidget::setColorLook(viewer_->viewer()->display(), viewer_->viewer()->displayView());
    // The viewer's selection of points: the edited path's Width and Feather fields follow it.
    viewer_->viewer()->pathEditor()->setOnSelection([this] {
        PathEditor* pe = viewer_->viewer()->pathEditor();
        for (PropertiesPanel* panel : properties_->panels())
            if (panel->node() == pe->node()) panel->knobs()->setPathSelection(pe->selection());
    });
    connect(viewer_->viewer(), &ViewerWidget::pathEditEnded, this, [this] {
        for (PropertiesPanel* panel : properties_->panels()) panel->knobs()->setPathEditing({});
    });
    connect(scene_, &NodeGraphScene::nodeUpdated, this, [this](graph::Node* n) {
        refreshCurveNodes();  // a node may have gained its first animation
        if (auto* e = dynamic_cast<nodes::Script*>(n)) curveEditor_->nodeUpdated(e);
    });
    connect(scene_, &NodeGraphScene::graphChanged, this, [this] { refreshCurveNodes(); });
    // The graph lists a node until after its removal notice, so the curve editor drops it here
    // (its panel, if any, closed first: that refresh still listed it).
    // The refreshes of this removal (its graphChanged) still see the node, so it is skipped until
    // the removal is over.
    // A feedback node's pinned state goes with it (renders are stopped by then: the edit guard).
    connect(scene_, &NodeGraphScene::nodeAboutToBeRemoved, this, [this](graph::Node* n) { evaluator_->releaseFeedback(n); });
    connect(scene_, &NodeGraphScene::nodeAboutToBeRemoved, this, [this](graph::Node* n) {
        curveRemoving_ = n;
        const auto it = std::find(curveNodes_.begin(), curveNodes_.end(), dynamic_cast<nodes::Script*>(n));
        if (it != curveNodes_.end()) {
            if (static_cast<std::size_t>(it - curveNodes_.begin()) < curveOpened_) --curveOpened_;
            curveNodes_.erase(it);
            curveEditor_->setNodes(curveNodes_, curveOpened_);
        }
        QTimer::singleShot(0, this, [this] {
            curveRemoving_ = nullptr;
            refreshCurveNodes();
        });
    });
    connect(curveEditor_, &CurveEditor::frameRequested, this, [this](int f) { timeline_->setFrame(f); });
#ifdef TC_HAVE_IO
    connect(properties_, &PropertiesBin::renderRequested, this, [this](io::Write* w) { renderWrites({w}); });
#endif

    // The timeline drives the frame everywhere; playback steps once the viewer shows each frame.
    timeline_->setWaitForFrames(true);
    connect(timeline_, &Timeline::frameChanged, this, [this](int f) {
        viewer_->viewer()->setPlayDirection(timeline_->direction());
        scene_->setFrame(f);
        properties_->setFrame(f);
        curveEditor_->setFrame(f);
        viewer_->setFrame(f);
        measures_->cancel();  // the old frame's: the new image comes first
        scheduleMeasuring();
    });
    connect(timeline_, &Timeline::playingChanged, this, [this](bool playing) {
        viewer_->viewer()->setPlayDirection(timeline_->direction());
        viewer_->viewer()->setPlaying(playing);
        if (playing) measures_->stop();
        else scheduleMeasuring();
    });
    // Prefetch: the viewer fills the timeline's range in the background.
    viewer_->viewer()->setPrefetchRange(timeline_->first(), timeline_->last());
    connect(timeline_, &Timeline::settingsChanged, this, [this] {
        viewer_->viewer()->setPrefetchRange(timeline_->first(), timeline_->last());
        if (SceneSettings* s = properties_->sceneSettings()) {
            s->setRange(timeline_->first(), timeline_->last());
            s->setFps(timeline_->fps());
        }
        uiModified_ = true;  // not an undo step: modified until saved
        setModified(true);
    });
    connect(timeline_, &Timeline::prefetchToggled, viewer_->viewer(), &ViewerWidget::setPrefetchEnabled);
    connect(viewer_->viewer(), &ViewerWidget::prefetched, this, [this] {
        timeline_->setCachedFrames(viewer_->viewer()->cachedFrames(timeline_->first(), timeline_->last()));
    });
    connect(viewer_->viewer(), &ViewerWidget::rendered, this, [this] {
        timeline_->frameShown();
        timeline_->setCachedFrames(viewer_->viewer()->cachedFrames(timeline_->first(), timeline_->last()));
    });
    // Playback keys where they can't clash with typing: in the viewer and the node graph.
    for (QWidget* w : {static_cast<QWidget*>(viewer_), static_cast<QWidget*>(view_), static_cast<QWidget*>(curveEditor_)}) {
        auto key = [&](QKeySequence k, auto fn) {
            auto* sc = new QShortcut(k, w);
            sc->setContext(Qt::WidgetWithChildrenShortcut);
            connect(sc, &QShortcut::activated, timeline_, fn);
        };
        key(QKeySequence(Qt::Key_Space), &Timeline::togglePlay);
        key(QKeySequence(Qt::Key_Right), &Timeline::stepForward);
        key(QKeySequence(Qt::Key_Left), &Timeline::stepBackward);
        key(QKeySequence(Qt::Key_Home), &Timeline::toFirst);
        key(QKeySequence(Qt::Key_End), &Timeline::toLast);
    }

    QMenu* file = menuBar()->addMenu("&File");
    file->addAction("&New", this, &MainWindow::newScene, QKeySequence::New);
    file->addAction("&Open...", this, &MainWindow::open, QKeySequence::Open);
    file->addAction("&Save", this, &MainWindow::save, QKeySequence::Save);
    file->addAction("Save &As...", this, &MainWindow::saveAs, QKeySequence::SaveAs);
    {
        // Autosave: off or every 30 s .. 5 min, kept between sessions.
        QMenu* autosave = file->addMenu("Auto&save");
        autosave->setObjectName("autosaveMenu");
        auto* group = new QActionGroup(autosave);
        const int stored = QSettings().value("autosave/seconds", 60).toInt();
        for (const auto& [seconds, label] : {std::pair<int, const char*>{0, "Off"}, {30, "Every 30 seconds"}, {60, "Every minute"},
                                            {120, "Every 2 minutes"}, {300, "Every 5 minutes"}}) {
            QAction* a = autosave->addAction(label);
            a->setCheckable(true);
            a->setObjectName(QString("autosave%1").arg(seconds));
            a->setChecked(seconds == stored);
            group->addAction(a);
            connect(a, &QAction::triggered, this, [this, s = seconds] { setAutosaveSeconds(s); });
        }
        autosaveTimer_ = new QTimer(this);
        connect(autosaveTimer_, &QTimer::timeout, this, [this] { autosaveNow(); });
        autosaveSeconds_ = stored;
        if (stored > 0) autosaveTimer_->start(stored * 1000);
    }
    file->addSeparator();
    file->addAction("&Quit", this, &QWidget::close, QKeySequence::Quit);
    connect(scene_, &NodeGraphScene::graphChanged, this, [this] { setModified(true); });
    connect(scene_, &NodeGraphScene::layoutChanged, this, [this] { setModified(true); });
    QMenu* edit = menuBar()->addMenu("&Edit");
    // Text fields keep Ctrl+Z for their own text (they take the shortcut while focused).
    undoAction_ = edit->addAction("&Undo", this, &MainWindow::undo, QKeySequence::Undo);
    redoAction_ = edit->addAction("&Redo", this, &MainWindow::redo);
    redoAction_->setShortcuts({QKeySequence::Redo, QKeySequence(Qt::CTRL | Qt::Key_Y)});
    edit->addSeparator();
    QAction* convertMacros = edit->addAction("Convert to Script", this, [this] { this->convertMacros(scene_->selectedNodes()); });
    convertMacros->setObjectName("convertMacros");
    convertMacros->setToolTip("Make the selected macro nodes plain scripts whose code shows");
    QAction* reloadMacros = edit->addAction("Reload macros", this, &MainWindow::reloadMacros);
    reloadMacros->setObjectName("reloadMacros");
    reloadMacros->setToolTip("Look for macros in the macro folders again and update the scene's macro nodes from their files");
    edit->addSeparator();
    history_->setImplicitCloser([this] {
        QTimer::singleShot(0, this, [this] {
            history_->commit();
            updateModified();  // an edit that changed nothing, or undo's way back to the saved state
        });
    });
    // The Undo History dock (tabbed with the properties): click a step to go back or forward to it.
    historyPanel_ = new HistoryPanel(*history_);
    historyPanel_->setCanMove([this] { return !gesture_; });
    auto* historyDock = new QDockWidget("Undo History", this);
    historyDock->setObjectName("undoHistory");
    historyDock->setWidget(historyPanel_);
    addDockWidget(Qt::RightDockWidgetArea, historyDock);
    tabifyDockWidget(dock, historyDock);
    dock->raise();
    history_->setOnChanged([this] {
        historyPanel_->refresh();
        undoAction_->setEnabled(history_->canUndo());
        redoAction_->setEnabled(history_->canRedo());
        undoAction_->setText(history_->canUndo() ? QString("&Undo %1").arg(QString::fromStdString(history_->undoLabel())) : QString("&Undo"));
        redoAction_->setText(history_->canRedo() ? QString("&Redo %1").arg(QString::fromStdString(history_->redoLabel())) : QString("&Redo"));
        updateModified();
        updateCrashContext();
    });
    qApp->installEventFilter(this);
    // No shortcut here: Delete in the graph view deletes nodes; elsewhere (text fields) it must not.
    edit->addAction("&Delete selected nodes", scene_, &NodeGraphScene::deleteSelected);
    // Copy and paste of nodes: shortcuts of the node graph only (text fields keep theirs), shown
    // in the menu as text.
    edit->addSeparator();
    edit->addAction("&Copy nodes\tCtrl+C", this, &MainWindow::copySelected);
    edit->addAction("Cu&t nodes\tCtrl+X", this, &MainWindow::cutSelected);
    edit->addAction("&Paste nodes\tCtrl+V", this, [this] { paste(); });
    edit->addAction("Paste &connected\tCtrl+Shift+V", this, [this] { pasteConnected(); });
    edit->addAction("D&uplicate nodes\tCtrl+D", this, &MainWindow::duplicateSelected);
    QAction* toggleDisabled = edit->addAction("Disable / enable nodes\tD", this, [this] { this->toggleDisabled(scene_->selectedNodes()); });
    toggleDisabled->setObjectName("toggleDisabled");
    toggleDisabled->setToolTip("A disabled node passes its first input through (black without one)");
    connect(view_, &NodeGraphView::disableRequested, this, [this] { this->toggleDisabled(scene_->selectedNodes()); });
    QAction* sceneSettings = edit->addAction("Scene Settings...\tS", this, &MainWindow::openSceneSettings);
    sceneSettings->setObjectName("sceneSettings");
    sceneSettings->setToolTip("The scene format, frame range and frames per second");
    connect(view_, &NodeGraphView::sceneSettingsRequested, this, &MainWindow::openSceneSettings);
    connect(scene_, &NodeGraphScene::sceneFormatChanged, properties_, &PropertiesBin::refreshAll);
    connect(scene_, &NodeGraphScene::sceneOcioChanged, this, [this] {
        if (loading_) return;  // openFile and newScene apply it once the file name is known
        if (const QString e = applySceneOcio(); !e.isEmpty()) statusBar()->showMessage(e + "; using the default config", 10000);
    });
    connect(view_, &NodeGraphView::copyRequested, this, &MainWindow::copySelected);
    connect(view_, &NodeGraphView::cutRequested, this, &MainWindow::cutSelected);
    connect(view_, &NodeGraphView::pasteRequested, this, [this] { paste(); });
    connect(view_, &NodeGraphView::duplicateRequested, this, &MainWindow::duplicateSelected);
#ifdef TC_HAVE_IO
    QMenu* render = menuBar()->addMenu("&Render");
    render->addAction("Render &selected Writes", this, &MainWindow::renderSelected, QKeySequence(Qt::Key_F7));
    render->addAction("Render &all Writes", this, &MainWindow::renderAll, QKeySequence(Qt::SHIFT | Qt::Key_F7));
#endif
    // Python: the Script Editor (tabbed with the properties) and Script > Run file.
    scriptEditor_ = new ScriptEditorPanel;
    // The bar shown while a script runs (see runPython).
    scriptBar_ = new QWidget;
    {
        auto* l = new QHBoxLayout(scriptBar_);
        l->setContentsMargins(4, 0, 4, 0);
        scriptBarLabel_ = new QLabel("Running script...");
        cancelScript_ = new QPushButton("Cancel");
        cancelScript_->setObjectName("cancelScript");
        cancelScript_->setToolTip("Stops the script (KeyboardInterrupt); Escape too");
        l->addWidget(scriptBarLabel_);
        l->addWidget(cancelScript_);
        connect(cancelScript_, &QPushButton::clicked, this, [this] { scriptCancel_ = true; });
    }
    statusBar()->addPermanentWidget(scriptBar_);
    scriptBar_->hide();
    auto* scriptDock = new QDockWidget("Script Editor", this);
    scriptDock->setObjectName("scriptEditor");
    scriptDock->setWidget(scriptEditor_);
    addDockWidget(Qt::RightDockWidgetArea, scriptDock);
    tabifyDockWidget(dock, scriptDock);
    dock->raise();
    connect(scriptEditor_, &ScriptEditorPanel::runRequested, this, [this](const QString& code) { runScript(code); });
    {
        const QSettings settings;
        scriptEditor_->input()->setPlainText(settings.value("scriptEditor/text").toString());
    }
    QMenu* script = menuBar()->addMenu("&Script");
    script->addAction("&Run file...", this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, "Run Python script", QString(), "Python (*.py);;All files (*)");
        if (!path.isEmpty()) runScriptFile(path);
    });
    recentScripts_ = script->addMenu("Run &recent");
    updateRecentScripts();
    script->addSeparator();
    script->addAction("Show the &Script Editor", this, [scriptDock] {
        scriptDock->show();
        scriptDock->raise();
    });
    script->setEnabled(PythonRuntime::available());
    QMenu* viewMenu = menuBar()->addMenu("&View");
    viewMenu->addAction("&View selected node\t1", this, &MainWindow::viewSelected);  // the key: in the graph view
    viewMenu->addAction("C&ompare with selected node\t2", this, &MainWindow::compareSelected);
    viewMenu->addAction("Clear co&mpare", this, [this] { viewer_->setCompareNode(nullptr); });
    viewMenu->addAction("Clear &region of interest\tAlt+R", this, [this] { viewer_->viewer()->setRoi({}); });
    // Q in the viewer (its own key, as W and Alt+R) or here; the check follows either.
    QAction* overlays = viewMenu->addAction("Show &overlays\tQ");
    overlays->setObjectName("showOverlays");
    overlays->setCheckable(true);
    overlays->setChecked(viewer_->viewer()->overlaysShown());
    connect(overlays, &QAction::toggled, viewer_->viewer(), &ViewerWidget::setOverlaysShown);
    connect(viewer_->viewer(), &ViewerWidget::overlaysToggled, overlays, [overlays](bool on) {
        const QSignalBlocker block(overlays);
        overlays->setChecked(on);
    });
    viewMenu->addAction("&Close all properties", properties_, &PropertiesBin::closeAll);
    viewMenu->addSeparator();
    viewMenu->addAction("&Frame all", this, [this] { view_->frameNodes(false); });
    viewMenu->addAction(dock->toggleViewAction());
    viewMenu->addAction(scriptDock->toggleViewAction());
    if (auto* h = findChild<QDockWidget*>("undoHistory")) viewMenu->addAction(h->toggleViewAction());

    loading_ = true;
    history_->setEnabled(false);
    graph_->setFormat(kDefaultFormat);
    buildStartGraph();
    history_->setEnabled(true);
    history_->clear();
    loading_ = false;
    modified_ = false;
    history_->markSaved();
    updateTitle();
    QTimer::singleShot(0, this, [this] { view_->frameNodes(false); });
}

void MainWindow::updateModified() {
    if (loading_ || !history_) return;
    setModified(uiModified_ || !history_->atSaved());
}

void MainWindow::markSaved() {
    history_->commit();
    history_->markSaved();
    uiModified_ = false;
    setModified(false);
}

void MainWindow::stopColorPick() {
    pickNode_ = nullptr;
    pickKnob_.clear();
    viewer_->viewer()->setColorPick(false);
    for (PropertiesPanel* panel : properties_->panels()) panel->knobs()->setColorPicking({});
}

void MainWindow::refreshCurveNodes() {
    std::vector<nodes::Script*> list;
    for (PropertiesPanel* panel : properties_->panels())
        if (auto* e = dynamic_cast<nodes::Script*>(panel->node())) list.push_back(e);
    const std::size_t opened = list.size();
    // Every Script of the graph: a node with nothing animated yet shows its params as flat
    // lines, and Ctrl+click on a curve animates one.
    for (graph::Node* n : graph_->nodes()) {
        auto* e = dynamic_cast<nodes::Script*>(n);
        if (!e || e == curveRemoving_ || std::find(list.begin(), list.end(), e) != list.end()) continue;
        list.push_back(e);
    }
    if (list == curveNodes_ && opened == curveOpened_) return;
    curveNodes_ = list;
    curveOpened_ = opened;
    curveEditor_->setNodes(list, opened);
}

void MainWindow::setModified(bool modified) {
    if (loading_) return;
    if (modified) autosaveDirty_ = true;
    else removeAutosave();  // saved, or undone back to the saved state
    if (modified_ == modified && !windowTitle().isEmpty()) return;
    modified_ = modified;
    updateTitle();
}

void MainWindow::updateTitle() {
    const QString name = file_.isEmpty() ? "untitled" : QFileInfo(file_).fileName();
    setWindowTitle(QString("%1%2 - tech-comper").arg(name, modified_ ? "*" : ""));
    recovery::SessionRecord::instance().update(file_, autosaveFile_);
    updateCrashContext();
}

void MainWindow::updateCrashContext() {
    if (!history_) return;
    QString text = QString("Scene:    %1%2\n").arg(file_.isEmpty() ? "untitled" : file_, modified_ ? " (modified)" : "");
    if (!autosaveFile_.isEmpty()) text += QString("Autosave: %1\n").arg(autosaveFile_);
    text += QString("Nodes:    %1\n").arg(graph_->size());
    const std::vector<std::string> steps = history_->undoLabels();
    if (!steps.empty()) {
        text += "Last undo steps (newest last):";
        for (std::size_t i = steps.size() > 8 ? steps.size() - 8 : 0; i < steps.size(); ++i) text += "\n  " + QString::fromStdString(steps[i]);
        text += "\n";
    }
    crash::setContext(text.toStdString());
}

QString MainWindow::autosavePath() const {
    QString id = recovery::SessionRecord::instance().id();
    if (id.isEmpty()) {
        if (untitledId_.isEmpty())
            const_cast<MainWindow*>(this)->untitledId_ =
                QString("%1-%2").arg(QCoreApplication::applicationPid()).arg(reinterpret_cast<quintptr>(this), 0, 16);
        id = untitledId_;
    }
    return recovery::autosavePathFor(file_, id);
}

scene::SceneUi MainWindow::currentUi() const {
    scene::SceneUi ui;
    ui.frame = timeline_->frame();
    ui.first = timeline_->first();
    ui.last = timeline_->last();
    ui.fps = timeline_->fps();
    ui.loop = timeline_->loops();
    ui.display = viewer_->viewer()->display().toStdString();
    ui.view = viewer_->viewer()->displayView().toStdString();
    if (graph::Node* shown = viewer_->viewer()->node()) ui.viewed = shown->name();
    return ui;
}

bool MainWindow::autosaveNow(bool force) {
    if (!force && (!autosaveDirty_ || !modified_ || loading_ || gesture_ || scriptRunning_)) return false;
    if (history_) history_->commit();  // a step of this turn's edits, so undo after a recovery starts here
    const QString path = autosavePath();
    QDir().mkpath(QFileInfo(path).path());
    const std::string err = scene::saveFile(path.toStdString(), *graph_, currentUi());
    if (!err.empty()) {
        statusBar()->showMessage(QString("Autosave failed: %1").arg(QString::fromStdString(err)), 10000);
        return false;
    }
    if (!autosaveFile_.isEmpty() && autosaveFile_ != path) QFile::remove(autosaveFile_);
    autosaveFile_ = path;
    autosaveDirty_ = false;
    updateTitle();
    return true;
}

void MainWindow::removeAutosave() {
    autosaveDirty_ = false;
    if (autosaveFile_.isEmpty()) return;
    QFile::remove(autosaveFile_);
    autosaveFile_.clear();
    recovery::SessionRecord::instance().update(file_, autosaveFile_);
}

void MainWindow::setAutosaveSeconds(int seconds) {
    seconds = std::max(0, seconds);
    autosaveSeconds_ = seconds;
    QSettings().setValue("autosave/seconds", seconds);
    if (QAction* a = findChild<QAction*>(QString("autosave%1").arg(seconds))) a->setChecked(true);
    if (seconds > 0) autosaveTimer_->start(seconds * 1000);
    else autosaveTimer_->stop();
}

void MainWindow::setAutosaveIntervalMs(int ms) {
    if (ms > 0) autosaveTimer_->start(ms);
    else autosaveTimer_->stop();
}

void MainWindow::toggleDisabled(const std::vector<graph::Node*>& nodes) {
    std::vector<nodes::Script*> exprs;
    for (graph::Node* n : nodes)
        if (auto* e = dynamic_cast<nodes::Script*>(n)) exprs.push_back(e);
    if (exprs.empty()) return;
    const bool disable = std::any_of(exprs.begin(), exprs.end(), [](const nodes::Script* e) { return !e->disabled(); });
    history_->commit();
    history_->begin(disable ? "Disable" : "Enable");
    for (nodes::Script* e : exprs) e->setDisabled(disable);
    history_->end();
}

void MainWindow::convertMacros(const std::vector<graph::Node*>& nodes) {
    history_->commit();
    history_->begin("Convert to Script");
    for (graph::Node* n : nodes)
        if (auto* e = dynamic_cast<nodes::Script*>(n); e && !e->macro().empty()) e->setMacro("");
    history_->end();
}

QStringList MainWindow::reloadMacros() {
    scene::MacroLibrary::instance().reload();
    QStringList report;
    history_->commit();
    history_->begin("Reload macros");
    for (graph::Node* n : graph_->nodes()) {
        auto* e = dynamic_cast<nodes::Script*>(n);
        if (!e || e->macro().empty()) continue;
        const auto text = scene::MacroLibrary::instance().find(e->macro());
        if (!text || *text == e->source()) continue;
        // Params set or animated by the artist that the new code no longer declares lose their values.
        std::vector<std::string> touched;
        for (const auto& k : e->knobs())
            if (k->animated() || !k->isDefault() || k->hasExpression()) touched.push_back(k->name());
        e->setSource(*text);
        const QString name = QString::fromStdString(e->name());
        if (!e->ok()) {
            report << name + ": the macro '" + QString::fromStdString(e->macro()) + "' doesn't compile any more (it renders black)";
            continue;
        }
        QStringList dropped;
        for (const std::string& k : touched)
            if (!e->knob(k)) dropped << "'" + QString::fromStdString(k) + "'";
        if (!dropped.isEmpty())
            report << name + ": " + (dropped.size() == 1 ? "param " : "params ") + dropped.join(", ") +
                          " isn't in the macro any more, its value was dropped";
    }
    history_->end();
    if (!report.isEmpty()) statusBar()->showMessage("Reload macros: " + report.join("; "), 15000);
    // Node items re-read whether each macro's file is there.
    for (graph::Node* n : graph_->nodes())
        if (NodeItem* item = scene_->itemFor(n)) item->refresh();
    return report;
}

void MainWindow::viewSelected() {
    if (graph::Node* n = scene_->selectedNode()) viewer_->showNode(n);
}

void MainWindow::compareSelected() {
    if (graph::Node* n = scene_->selectedNode()) viewer_->setCompareNode(n);
}

void MainWindow::copySelected() {
    std::vector<const graph::Node*> nodes;
    for (graph::Node* n : scene_->selectedNodes()) nodes.push_back(n);
    if (nodes.empty()) return;
    QGuiApplication::clipboard()->setText(QString::fromStdString(scene::copyNodes(*graph_, nodes)));
    statusBar()->showMessage(QString("Copied %1 node%2").arg(nodes.size()).arg(nodes.size() == 1 ? "" : "s"), 3000);
}

void MainWindow::cutSelected() {
    if (scene_->selectedNodes().empty()) return;
    copySelected();
    history_->begin("Cut");
    scene_->deleteSelected();
    history_->end();
}

bool MainWindow::paste(std::optional<QPointF> at) { return pasteWith(at, nullptr); }

bool MainWindow::pasteConnected() {
    const std::vector<graph::Node*> sel = scene_->selectedNodes();
    if (sel.size() != 1) {
        statusBar()->showMessage("Select the one node to connect the paste to", 4000);
        return false;
    }
    return pasteWith(std::nullopt, sel.front());
}

bool MainWindow::pasteWith(std::optional<QPointF> at, const graph::Node* feed) {
    const std::string text = QGuiApplication::clipboard()->text().toStdString();
    if (!at) {
        // The cursor in the node graph, else its centre.
        const QPoint p = view_->viewport()->mapFromGlobal(QCursor::pos());
        at = view_->mapToScene(view_->viewport()->rect().contains(p) ? p : view_->viewport()->rect().center());
    }
    // Check it is a scene before touching the graph (no empty undo step, no stopped render).
    {
        graph::Graph scratch;
        const scene::PasteResult test = scene::pasteNodes(text, scratch);
        if (!test.ok || test.nodes.empty()) {
            statusBar()->showMessage("Nothing to paste: the clipboard holds no nodes", 4000);
            return false;
        }
    }
    history_->begin(feed ? "Paste connected" : "Paste");
    const scene::PasteResult r = scene::pasteNodes(text, *graph_, std::make_pair(at->x(), at->y()));
    // The first pasted node whose first input is free takes the fed node (its inputs from the
    // paste itself are already made).
    bool connected = false;
    if (feed)
        for (graph::Node* n : r.nodes)
            if (!connected && n->inputCount() > 0 && !n->input(0)) connected = graph_->connect(*n, 0, feed);
    history_->end();
    scene_->selectNodes(r.nodes);
    QString msg = QString("Pasted %1 node%2").arg(r.nodes.size()).arg(r.nodes.size() == 1 ? "" : "s");
    if (feed && !connected) msg += " (nothing took the selected node: no free input)";
    if (!r.warnings.empty()) msg += QString(" (%1)").arg(QString::fromStdString(r.warnings.front()));
    statusBar()->showMessage(msg, 4000);
    return true;
}

void MainWindow::duplicateSelected() {
    const std::vector<graph::Node*> sel = scene_->selectedNodes();
    if (sel.empty()) return;
    std::vector<const graph::Node*> nodes(sel.begin(), sel.end());
    double x0 = 1e300, y0 = 1e300;
    for (const graph::Node* n : nodes) {
        const auto p = graph_->position(*n);
        x0 = std::min(x0, p.x);
        y0 = std::min(y0, p.y);
    }
    const std::string text = scene::copyNodes(*graph_, nodes);
    history_->begin("Duplicate");
    const scene::PasteResult r = scene::pasteNodes(text, *graph_, std::make_pair(x0 + 40.0, y0 + 40.0));
    history_->end();
    scene_->selectNodes(r.nodes);
}

void MainWindow::clearGraph() {
    while (graph_->size()) graph_->remove(*graph_->nodes().front());
    graph_->setFormat(kDefaultFormat);  // an opened scene's own replace these
    graph_->setOcio({});
}

void MainWindow::stopMeasuring() {
    measures_->stop();
    scheduleMeasuring();  // what still shows a dash after this starts again
}

void MainWindow::scheduleMeasuring() {
    if (measuringScheduled_) return;
    measuringScheduled_ = true;
    QTimer::singleShot(0, this, [this] {
        measuringScheduled_ = false;
        properties_->refreshMeasured();  // a removed node is gone only now
        // Never during playback; the viewer's image first (its rendered() comes back here).
        if (renderingWrites_ || timeline_->isPlaying() || viewer_->viewer()->isRendering()) return;
        std::vector<const graph::Node*> nodes;
        for (PropertiesPanel* panel : properties_->panels())
            if (panel->node() && panel->knobs()->waitingForMeasures()) nodes.push_back(panel->node());
        if (!nodes.empty()) measures_->request(std::move(nodes), timeline_->frame());
    });
}

QString MainWindow::applySceneOcio() {
    std::string error;
    std::shared_ptr<const color::Config> config = scene::sceneConfig(*graph_, file_.toStdString(), error);
    if (!config) config = defaultConfig_;
    if (config != color::Config::current()) {
        stopMeasuring();
        viewer_->viewer()->stopRendering();
        color::Config::setCurrent(config);
        viewer_->configChanged();
        viewer_->scheduleRefresh();
    }
    ocioError_ = QString::fromStdString(error);
    showOcioStatus();
    return ocioError_;
}

void MainWindow::showOcioStatus() {
    SceneSettings* s = properties_->sceneSettings();
    if (!s) return;
    const auto config = color::Config::current();
    QString text = QString("Using %1 (working space %2)").arg(QString::fromStdString(config->source()), QString::fromStdString(config->workingSpace()));
    if (!ocioError_.isEmpty()) text = ocioError_ + "\n" + text;
    s->setOcioStatus(text, !ocioError_.isEmpty());
}

SceneSettings* MainWindow::openSceneSettings() {
    bool created = false;
    SceneSettings* s = properties_->openScene(&created);
    if (created) {
        s->setRange(timeline_->first(), timeline_->last());
        s->setFps(timeline_->fps());
        connect(s, &SceneSettings::rangeEdited, timeline_, &Timeline::setRange);
        connect(s, &SceneSettings::fpsEdited, timeline_, &Timeline::setFps);
        showOcioStatus();
    }
    if (QDockWidget* dock = findChild<QDockWidget*>("properties")) dock->raise();
    return s;
}

bool MainWindow::maybeSave() {
    if (!modified_) return true;
    const auto answer = QMessageBox::question(this, "tech-comper", QString("Save the changes to %1?").arg(file_.isEmpty() ? "untitled" : QFileInfo(file_).fileName()),
                                              QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (answer == QMessageBox::Cancel) return false;
    if (answer == QMessageBox::Save) return save();
    return true;
}

void MainWindow::newScene() {
    if (!maybeSave()) return;
    removeAutosave();
    loading_ = true;
    history_->setEnabled(false);
    clearGraph();
    history_->setEnabled(true);
    history_->clear();
    loading_ = false;
    file_.clear();
    applySceneOcio();
    markSaved();
    updateTitle();
}

void MainWindow::open() {
    if (!maybeSave()) return;
    const QString path = QFileDialog::getOpenFileName(this, "Open scene", file_.isEmpty() ? QString() : QFileInfo(file_).path(),
                                                      "tech-comper scenes (*.tcs);;All files (*)");
    if (!path.isEmpty()) openFile(path);
}

bool MainWindow::openFile(const QString& path, bool quiet) {
    // An autosave newer than the file: the last session ended with unsaved changes (a crash, or
    // the machine went down).
    const QString autosave = recovery::autosavePathFor(path, QString());
    const QFileInfo autosaveInfo(autosave);
    if (autosaveInfo.exists() && autosave != autosaveFile_ && autosaveInfo.lastModified() > QFileInfo(path).lastModified() &&
        (!quiet || recoverPrompt_)) {
        Recover choice = Recover::Saved;
        if (recoverPrompt_) {
            choice = recoverPrompt_(path, autosave);
        } else {
            QMessageBox box(QMessageBox::Question, "Open scene",
                            QString("%1 has an autosave from %2, newer than the file (%3): the last session ended without saving it.")
                                .arg(QFileInfo(path).fileName(), autosaveInfo.lastModified().toString("d MMM, HH:mm:ss"),
                                     QFileInfo(path).lastModified().toString("d MMM, HH:mm:ss")),
                            QMessageBox::NoButton, this);
            QPushButton* recover = box.addButton("Recover the autosave", QMessageBox::AcceptRole);
            QPushButton* saved = box.addButton("Open the saved file", QMessageBox::RejectRole);
            QPushButton* discard = box.addButton("Open the saved file, delete the autosave", QMessageBox::DestructiveRole);
            box.setDefaultButton(recover);
            box.exec();
            if (box.clickedButton() == recover) choice = Recover::Autosave;
            else if (box.clickedButton() == discard) choice = Recover::SavedDiscard;
            else if (box.clickedButton() == saved) choice = Recover::Saved;
        }
        if (choice == Recover::Autosave) return loadScene(autosave, path, quiet, true);
        if (choice == Recover::SavedDiscard) QFile::remove(autosave);
    }
    return loadScene(path, path, quiet, false);
}

bool MainWindow::recoverAutosave(const QString& autosave, const QString& scene) {
    if (!maybeSave()) return false;
    return loadScene(autosave, scene, false, true);
}

bool MainWindow::loadScene(const QString& source, const QString& path, bool quiet, bool recovered) {
    // Read into a separate graph first: a bad file leaves the current scene alone.
    graph::Graph probe;
    const auto check = scene::loadFile(source.toStdString(), probe);
    if (!check.ok) {
        if (!quiet) QMessageBox::critical(this, "Open scene", QString("Can't open %1:\n%2").arg(source, QString::fromStdString(check.error)));
        return false;
    }
    removeAutosave();  // the scene being replaced: its changes were saved or discarded (maybeSave)
    loading_ = true;
    history_->setEnabled(false);
    clearGraph();
    auto r = scene::loadFile(source.toStdString(), *graph_);
    history_->setEnabled(true);
    history_->clear();
    // The scene's OCIO config before the viewer's display and view (they are the config's names).
    file_ = path;
    if (const QString e = applySceneOcio(); !e.isEmpty()) r.warnings.push_back(e.toStdString() + "; using the default config");
    timeline_->pause();
    timeline_->setRange(r.ui.first, r.ui.last);
    timeline_->setFps(r.ui.fps);
    timeline_->setLoop(r.ui.loop);
    if (!r.ui.display.empty()) viewer_->setDisplayView(QString::fromStdString(r.ui.display), QString::fromStdString(r.ui.view));
    timeline_->setFrame(static_cast<int>(std::lround(r.ui.frame)));
    loading_ = false;
    file_ = path;
    markSaved();
    if (recovered) {
        // Unsaved changes to `path`: the autosave stays until the scene is saved (the next
        // autosave replaces it).
        autosaveFile_ = source;
        uiModified_ = true;
        setModified(true);
        autosaveDirty_ = false;
        statusBar()->showMessage(QString("Recovered the autosave of %1: save to keep it").arg(path.isEmpty() ? "an untitled scene" : QFileInfo(path).fileName()), 10000);
    }
    updateTitle();
    scene_->clearSelection();
    viewer_->showNode(nullptr);
    if (graph::Node* n = graph_->find(r.ui.viewed)) {
        if (NodeItem* item = scene_->itemFor(n)) item->setSelected(true);
        viewer_->showNode(n);
        properties_->open(n);
    }
    QTimer::singleShot(0, this, [this] { view_->frameNodes(false); });
    if (!r.warnings.empty() && !quiet) {
        QStringList lines;
        for (const std::string& w : r.warnings) lines << QString::fromStdString(w);
        QMessageBox::warning(this, "Open scene", QString("%1 opened, with problems:\n\n%2").arg(QFileInfo(source).fileName(), lines.join("\n")));
    }
    return true;
}

bool MainWindow::saveFile(const QString& path, bool quiet) {
    const std::string err = scene::saveFile(path.toStdString(), *graph_, currentUi());
    if (!err.empty()) {
        if (!quiet) QMessageBox::critical(this, "Save scene", QString::fromStdString(err));
        return false;
    }
    const bool moved = file_ != path;
    file_ = path;
    if (moved && !graph_->ocio().empty()) applySceneOcio();  // a relative path follows the file
    markSaved();
    updateTitle();
    return true;
}

bool MainWindow::save() { return file_.isEmpty() ? saveAs() : saveFile(file_); }

bool MainWindow::saveAs() {
    QString path = QFileDialog::getSaveFileName(this, "Save scene", file_.isEmpty() ? "untitled.tcs" : file_, "tech-comper scenes (*.tcs)");
    if (path.isEmpty()) return false;
    if (QFileInfo(path).suffix().isEmpty()) path += ".tcs";
    return saveFile(path);
}

bool MainWindow::renderWrites(const std::vector<io::Write*>& writes, bool quiet, QString* error) {
#ifdef TC_HAVE_IO
    auto fail = [&](const QString& msg) {
        if (error) *error = msg;
        if (!quiet) QMessageBox::critical(this, "Render", msg);
        statusBar()->showMessage(msg, 10000);
        return false;
    };
    if (writes.empty()) return fail("Nothing to render: select a Write node, or add one (Tab > Write).");
    int total = 0;
    for (const io::Write* w : writes) total += w->lastFrame() - w->firstFrame() + 1;
    // Modal: the graph must not change while frames render (the evaluator reads the nodes). Each
    // frame renders on a worker thread, so the dialog stays live and Cancel stops mid-frame
    // (nothing is written for that frame). The viewer's render stops first: it would compete.
    timeline_->pause();
    measures_->stop();
    renderingWrites_ = true;
    const auto measureAfter = qScopeGuard([this] {
        renderingWrites_ = false;
        scheduleMeasuring();
    });
    viewer_->viewer()->stopRendering();
    QProgressDialog progress("Rendering...", "Cancel", 0, total, this);
    progress.setWindowTitle("Render");
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(0);
    const auto start = std::chrono::steady_clock::now();
    std::atomic<bool> cancel{false};
    connect(&progress, &QProgressDialog::canceled, this, [&cancel] { cancel = true; });
    int done = 0;
    for (const io::Write* w : writes) {
        for (int f = w->firstFrame(); f <= w->lastFrame(); ++f) {
            progress.setLabelText(QString("%1: frame %2 (%3 of %4)\n%5")
                                      .arg(QString::fromStdString(w->name()))
                                      .arg(f)
                                      .arg(done + 1)
                                      .arg(total)
                                      .arg(QString::fromStdString(io::resolveFramePath(w->path(), f))));
            progress.setValue(done);
            QCoreApplication::processEvents();
            std::string err;
            bool cancelled = progress.wasCanceled();
            if (!cancelled) {
                QEventLoop wait;
                std::thread worker([&] {
                    try {
                        err = w->render(*evaluator_, f, &cancel);
                    } catch (const graph::RenderCancelled&) {
                        cancelled = true;
                    } catch (const std::exception& e) {
                        err = e.what();
                    }
                    QMetaObject::invokeMethod(&wait, [&wait] { wait.quit(); }, Qt::QueuedConnection);
                });
                wait.exec();  // the dialog's Cancel works meanwhile
                worker.join();
            }
            if (cancelled || progress.wasCanceled()) {
                statusBar()->showMessage(QString("Render cancelled after %1 of %2 frames.").arg(done).arg(total), 10000);
                if (error) *error = "cancelled";
                return false;
            }
            if (!err.empty()) {
                progress.cancel();
                return fail(QString("Frame %1: %2").arg(f).arg(QString::fromStdString(err)));
            }
            ++done;
        }
    }
    progress.setValue(total);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    statusBar()->showMessage(QString("Rendered %1 frame%2 in %3 s.").arg(total).arg(total == 1 ? "" : "s").arg(s, 0, 'f', 2), 10000);
    if (error) error->clear();
    return true;
#else
    (void)writes;
    if (error) *error = "built without file I/O";
    if (!quiet) QMessageBox::critical(this, "Render", "Built without file I/O (TC_ENABLE_IO).");
    return false;
#endif
}

void MainWindow::renderSelected() {
#ifdef TC_HAVE_IO
    std::vector<io::Write*> writes;
    for (QGraphicsItem* i : scene_->selectedItems())
        if (i->type() == NodeItem::Type)
            if (auto* w = dynamic_cast<io::Write*>(&static_cast<NodeItem*>(i)->node())) writes.push_back(w);
    renderWrites(writes);
#endif
}

void MainWindow::renderAll() {
#ifdef TC_HAVE_IO
    std::vector<io::Write*> writes;
    for (graph::Node* n : graph_->nodes())
        if (auto* w = dynamic_cast<io::Write*>(n)) writes.push_back(w);
    renderWrites(writes);
#endif
}

void MainWindow::undo() {
    if (gesture_) return;  // not in the middle of a drag
    history_->undo();
}

void MainWindow::redo() {
    if (gesture_) return;
    history_->redo();
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    // A script runs (and processes events now and then): input waits, except for its Cancel
    // button; Escape cancels. Events to windows pass (they forward to widgets, filtered here).
    if (scriptRunning_) {
        switch (event->type()) {
        case QEvent::KeyPress:
            if (static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) scriptCancel_ = true;
            [[fallthrough]];
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseButtonDblClick:
        case QEvent::MouseMove:
        case QEvent::Wheel:
        case QEvent::KeyRelease:
        case QEvent::ShortcutOverride:
        case QEvent::ContextMenu:
        case QEvent::TabletPress:
        case QEvent::TouchBegin:
        case QEvent::DragEnter:
        case QEvent::Drop:
            if (watched->isWidgetType() && watched != cancelScript_) return true;
            break;
        case QEvent::Shortcut: return true;  // menu and QShortcut keys
        default: break;
        }
    }
    // A press to its release is one undo step: a slider or node drag, a pipe drag. Mouse events
    // can reach several objects (propagation to parents), so this counts presses, not deliveries.
    if (event->type() == QEvent::MouseButtonPress && !gesture_) {
        gesture_ = true;
        history_->begin();
    } else if (event->type() == QEvent::MouseButtonRelease && gesture_) {
        gesture_ = false;
        history_->end();
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    if (scriptRunning_) {  // cancel the script first; close again after it stops
        scriptCancel_ = true;
        event->ignore();
        return;
    }
    if (maybeSave()) {
        removeAutosave();  // saved or discarded on purpose
        event->accept();
    } else {
        event->ignore();
    }
}

// tc.app for scripts: this window's graph, selection, frame, viewer and Script Editor.
struct MainWindow::PythonBridge final : python::App {
    MainWindow& w;
    explicit PythonBridge(MainWindow& window) : w(window) {}
    graph::Graph& graph() override { return *w.graph_; }
    std::vector<graph::Node*> selected() override {
        std::vector<graph::Node*> out;
        for (QGraphicsItem* i : w.scene_->selectedItems())
            if (i->type() == NodeItem::Type) out.push_back(&static_cast<NodeItem*>(i)->node());
        return out;
    }
    double frame() override { return w.timeline_->frame(); }
    void setFrame(double f) override { w.timeline_->setFrame(int(std::lround(f))); }
    void view(graph::Node* n) override { w.viewer_->showNode(n); }
    void open(graph::Node* n) override { w.properties_->open(n); }
    void write(const std::string& text, bool error) override { w.scriptEditor_->append(QString::fromStdString(text), error); }
    std::string addMenu(const std::string& path, const std::string& shortcut, std::function<bool()> run) override {
        return w.addScriptMenu(path, shortcut, std::move(run));
    }
    bool removeMenu(const std::string& path) override { return w.removeScriptMenu(path); }
    // During a render from a script: pump as the trace hook does, report Cancel.
    bool poll() override {
        const auto* control = static_cast<const PythonRuntime::Control*>(w.scriptControl_);
        if (!control) return false;
        if (control->pump) control->pump();
        return w.scriptCancel_;
    }
};

bool MainWindow::runPython(const QString& label, const std::function<bool(const void* control)>& body) {
    if (scriptRunning_) {
        scriptEditor_->append("a script is already running\n", true);
        return false;
    }
    if (!python_) python_ = std::make_unique<PythonBridge>(*this);
    scriptRunning_ = true;
    scriptCancel_ = false;
    QElapsedTimer clock;
    clock.start();
    PythonRuntime::Control control;
    control.cancel = &scriptCancel_;
    control.pump = [this, &clock, label] {
        if (!scriptBar_->isVisible() && clock.elapsed() >= 300) {
            scriptBarLabel_->setText(QString("Running %1...").arg(label));
            scriptBar_->show();
        }
        QCoreApplication::processEvents();
    };
    history_->begin(label.toStdString());  // the whole run is one undo step
    scriptControl_ = &control;
    const bool ok = body(&control);
    scriptControl_ = nullptr;
    history_->end();
    scriptBar_->hide();
    scriptRunning_ = false;
    if (scriptCancel_) scriptEditor_->append("cancelled\n", true);
    scriptCancel_ = false;
    return ok;
}

bool MainWindow::runScript(const QString& code, const QString& from) {
    scriptEditor_->echo(code, from);
    return runPython("Script", [&](const void* c) {
        return PythonRuntime::run(code, from, python_.get(), static_cast<const PythonRuntime::Control*>(c));
    });
}

QAction* MainWindow::scriptMenuAction(const QString& path) const {
    const auto it = scriptMenus_.find(path.toStdString());
    return it == scriptMenus_.end() ? nullptr : it->second;
}

std::string MainWindow::addScriptMenu(const std::string& path, const std::string& shortcut, std::function<bool()> run) {
    const QStringList parts = QString::fromStdString(path).split('/', Qt::SkipEmptyParts);
    if (parts.size() < 2) return "a menu entry needs a menu and a name: 'Tools/My tool'";
    QKeySequence keys;
    if (!shortcut.empty()) {
        keys = QKeySequence::fromString(QString::fromStdString(shortcut), QKeySequence::PortableText);
        if (keys.isEmpty() || keys[0].key() == Qt::Key_unknown) return "not a shortcut: '" + shortcut + "' (e.g. 'Ctrl+Shift+T')";
    }
    removeScriptMenu(path);
    auto title = [](const QAction* a) { return a->text().remove('&'); };
    QMenu* menu = nullptr;
    for (QAction* a : menuBar()->actions())
        if (a->menu() && title(a) == parts[0]) menu = a->menu();
    if (!menu) {
        menu = menuBar()->addMenu(parts[0]);
        scriptMenuMenus_.insert(menu);
    }
    for (int i = 1; i + 1 < parts.size(); ++i) {
        QMenu* sub = nullptr;
        for (QAction* a : menu->actions())
            if (a->menu() && title(a) == parts[i]) sub = a->menu();
        if (!sub) {
            sub = menu->addMenu(parts[i]);
            scriptMenuMenus_.insert(sub);
        }
        menu = sub;
    }
    QAction* action = menu->addAction(parts.last());
    action->setShortcut(keys);
    const QString label = parts.last(), where = QString::fromStdString(path);
    connect(action, &QAction::triggered, this, [this, run = std::move(run), label, where] {
        scriptEditor_->echo(QString("# %1").arg(where), "menu");
        runPython(label, [&](const void* c) { return PythonRuntime::call(run, python_.get(), static_cast<const PythonRuntime::Control*>(c)); });
    });
    scriptMenus_[path] = action;
    return {};
}

bool MainWindow::removeScriptMenu(const std::string& path) {
    const auto it = scriptMenus_.find(path);
    if (it == scriptMenus_.end()) return false;
    QAction* action = it->second;
    scriptMenus_.erase(it);
    QWidget* parent = action->parentWidget();
    delete action;
    // Menus made for script entries go when they are empty.
    for (auto* m = qobject_cast<QMenu*>(parent); m && scriptMenuMenus_.count(m) && m->actions().isEmpty();) {
        QWidget* up = m->parentWidget();  // the menu (or menu bar) holding it
        scriptMenuMenus_.erase(m);
        delete m;
        m = qobject_cast<QMenu*>(up);
    }
    return true;
}

bool MainWindow::runScriptFile(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        scriptEditor_->append(QString("can't read %1\n").arg(path), true);
        return false;
    }
    QSettings settings;
    QStringList recent = settings.value("scriptEditor/recent").toStringList();
    recent.removeAll(path);
    recent.prepend(path);
    while (recent.size() > 8) recent.removeLast();
    settings.setValue("scriptEditor/recent", recent);
    updateRecentScripts();
    return runScript(QString::fromUtf8(f.readAll()), path);
}

void MainWindow::updateRecentScripts() {
    recentScripts_->clear();
    const QStringList recent = QSettings().value("scriptEditor/recent").toStringList();
    for (const QString& p : recent) recentScripts_->addAction(p, this, [this, p] { runScriptFile(p); });
    recentScripts_->setEnabled(!recent.isEmpty());
}

QString MainWindow::runStartupScript() {
    QString path = qEnvironmentVariable("TC_STARTUP");
    if (path.isEmpty()) {
        path = QDir(recovery::appDir()).filePath("startup.py");
        if (!QFileInfo::exists(path)) return {};
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        scriptEditor_->append(QString("the startup script %1 can't be read\n").arg(path), true);
        return path;
    }
    if (!python_) python_ = std::make_unique<PythonBridge>(*this);
    scriptEditor_->echo(QString("# (%1 lines)").arg(QString::fromUtf8(f.peek(1 << 20)).count('\n') + 1), "startup: " + path);
    loading_ = true;
    history_->setEnabled(false);
    PythonRuntime::run(QString::fromUtf8(f.readAll()), path, python_.get());
    history_->setEnabled(true);
    history_->clear();
    loading_ = false;
    return path;
}

MainWindow::~MainWindow() {
    QSettings().setValue("scriptEditor/text", scriptEditor_->input()->toPlainText());
    // Scripts' handles to this graph raise from now on; tc.app has no app until the next run.
#if defined(TC_HAVE_PYTHON)
    python::forgetGraph(graph_.get());
    if (python_ && python::app() == python_.get()) python::setApp(nullptr);
#endif
    // Items, panels and the viewer reference graph nodes (the viewer also pins cached tiles):
    // they go before the graph and the cache. The viewer's render stops first.
    qApp->removeEventFilter(this);
    measures_->stop();
    viewer_->viewer()->stopRendering();
    graph_->setEditGuard({});
    properties_->closeAll();
    delete centralWidget();
    delete scene_;
    scene_ = nullptr;
}

void MainWindow::buildStartGraph() {
    // Something to look at: a Read feeding a Script.
    graph::Node* read = nullptr;
    if (NodeGraphScene::nodeTypes().contains("Read")) read = scene_->createNode("Read", QPointF(0, 0));
    graph::Node* expr = scene_->createNode("Script", QPointF(0, 140));
    if (read && expr) graph_->connect(*expr, 0, read);
    // And a generator, shown in the viewer: no file needed to see pixels.
    if (graph::Node* ramp = scene_->createNode("Script", QPointF(220, 0))) {
        static_cast<nodes::Script*>(ramp)->setSource(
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
        viewer_->showNode(ramp);
        properties_->open(ramp);
    }
}

}  // namespace tc::app
