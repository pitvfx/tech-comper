#pragma once

#include <functional>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tc/core/edit_epoch.h"
#include "tc/graph/node.h"

namespace tc::graph {

// Observes a Graph (a UI, a script binding). Called on the thread that changed the graph, after
// the change (nodeRemoved: before the node is destroyed, once its connections are gone).
class GraphListener {
public:
    virtual ~GraphListener() = default;
    // Before any change of the node: its settings or knobs (Node::aboutToChange), an input
    // (connect, or remove of a node it reads), its name, its position, or its removal. May come
    // several times for one edit. Undo records the node's state here.
    virtual void nodeAboutToChange(Node&) {}
    virtual void nodeAdded(Node&) {}
    virtual void nodeRemoved(Node&) {}
    virtual void nodeChanged(Node&) {}                // inputs, kind, errors: Node::notifyChanged
    virtual void connectionChanged(Node&, int) {}     // input `int` of the node
    virtual void nodeMoved(Node&) {}
    // The scene format (Graph::setFormat), before and after it changes.
    virtual void formatAboutToChange() {}
    virtual void formatChanged() {}
    // The scene's OCIO config setting (Graph::setOcio), before and after it changes.
    virtual void ocioAboutToChange() {}
    virtual void ocioChanged() {}
};

// Owns nodes and their layout. Connections are raw pointers between nodes owned by the same
// Graph. Qt-free, so it can be scripted and bound; edit it from one thread at a time, and not while
// a render runs: a background renderer installs an edit guard that stops it first.
class Graph {
public:
    Graph() = default;
    Graph(const Graph&) = delete;
    Graph& operator=(const Graph&) = delete;
    ~Graph();

    // Creates a node named after its type ("Read1", "Script2", ...).
    template <class T, class... Args>
    T& create(Args&&... args) {
        auto node = std::make_unique<T>(std::forward<Args>(args)...);
        T& ref = *node;
        adopt(std::move(node));
        return ref;
    }

    std::size_t size() const { return nodes_.size(); }
    // In creation order.
    std::vector<Node*> nodes() const;
    Node* find(std::string_view name) const;
    Node* findById(std::uint64_t id) const;
    // Gives a node another id (loading a scene, undo bringing a node back). False, and nothing
    // changes, for 0 or an id another node has.
    bool setId(Node& node, std::uint64_t id);
    bool contains(const Node& node) const;

    // False if the name is empty or taken.
    bool rename(Node& node, std::string name);
    // Disconnects every input that read it, then destroys it.
    void remove(Node& node);

    // Connects input `input` of `node` to `source` (null: disconnects). False, and nothing
    // changes, if the input doesn't exist, `source` isn't in this graph, or the connection would
    // make a cycle (source is downstream of node, or node itself).
    bool connect(Node& node, int input, const Node* source);
    // As connect, for connections that were there before (loading, undo): refuses only a cycle of
    // inputs. A loop through a measured value (one a script edit made) keeps its connections; the
    // knob that would close it reads its own value.
    bool restoreConnection(Node& node, int input, const Node* source);
    void disconnect(Node& node, int input) { connect(node, input, nullptr); }
    // True if `downstream` reads `upstream`, directly or through other nodes.
    static bool dependsOn(const Node& downstream, const Node& upstream);

    // Layout, for UIs and saved scenes: where the node sits (0, 0 until set).
    struct Position {
        double x = 0.0, y = 0.0;
    };
    Position position(const Node& node) const;
    void setPosition(Node& node, double x, double y);

    // Called before every change a render could see: adding a node, connect, remove, rename,
    // and every node's Node::aboutToChange() (its setters). A UI that renders in the background
    // stops (cancels and waits for) its render here, so nodes never change while one reads them.
    // Empty: none.
    void setEditGuard(std::function<void()> guard) { guard_ = std::move(guard); }
    void guardEdit() const {
        if (guard_) guard_();
        core::bumpEditEpoch();  // after the guard: the change comes once renders stopped
    }

    // The scene format (2026-12-15, as Nuke's root format): the image of generators (Script
    // nodes without a first input) that have no format of their own. Empty by default (such nodes
    // render nothing); scene files that have one and the app set it (the app: 1920x1080 when none). A change
    // goes through the edit guard (renders see it) and the listeners (undo records it).
    core::Box2i format() const { return format_; }
    void setFormat(core::Box2i format);
    // The scene's OCIO config (2026-12-15): a config file (a relative path is from the scene
    // file's folder) or an OCIO URI ("ocio://default"); empty: the default ($OCIO, else OCIO's
    // built-in config). Only stored here: the app and tc-render load it (scene::sceneConfig) and
    // make it color::Config::current(). Through the edit guard and the listeners, as setFormat.
    const std::string& ocio() const { return ocio_; }
    void setOcio(std::string ocio);

    void addListener(GraphListener* listener);
    void removeListener(GraphListener* listener);

private:
    void adopt(std::unique_ptr<Node> node);
    std::string uniqueName(std::string_view base) const;
    void aboutToChange(Node& node);  // listeners' nodeAboutToChange

    std::vector<std::unique_ptr<Node>> nodes_;
    std::unordered_map<const Node*, Position> positions_;
    std::vector<GraphListener*> listeners_;
    std::function<void()> guard_;
    core::Box2i format_;
    std::string ocio_;
    std::mt19937_64 ids_{std::random_device{}()};
};

}  // namespace tc::graph
