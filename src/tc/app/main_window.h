#pragma once

#include <QMainWindow>

#include "tc/color/color.h"
#include "tc/core/box.h"
#include <QMenu>
#include <QTabWidget>
#include <QPointF>
#include <QString>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <optional>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/render/evaluator.h"
#include "tc/render/tile_cache.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"

class QLabel;
class QTimer;
class QPushButton;

namespace tc::io {
class Write;
}

namespace tc::nodes {
class Script;
}

namespace tc::app {

class MeasureRunner;

class SceneSettings;

class CurveEditor;
class HistoryPanel;
class NodeGraphScene;
class NodeGraphView;
class PropertiesBin;
class ScriptEditorPanel;
class Timeline;
class ViewerPanel;

// The application window: the viewer over the node graph, the properties bin (panels of the
// nodes opened by double-clicking) docked on the right, the timeline under the viewer.
class MainWindow final : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    graph::Graph& graph() { return *graph_; }
    render::Evaluator& evaluator() { return *evaluator_; }
    NodeGraphScene* scene() const { return scene_; }
    NodeGraphView* view() const { return view_; }
    PropertiesBin* properties() const { return properties_; }
    ViewerPanel* viewer() const { return viewer_; }
    Timeline* timeline() const { return timeline_; }
    ScriptEditorPanel* scriptEditor() const { return scriptEditor_; }
    CurveEditor* curveEditor() const { return curveEditor_; }
    // The lower area's tabs: Node Graph, Curve Editor.
    QTabWidget* lowerTabs() const { return lowerTabs_; }

    // Python (the Script Editor, Script > Run file, the startup script): runs `code` on the open
    // graph as one undo step ("Script"); its output and errors go to the Script Editor. False on an
    // error (what ran before the error stays, undoable).
    bool runScript(const QString& code, const QString& from = "Script Editor");
    // While Python runs (scripts, script menu entries), the app stays responsive: events are
    // processed about every 50 ms (renders arrive), a "Running script... Cancel" bar shows after
    // 300 ms, and input other than its Cancel button (or Escape, which cancels too) is held back.
    // Cancel raises KeyboardInterrupt in the script. One run at a time.
    bool scriptRunning() const { return scriptRunning_; }
    void cancelScript() { scriptCancel_ = true; }
    QWidget* scriptBar() const { return scriptBar_; }
    // Menu entries scripts added (tc.app.add_menu): path -> action.
    QAction* scriptMenuAction(const QString& path) const;
    bool runScriptFile(const QString& path);
    // The startup script: $TC_STARTUP, else ~/.tech-comper/startup.py if it exists (the app's
    // main() calls this once; not undoable). Returns the file run, or empty.
    QString runStartupScript();
    // Undo and redo (Edit menu). A mouse press to its release is one step (a slider or node
    // drag); other edits are one step per event-loop turn.
    scene::History& history() { return *history_; }
    void undo();
    void redo();

    // Scene files (.tcs). openFile replaces the graph (false, with a message box unless quiet,
    // if the file can't be read); saveFile writes the graph and the view state.
    bool openFile(const QString& path, bool quiet = false);
    bool saveFile(const QString& path, bool quiet = false);
    const QString& currentFile() const { return file_; }
    bool isModified() const { return modified_; }

    // Autosave (File > Autosave; QSettings "autosave/seconds", default 60, 0 = off): every interval,
    // when the scene changed since the last autosave, the scene is written to autosavePath()
    // (recovery::autosavePathFor: never the scene file). Save, New, Open, a normal quit and undo
    // back to the saved state remove it. autosaveNow returns whether it wrote (force: even without
    // changes; skipped mid-gesture, while loading or while a script runs unless forced).
    bool autosaveNow(bool force = false);
    QString autosavePath() const;
    int autosaveSeconds() const { return autosaveSeconds_; }
    void setAutosaveSeconds(int seconds);  // 0: off; saved in QSettings
    void setAutosaveIntervalMs(int ms);    // tests: the timer alone, not saved
    // Opening a scene whose autosave is newer than the file asks (a message box; tests replace it):
    // open the autosave (as unsaved changes to the scene), the saved file (the autosave stays and
    // is offered again), or the saved file deleting the autosave.
    enum class Recover { Autosave, Saved, SavedDiscard };
    void setRecoverPrompt(std::function<Recover(const QString& scene, const QString& autosave)> prompt) { recoverPrompt_ = std::move(prompt); }
    // Opens an autosave as unsaved changes to `scene` (empty: an untitled scene). main() calls it
    // after a crash when the user chooses Recover.
    bool recoverAutosave(const QString& autosave, const QString& scene);
    // Removes every node (File > New does this after asking to save).
    void clearGraph();
    // File > New: asks to save, then an empty untitled scene.
    void newScene();
    // Shows the selected node in the viewer (key 1 in the node graph, View > View selected node).
    void viewSelected();
    // Macros: makes macro nodes plain scripts (their code shows), one undo step "Convert to
    // Script"; rescans the macro folders and gives every macro node its file's code where it
    // differs, one undo step "Reload macros" (knob values kept as on any recompile).
    void convertMacros(const std::vector<graph::Node*>& nodes);
    // D: disables the Script nodes among `nodes` when any of them is enabled, else enables
    // them all; one undo step ("Disable" / "Enable").
    void toggleDisabled(const std::vector<graph::Node*>& nodes);
    // S in the node graph, Edit > Scene Settings...: opens the scene settings in the properties
    // bin (on top), its range and fps kept in step with the timeline's.
    SceneSettings* openSceneSettings();
    // The scene format of new scenes and of opened ones that have none.
    static constexpr core::Box2i kDefaultFormat{0, 0, 1920, 1080};
    // Makes the scene's OCIO config (Graph::ocio, relative to the scene file) the app's
    // color::Config::current(), or the config the app started with when the setting is empty or
    // can't be loaded; the viewer's menus follow. Returns the load error, empty when none.
    QString applySceneOcio();
    // Returns what it reports in the status bar: per node, the params whose values were dropped
    // (gone from the macro) and scripts that don't compile any more.
    QStringList reloadMacros();
    void compareSelected();  // B = the selected node (key 2); wipe if compare was off

    // Copy and paste of nodes (Ctrl+C / X / V / D in the node graph, the Edit menu): the selected
    // nodes go to the system clipboard as scene text (.tcs, connections between them kept), so
    // they paste into another session or a text editor. Paste adds them with new ids and free
    // names, selected, their top-left at `at` (scene coordinates; default: the cursor in the node
    // graph, else its centre), as one undo step. Duplicate pastes a copy 40 px right and down.
    void copySelected();
    void cutSelected();
    // False (with a status message) if the clipboard holds no nodes.
    bool paste(std::optional<QPointF> at = std::nullopt);
    bool pasteWith(std::optional<QPointF> at, const graph::Node* feed);
    // Paste with the selected node (one) feeding the first pasted node whose first input is free:
    // one undo step, "Paste connected". False (and nothing changes) without exactly one selected node.
    bool pasteConnected();
    void duplicateSelected();
    HistoryPanel* historyPanel() const { return historyPanel_; }

    // Renders Write nodes' frame ranges, one frame after another on a worker thread, behind a
    // modal progress dialog (the graph can't change meanwhile; Cancel stops mid-frame, and that
    // frame isn't written). Returns false on the first error (shown in a message box unless
    // quiet; also in *error) or when cancelled.
    bool renderWrites(const std::vector<io::Write*>& writes, bool quiet = false, QString* error = nullptr);
    // The Render menu's commands: the selected Write nodes, or every one in the graph.
    void renderSelected();
    void renderAll();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    // The eyedropper's target: the node and colour param picked into (null: not picking).
    graph::Node* pickNode_ = nullptr;
    QString pickKnob_;
    void stopColorPick();
    void buildStartGraph();
    void setModified(bool modified);
    // The curve editor's nodes: the open panels' first, then the graph's Scripts with
    // animated params. Called when the graph or the panels change.
    void refreshCurveNodes();
    std::vector<nodes::Script*> curveNodes_;
    std::size_t curveOpened_ = 0;
    const graph::Node* curveRemoving_ = nullptr;  // being removed: not listed
    // Modified: the history isn't at the saved step, or settings outside it (the timeline's) changed.
    void updateModified();
    void markSaved();  // after saving or opening: this state is the saved one
    bool uiModified_ = false;
    void updateTitle();
    bool maybeSave();  // false: the user cancelled
    void open();
    bool save();
    bool saveAs();

    std::unique_ptr<render::TileCache> cache_;
    std::unique_ptr<render::Evaluator> evaluator_;
    std::unique_ptr<graph::Graph> graph_;
    std::unique_ptr<scene::History> history_;  // after graph_: goes first
    bool gesture_ = false;                     // a mouse button is down: one undo step
    QAction* undoAction_ = nullptr;
    QAction* redoAction_ = nullptr;
    HistoryPanel* historyPanel_ = nullptr;
    MeasureRunner* measures_ = nullptr;
    bool measuringScheduled_ = false;
    bool renderingWrites_ = false;  // the panels' measurements wait: they would compete
    // Measures what open panels show as a dash, once the current event is done.
    void scheduleMeasuring();
    void stopMeasuring();
    NodeGraphScene* scene_ = nullptr;
    NodeGraphView* view_ = nullptr;
    PropertiesBin* properties_ = nullptr;
    ViewerPanel* viewer_ = nullptr;
    Timeline* timeline_ = nullptr;
    ScriptEditorPanel* scriptEditor_ = nullptr;
    CurveEditor* curveEditor_ = nullptr;
    QTabWidget* lowerTabs_ = nullptr;
    QMenu* recentScripts_ = nullptr;
    void updateRecentScripts();
    const void* scriptControl_ = nullptr;  // the running script's PythonRuntime::Control (PythonBridge::poll)
    struct PythonBridge;  // tc.app for scripts (python::App)
    std::unique_ptr<PythonBridge> python_;
    // One Python run as one undo step (`label`), responsive and cancellable (see scriptRunning).
    bool runPython(const QString& label, const std::function<bool(const void* control)>& body);
    std::string addScriptMenu(const std::string& path, const std::string& shortcut, std::function<bool()> run);
    bool removeScriptMenu(const std::string& path);
    QWidget* scriptBar_ = nullptr;
    QLabel* scriptBarLabel_ = nullptr;
    QPushButton* cancelScript_ = nullptr;
    std::atomic<bool> scriptCancel_{false};
    bool scriptRunning_ = false;
    std::map<std::string, QAction*> scriptMenus_;
    std::set<QMenu*> scriptMenuMenus_;  // menus made for script entries (removed when empty)
    QString file_;
    // Autosave: the file this window last wrote (removed when the scene is saved or dropped).
    QTimer* autosaveTimer_ = nullptr;
    int autosaveSeconds_ = 60;
    bool autosaveDirty_ = false;
    QString autosaveFile_;
    QString untitledId_;
    std::function<Recover(const QString&, const QString&)> recoverPrompt_;
    void removeAutosave();
    void updateCrashContext();
    scene::SceneUi currentUi() const;
    bool loadScene(const QString& source, const QString& file, bool quiet, bool recovered);
    std::shared_ptr<const color::Config> defaultConfig_ = color::Config::current();  // $OCIO or OCIO's default, at start
    QString ocioError_;
    void showOcioStatus();
    bool modified_ = false;
    bool loading_ = false;
};

}  // namespace tc::app
