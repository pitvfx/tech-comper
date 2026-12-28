#include "tc/scene/history.h"

#include <algorithm>
#include <map>

#include "tc/scene/scene_file.h"

namespace tc::scene {

using core::Json;

History::History(graph::Graph& graph, std::size_t depth) : graph_(graph), depth_(std::max<std::size_t>(depth, 1)) { graph_.addListener(this); }

History::~History() { graph_.removeListener(this); }

void History::changed() {
    if (onChanged_) onChanged_();
}

const std::string& History::undoLabel() const {
    static const std::string none;
    return undo_.empty() ? none : undo_.back().label;
}

const std::string& History::redoLabel() const {
    static const std::string none;
    return redo_.empty() ? none : redo_.back().label;
}

History::State History::capture(const graph::Node* node) const {
    State s;
    if (!node) return s;
    s.exists = true;
    s.json = nodeToJson(graph_, *node, true);
    const auto p = graph_.position(*node);
    s.x = p.x;
    s.y = p.y;
    // Without the position: a move compares equal in settings (labels "Move").
    Json::Object& o = s.json.asObject();
    o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "position"; }), o.end());
    s.dump = s.json.dump(0);
    return s;
}

History::Change* History::touched(std::uint64_t id) {
    for (Change& c : current_.changes)
        if (c.id == id) return &c;
    return nullptr;
}

void History::open() {
    if (stepOpen_) return;
    stepOpen_ = true;
    current_ = Step{};
    if (depthOpen_ == 0 && closer_) closer_();  // implicit: the UI commits it later
}

void History::nodeAboutToChange(graph::Node& node) {
    if (!enabled_ || restoring_) return;
    open();
    if (touched(node.id())) return;
    current_.changes.push_back({node.id(), std::string(node.typeName()), capture(&node), {}});
}

void History::nodeAdded(graph::Node& node) {
    if (!enabled_ || restoring_) return;
    open();
    if (touched(node.id())) return;
    current_.changes.push_back({node.id(), std::string(node.typeName()), State{}, {}});
}

void History::formatAboutToChange() {
    if (!enabled_ || restoring_) return;
    open();
    if (current_.format) return;
    current_.format = true;
    current_.formatBefore = graph_.format();
}

void History::ocioAboutToChange() {
    if (!enabled_ || restoring_) return;
    open();
    if (current_.ocio) return;
    current_.ocio = true;
    current_.ocioBefore = graph_.ocio();
}

void History::begin(std::string label) {
    if (!enabled_ || restoring_) return;
    if (depthOpen_++ == 0) {
        // An implicit step still open (changes earlier in this turn) is its own step.
        close();
        open();
        current_.label = std::move(label);
    }
}

void History::end() {
    if (depthOpen_ == 0) return;
    if (--depthOpen_ == 0) close();
}

void History::commit() {
    if (depthOpen_ == 0) close();
}

void History::close() {
    if (!stepOpen_) return;
    stepOpen_ = false;
    Step step = std::move(current_);
    current_ = Step{};
    for (Change& c : step.changes) c.after = capture(graph_.findById(c.id));
    step.formatAfter = graph_.format();
    if (step.format && step.formatBefore == step.formatAfter) step.format = false;
    step.ocioAfter = graph_.ocio();
    if (step.ocio && step.ocioBefore == step.ocioAfter) step.ocio = false;
    step.changes.erase(std::remove_if(step.changes.begin(), step.changes.end(),
                                      [](const Change& c) {
                                          return c.before.exists == c.after.exists && c.before.dump == c.after.dump && c.before.x == c.after.x &&
                                                 c.before.y == c.after.y;
                                      }),
                       step.changes.end());
    if (step.changes.empty() && !step.format && !step.ocio) return;
    if (step.label.empty()) step.label = autoLabel(step);
    step.serial = nextSerial_++;
    undo_.push_back(std::move(step));
    while (undo_.size() > depth_) undo_.pop_front();
    redo_.clear();
    changed();
}

std::string History::autoLabel(const Step& step) const {
    auto name = [](const Change& c) {
        const State& s = c.after.exists ? c.after : c.before;
        return s.json["name"].asString();
    };
    if (step.changes.empty()) return step.format ? "Scene format" : "OCIO config";
    const Change& first = step.changes.front();
    const bool one = step.changes.size() == 1;
    bool moves = true, creates = true, deletes = true, renames = one;
    for (const Change& c : step.changes) {
        moves = moves && c.before.exists && c.after.exists && c.before.dump == c.after.dump;
        creates = creates && !c.before.exists;
        deletes = deletes && !c.after.exists;
    }
    if (moves) return "Move";
    if (creates || std::any_of(step.changes.begin(), step.changes.end(), [](const Change& c) { return !c.before.exists && c.after.exists; })) {
        const auto made = std::count_if(step.changes.begin(), step.changes.end(), [](const Change& c) { return !c.before.exists && c.after.exists; });
        if (made == 1)
            for (const Change& c : step.changes)
                if (!c.before.exists && c.after.exists) return "Create " + name(c);
        return "Create " + std::to_string(made) + " nodes";
    }
    if (std::any_of(step.changes.begin(), step.changes.end(), [](const Change& c) { return c.before.exists && !c.after.exists; })) {
        const auto gone = std::count_if(step.changes.begin(), step.changes.end(), [](const Change& c) { return !c.after.exists; });
        if (gone == 1)
            for (const Change& c : step.changes)
                if (!c.after.exists) return "Delete " + name(c);
        return "Delete " + std::to_string(gone) + " nodes";
    }
    (void)deletes;
    if (renames && first.before.json["name"].asString() != first.after.json["name"].asString()) return "Rename " + name(first);
    // Only connections changed?
    auto withoutInputs = [](const State& s) {
        Json j = s.json;
        Json::Object& o = j.asObject();
        o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "inputs"; }), o.end());
        return j.dump(0);
    };
    if (std::all_of(step.changes.begin(), step.changes.end(), [&](const Change& c) { return withoutInputs(c.before) == withoutInputs(c.after); }))
        return one ? "Connect " + name(first) : "Connect";
    return one ? "Edit " + name(first) : "Edit " + std::to_string(step.changes.size()) + " nodes";
}

bool History::undo() {
    commit();
    if (undo_.empty() || depthOpen_ > 0) return false;
    Step step = std::move(undo_.back());
    undo_.pop_back();
    restore(step, true);
    redo_.push_back(std::move(step));
    changed();
    return true;
}

bool History::redo() {
    commit();
    if (redo_.empty() || depthOpen_ > 0) return false;
    Step step = std::move(redo_.back());
    redo_.pop_back();
    restore(step, false);
    undo_.push_back(std::move(step));
    changed();
    return true;
}

void History::markSaved() {
    savedSerial_ = currentSerial();
    savedValid_ = true;
}

void History::clear() {
    // The saved state stays the current one only if that was it (else nothing reaches it again).
    savedValid_ = atSaved();
    savedSerial_ = 0;
    undo_.clear();
    redo_.clear();
    stepOpen_ = false;
    depthOpen_ = 0;
    current_ = Step{};
    changed();
}

void History::setEnabled(bool on) {
    enabled_ = on;
    if (!on) {
        stepOpen_ = false;
        depthOpen_ = 0;
        current_ = Step{};
    }
}

void History::restore(const Step& step, bool before) {
    restoring_ = true;
    struct Restoring {
        bool& flag;
        ~Restoring() { flag = false; }
    } guard{restoring_};
    auto target = [&](const Change& c) -> const State& { return before ? c.before : c.after; };
    if (step.format) graph_.setFormat(before ? step.formatBefore : step.formatAfter);
    if (step.ocio) graph_.setOcio(before ? step.ocioBefore : step.ocioAfter);
    std::vector<std::string> warnings;  // a restore applies states that were valid: none expected

    // 1. Nodes that must go, then nodes that must come back (with their id).
    for (const Change& c : step.changes)
        if (!target(c).exists)
            if (graph::Node* n = graph_.findById(c.id)) graph_.remove(*n);
    std::map<std::uint64_t, graph::Node*> nodes;
    for (const Change& c : step.changes) {
        if (!target(c).exists) continue;
        graph::Node* n = graph_.findById(c.id);
        if (!n) {
            n = createNode(graph_, c.type);
            if (!n) continue;
            graph_.setId(*n, c.id);
        }
        nodes[c.id] = n;
    }
    // 2. Names: through temporary ones, so two nodes can swap names.
    for (auto& [id, n] : nodes) graph_.rename(*n, "\x01undo" + idString(id));
    for (const Change& c : step.changes) {
        if (!target(c).exists || !nodes.count(c.id)) continue;
        graph::Node& n = *nodes[c.id];
        const std::string want = target(c).json["name"].asString();
        if (!graph_.rename(n, want)) {
            const std::string base(n.typeName());
            for (int i = 1;; ++i)
                if (graph_.rename(n, base + std::to_string(i))) break;
        }
    }
    // 3. Settings and positions.
    for (const Change& c : step.changes) {
        if (!target(c).exists || !nodes.count(c.id)) continue;
        graph::Node& n = *nodes[c.id];
        applySettings(n, target(c).json, warnings, n.name());
        graph_.setPosition(n, target(c).x, target(c).y);
    }
    // 4. Connections: drop the ones the state doesn't have (from the last input, so an input array
    // shrinks in order), then make the ones it has.
    for (const Change& c : step.changes) {
        if (!target(c).exists || !nodes.count(c.id)) continue;
        graph::Node& n = *nodes[c.id];
        std::vector<std::pair<std::string, std::uint64_t>> want;  // input label (or index) -> source id
        for (const Json& in : target(c).json["inputs"].asArray())
            want.emplace_back(in["input"].isString() ? in["input"].asString() : std::to_string(int(in["input"].asNumber())),
                              parseId(in["fromId"].asString()));
        auto wanted = [&](int i) -> std::uint64_t {
            const std::string label = n.inputLabel(i).empty() ? std::to_string(i) : n.inputLabel(i);
            for (const auto& [l, id] : want)
                if (l == label) return id;
            return 0;
        };
        for (int i = n.inputCount() - 1; i >= 0; --i)  // an input array may shrink as it goes
            if (i < n.inputCount() && n.input(i) && n.input(i)->id() != wanted(i)) graph_.disconnect(n, i);
        for (const auto& [label, id] : want) {
            const graph::Node* src = graph_.findById(id);
            if (!src) continue;
            int i = -1;
            if (!label.empty() && std::all_of(label.begin(), label.end(), [](char ch) { return ch >= '0' && ch <= '9'; }) && n.inputLabel(0).empty())
                i = std::stoi(label);
            else
                i = n.inputIndex(label);
            if (i >= 0 && i < n.inputCount() && n.input(i) != src) graph_.restoreConnection(n, i, src);
        }
    }
}

std::vector<std::string> History::undoLabels() const {
    std::vector<std::string> out;
    for (const Step& s : undo_) out.push_back(s.label);
    return out;
}

std::vector<std::string> History::redoLabels() const {
    std::vector<std::string> out;
    for (auto it = redo_.rbegin(); it != redo_.rend(); ++it) out.push_back(it->label);
    return out;
}

}  // namespace tc::scene
