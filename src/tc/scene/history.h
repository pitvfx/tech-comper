#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "tc/core/json.h"
#include "tc/graph/graph.h"

// Undo and redo for a Graph, Qt-free (the app's Edit menu drives it; scripting can too).
//
// A step records, for every node it touched, the node's state before and after as scene JSON
// (scene::nodeToJson, inputs by source id), or that the node didn't exist. It listens to the
// graph: the first nodeAboutToChange (any setter, knob edit, connect, rename, move, removal) or
// nodeAdded of a node in a step records its "before"; closing the step records every "after".
// Undo restores the "before" states: nodes that didn't exist are removed, removed ones come back
// with their id, name, settings and connections, the rest get their settings (only what differs:
// a knob undo doesn't recompile the script), position, name and inputs back. Redo restores "after".
//
// Steps: begin()/end() around a gesture (a slider drag, a node drag; they nest). A change outside
// one opens an implicit step that commit() closes; setImplicitCloser tells a UI when one opened,
// so it can commit once per event-loop turn.
namespace tc::scene {

class History final : public graph::GraphListener {
public:
    static constexpr std::size_t kDefaultDepth = 200;

    explicit History(graph::Graph& graph, std::size_t depth = kDefaultDepth);
    ~History() override;
    History(const History&) = delete;
    History& operator=(const History&) = delete;

    // A step around several changes; nested calls join the outer step. `label` names it in menus
    // ("Undo Move"); empty: made from what changed ("Edit grade", "Delete Read1", "Move", ...).
    void begin(std::string label = {});
    void end();
    // Closes an implicit step (a no-op when none is open or inside begin/end).
    void commit();
    // Called when a change opens an implicit step.
    void setImplicitCloser(std::function<void()> closer) { closer_ = std::move(closer); }
    // Called after every undo, redo, recorded step and clear (a UI updates its menu).
    void setOnChanged(std::function<void()> onChanged) { onChanged_ = std::move(onChanged); }

    // Off: changes aren't recorded (loading a scene). Turning it off drops an open step.
    void setEnabled(bool on);
    bool enabled() const { return enabled_; }

    bool canUndo() const { return !undo_.empty(); }
    bool canRedo() const { return !redo_.empty(); }
    const std::string& undoLabel() const;
    const std::string& redoLabel() const;
    // False when there is nothing to undo / redo. An open step is committed first.
    bool undo();
    bool redo();
    void clear();
    // Every step's label: undoLabels() oldest first (the last is undone next), redoLabels() the
    // next redo first (a history list shows undoLabels() then redoLabels()).
    std::vector<std::string> undoLabels() const;
    std::vector<std::string> redoLabels() const;
    std::size_t undoCount() const { return undo_.size(); }
    std::size_t redoCount() const { return redo_.size(); }
    // The saved state (2026-11-30): markSaved() when the scene is saved (or opened); atSaved()
    // while undo and redo stand at that step again with no step open (a UI's "modified" mark).
    void markSaved();
    bool atSaved() const { return !stepOpen_ && savedValid_ && currentSerial() == savedSerial_; }
    // While undo/redo restores nodes (listeners can tell the restore's changes from edits).
    bool restoring() const { return restoring_; }

private:
    struct State {
        bool exists = false;
        core::Json json;  // nodeToJson(sourcesById), without "position"
        double x = 0.0, y = 0.0;
        std::string dump;  // json.dump(0), to compare states
    };
    struct Change {
        std::uint64_t id = 0;
        std::string type;
        State before, after;
    };
    struct Step {
        std::string label;
        std::vector<Change> changes;
        // The scene format (Graph::setFormat), when the step changed it.
        bool format = false;
        core::Box2i formatBefore, formatAfter;
        // The OCIO config setting (Graph::setOcio), when the step changed it.
        bool ocio = false;
        std::string ocioBefore, ocioAfter;
        std::uint64_t serial = 0;  // unique per recorded step (the saved state is "after this step")
    };
    std::uint64_t currentSerial() const { return undo_.empty() ? 0 : undo_.back().serial; }

    void nodeAboutToChange(graph::Node& node) override;
    void nodeAdded(graph::Node& node) override;
    void formatAboutToChange() override;
    void ocioAboutToChange() override;

    State capture(const graph::Node* node) const;
    Change* touched(std::uint64_t id);
    void open();
    void close();
    void restore(const Step& step, bool before);
    std::string autoLabel(const Step& step) const;
    void changed();

    graph::Graph& graph_;
    std::size_t depth_;
    std::deque<Step> undo_, redo_;
    Step current_;
    bool stepOpen_ = false;
    int depthOpen_ = 0;  // begin() nesting; 0 with stepOpen_: an implicit step
    bool enabled_ = true;
    bool restoring_ = false;
    std::uint64_t nextSerial_ = 1, savedSerial_ = 0;
    bool savedValid_ = true;  // the saved state is still reachable (cleared history: the empty one)
    std::function<void()> closer_, onChanged_;
};

}  // namespace tc::scene
