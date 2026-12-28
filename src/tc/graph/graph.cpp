#include "tc/graph/graph.h"

#include "tc/graph/dependencies.h"

#include <algorithm>
#include <unordered_set>
#include <vector>

namespace tc::graph {

Graph::~Graph() {
    core::bumpEditEpoch();  // its nodes' addresses may come back as other nodes
    // No guard here: whoever renders stops before the graph goes (its guard may be gone already).
    for (auto& n : nodes_) n->onChanged_ = nullptr, n->onAboutToChange_ = nullptr;
}

void Graph::adopt(std::unique_ptr<Node> node) {
    guardEdit();  // renders walk the node list (expressions look nodes up by name), and it may move
    Node& ref = *node;
    ref.name_ = uniqueName(ref.typeName());
    ref.graph_ = this;
    do ref.id_ = ids_();
    while (ref.id_ == 0 || findById(ref.id_));
    ref.onChanged_ = [this](Node& n) {
        for (GraphListener* l : listeners_) l->nodeChanged(n);
    };
    ref.onAboutToChange_ = [this, &ref] {
        guardEdit();
        aboutToChange(ref);
    };
    nodes_.push_back(std::move(node));
    core::bumpEditEpoch();  // expressions naming it resolve now
    for (GraphListener* l : listeners_) l->nodeAdded(ref);
}

std::string Graph::uniqueName(std::string_view base) const {
    for (int i = 1;; ++i) {
        std::string name = std::string(base) + std::to_string(i);
        if (!find(name)) return name;
    }
}

std::vector<Node*> Graph::nodes() const {
    std::vector<Node*> out;
    out.reserve(nodes_.size());
    for (const auto& n : nodes_) out.push_back(n.get());
    return out;
}

Node* Graph::find(std::string_view name) const {
    for (const auto& n : nodes_)
        if (n->name_ == name) return n.get();
    return nullptr;
}

Node* Graph::findById(std::uint64_t id) const {
    if (id == 0) return nullptr;
    for (const auto& n : nodes_)
        if (n->id_ == id) return n.get();
    return nullptr;
}

bool Graph::setId(Node& node, std::uint64_t id) {
    if (id == 0 || !contains(node)) return false;
    if (Node* other = findById(id)) return other == &node;
    node.id_ = id;
    return true;
}

void Graph::aboutToChange(Node& node) {
    for (GraphListener* l : listeners_) l->nodeAboutToChange(node);
}

bool Graph::contains(const Node& node) const {
    return std::any_of(nodes_.begin(), nodes_.end(), [&](const auto& n) { return n.get() == &node; });
}

bool Graph::rename(Node& node, std::string name) {
    if (name.empty() || !contains(node)) return false;
    if (Node* other = find(name); other && other != &node) return false;
    if (node.name_ == name) return true;
    // A render may look nodes up by name, and an expression naming a node that wasn't there may
    // find this one now.
    guardEdit();
    aboutToChange(node);
    const std::string old = node.name_;
    // Knob expressions that name it follow (an edit of those nodes: renders stop, undo records it).
    std::vector<Node*> readers;
    for (const auto& n : nodes_)
        if (n.get() != &node && n->referencesNode(old)) readers.push_back(n.get());
    for (Node* r : readers) aboutToChange(*r);
    node.name_ = std::move(name);
    core::bumpEditEpoch();  // expressions find other nodes by the names now
    for (Node* r : readers) r->renameReferences(old, node.name_);
    if (node.referencesNode(old)) node.renameReferences(old, node.name_);  // its own expressions naming itself
    for (GraphListener* l : listeners_) l->nodeChanged(node);
    for (Node* r : readers)
        for (GraphListener* l : listeners_) l->nodeChanged(*r);
    return true;
}

void Graph::remove(Node& node) {
    if (!contains(node)) return;
    guardEdit();
    aboutToChange(node);
    for (const auto& n : nodes_)
        for (int i = 0; i < n->inputCount(); ++i)
            if (n->input(i) == &node) {
                aboutToChange(*n);
                n->setInput(i, nullptr);
                for (GraphListener* l : listeners_) l->connectionChanged(*n, i);
            }
    for (GraphListener* l : listeners_) l->nodeRemoved(node);
    positions_.erase(&node);
    node.onChanged_ = nullptr;
    node.onAboutToChange_ = nullptr;
    node.graph_ = nullptr;
    nodes_.erase(std::find_if(nodes_.begin(), nodes_.end(), [&](const auto& n) { return n.get() == &node; }));
    core::bumpEditEpoch();  // a listener may have asked about it on the way
}

bool Graph::dependsOn(const Node& downstream, const Node& upstream) {
    return reaches({&downstream}, {&upstream});
}

namespace {

// `node` is `target` or has it upstream, following inputs only.
bool inputsReach(const Node& node, const Node& target) {
    std::vector<const Node*> todo{&node};
    std::unordered_set<const Node*> seen;
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n == &target) return true;
        if (!seen.insert(n).second) continue;
        for (int i = 0; i < n->inputCount(); ++i)
            if (const Node* in = n->input(i)) todo.push_back(in);
    }
    return false;
}

}  // namespace

bool Graph::connect(Node& node, int input, const Node* source) {
    if (source && dependsOn(*source, node)) return false;
    return restoreConnection(node, input, source);
}

bool Graph::restoreConnection(Node& node, int input, const Node* source) {
    if (input < 0 || input >= node.inputCount() || !contains(node)) return false;
    if (source && (!contains(*source) || inputsReach(*source, node))) return false;
    if (node.input(input) == source) return true;
    guardEdit();
    aboutToChange(node);
    node.setInput(input, source);
    for (GraphListener* l : listeners_) l->connectionChanged(node, input);
    return true;
}

Graph::Position Graph::position(const Node& node) const {
    const auto it = positions_.find(&node);
    return it == positions_.end() ? Position{} : it->second;
}

void Graph::setPosition(Node& node, double x, double y) {
    if (const auto it = positions_.find(&node); it != positions_.end() && it->second.x == x && it->second.y == y) return;
    aboutToChange(node);
    positions_[&node] = {x, y};
    for (GraphListener* l : listeners_) l->nodeMoved(node);
}

void Graph::setFormat(core::Box2i format) {
    if (format == format_) return;
    guardEdit();
    for (GraphListener* l : listeners_) l->formatAboutToChange();
    format_ = format;
    for (GraphListener* l : listeners_) l->formatChanged();
}

void Graph::setOcio(std::string ocio) {
    if (ocio == ocio_) return;
    guardEdit();
    for (GraphListener* l : listeners_) l->ocioAboutToChange();
    ocio_ = std::move(ocio);
    for (GraphListener* l : listeners_) l->ocioChanged();
}

void Graph::addListener(GraphListener* listener) {
    if (std::find(listeners_.begin(), listeners_.end(), listener) == listeners_.end()) listeners_.push_back(listener);
}

void Graph::removeListener(GraphListener* listener) {
    listeners_.erase(std::remove(listeners_.begin(), listeners_.end(), listener), listeners_.end());
}

}  // namespace tc::graph
