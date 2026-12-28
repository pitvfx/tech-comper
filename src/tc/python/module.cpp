// The tech_comper Python module: build graphs, edit scripts and knobs, load and save scenes,
// render pixels or Write nodes, undo, and choose the OCIO config. Python never runs per-pixel
// code: it drives the engine, which renders in C++ on its own threads (the GIL is released).
//
// Nodes are handles (graph, id): Python objects stay valid across renames, and using one whose
// node was removed raises ValueError instead of touching freed memory. A handle keeps its graph
// alive. Pixels come back as zero-copy 2D float32 arrays per channel (buffer protocol and
// DLPack: numpy.asarray, torch.from_dlpack, memoryview), rows in tech-comper's order: row 0 is
// the bottom (y up).
#include <algorithm>
#include <nanobind/nanobind.h>
#include <nanobind/ndarray.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/shared_ptr.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/variant.h>
#include <nanobind/stl/vector.h>

#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

#include "tc/color/color.h"
#include "tc/expr/compile.h"
#include "tc/graph/graph.h"
#include "tc/graph/measure.h"
#include "tc/graph/dependencies.h"
#include "tc/graph/knob.h"
#include "tc/graph/path_shapes.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#include "tc/render/tile_cache.h"
#include "tc/scene/macros.h"
#include "tc/scene/history.h"
#include "tc/scene/scene_file.h"
#include "tc/python/embed.h"
#if defined(TC_HAVE_IO)
#include "tc/io/channel_names.h"
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

namespace nb = nanobind;
using namespace nb::literals;
using namespace tc;

namespace {

using Box = std::tuple<int, int, int, int>;
Box toTuple(const core::Box2i& b) { return {b.x1, b.y1, b.x2, b.y2}; }
core::Box2i toBox(const Box& t) { return {std::get<0>(t), std::get<1>(t), std::get<2>(t), std::get<3>(t)}; }

class History;
struct GraphHandle;
using GraphPtr = std::shared_ptr<GraphHandle>;

// One Graph.on_event callable. cancel() deactivates it (the listener skips it from then on).
// Script.on_param subscriptions have a node and a param name: they see 'changed' events of
// that node only, and call fn(node, name) when the param's settings (value, keys, expression)
// differ from the snapshot taken at the last call (or at subscription).
struct EventSub {
    nb::callable fn;
    bool active = true;
    std::weak_ptr<GraphHandle> graph;  // to release the listener's hold when the last one is cancelled
    std::uint64_t node = 0;            // on_param only
    std::string param;                 // on_param only; empty for on_event
    std::string snapshot;              // on_param only: the param's JSON at the last check
};

struct EventSubscription {
    std::shared_ptr<EventSub> sub;
};

// The Python subscribers of a graph: one listener, which calls the active subscribers with the
// event's name and the node. Subscribers can be added or cancelled from a callback (the call
// works on a copy of the list). While one is active the listener holds the graph (self): a node
// handle needs the shared graph, which nanobind only shares while a call holds it. So a graph
// with active subscriptions lives until they are cancelled (cancel() is the way to let it go).
class PyEvents final : public graph::GraphListener {
public:
    GraphPtr self;
    std::vector<std::shared_ptr<EventSub>> subs;
    void emit(const char* event, graph::Node& node);
    void releaseIfIdle() {
        const bool any = std::any_of(subs.begin(), subs.end(), [](const auto& s) { return s->active; });
        if (!any) self.reset();
    }
    void nodeAboutToChange(graph::Node& n) override { emit("about_to_change", n); }
    void nodeAdded(graph::Node& n) override { emit("added", n); }
    void nodeRemoved(graph::Node& n) override { emit("removed", n); }
    void nodeChanged(graph::Node& n) override { emit("changed", n); }
    void connectionChanged(graph::Node& n, int) override { emit("connection", n); }
    void nodeMoved(graph::Node& n) override { emit("moved", n); }
};

// A Python Graph: the graph plus what the bindings track about it.
struct GraphHandle {
    std::unique_ptr<graph::Graph> owned;  // a Graph made in Python
    graph::Graph* external = nullptr;     // the app's open graph (tc.app.graph()): not owned
    std::atomic<int> rendering{0};        // renders running on it (from other Python threads)
    History* history = nullptr;           // the History bound to it, if any
    std::unique_ptr<PyEvents> events;     // made by the first on_event; listens to the graph
    GraphHandle() : owned(std::make_unique<graph::Graph>()) {
        // A render reads the nodes: edits wait for none to run (they raise instead).
        owned->setEditGuard([this] {
            if (rendering.load() > 0)
                throw std::runtime_error("the graph is being rendered (in another thread): edit it after the render");
        });
    }
    // The app's graph: it keeps its own edit guard (the viewer stops rendering before edits).
    explicit GraphHandle(graph::Graph& g) : external(&g) {}
    ~GraphHandle() {
        if (events) {
            if (owned) owned->removeListener(events.get());
            else if (external) external->removeListener(events.get());
        }
        if (owned) owned->setEditGuard({});
    }
    graph::Graph& graph() {
        if (owned) return *owned;
        if (!external) throw std::runtime_error("the app's graph is gone (its window was closed)");
        return *external;
    }
    void edited();  // after each Python edit: one undo step (outside History.step())
};

struct RenderScope {
    GraphHandle& g;
    explicit RenderScope(GraphHandle& graph) : g(graph) { ++g.rendering; }
    ~RenderScope() { --g.rendering; }
};

// Runs job(cancel) on a worker thread while this one (holding the GIL between waits) checks
// every 20 ms for Ctrl+C (PyErr_CheckSignals) and, inside the app, keeps it live and sees its
// Cancel (App::poll). Either cancels the render mid-frame (it stops at its next checkpoint) and
// raises KeyboardInterrupt (2026-11-29; before, renders ran to the end of the frame).
template <class F>
auto cancellable(F&& job) -> decltype(job(std::declval<const std::atomic<bool>&>())) {
    using R = decltype(job(std::declval<const std::atomic<bool>&>()));
    std::atomic<bool> cancel{false};
    std::future<R> result = std::async(std::launch::async, [&] { return job(cancel); });
    bool interrupted = false;
    for (;;) {
        std::future_status s;
        {
            nb::gil_scoped_release release;
            s = result.wait_for(std::chrono::milliseconds(20));
        }
        if (s == std::future_status::ready) break;
        if (interrupted) continue;
        if (PyErr_CheckSignals() != 0) {  // KeyboardInterrupt (or another handler's error) is set
            interrupted = true;
        } else if (python::App* a = python::app(); a && a->poll()) {
            PyErr_SetString(PyExc_KeyboardInterrupt, "cancelled");
            interrupted = true;
        }
        if (interrupted) cancel = true;
    }
    if (interrupted) {
        try {
            (void)result.get();
        } catch (const graph::RenderCancelled&) {
        } catch (...) {
        }
        throw nb::python_error();
    }
    try {
        return result.get();
    } catch (const graph::RenderCancelled&) {
        throw std::runtime_error("the render was cancelled");
    }
}

class History {
public:
    explicit History(GraphPtr g) : g_(std::move(g)), h_(g_->graph()) {
        if (g_->history) throw std::runtime_error("this graph has a History already");
        g_->history = this;
    }
    ~History() {
        if (g_->history == this) g_->history = nullptr;
    }
    scene::History& get() { return h_; }

private:
    GraphPtr g_;
    scene::History h_;
};

void GraphHandle::edited() {
    if (history && !history->get().restoring()) history->get().commit();
}

// A node: its graph and id.
struct NodeRef {
    GraphPtr g;
    std::uint64_t id = 0;
    graph::Node& node() const {
        graph::Node* n = g->graph().findById(id);
        if (!n) throw nb::value_error("this node was removed from its graph");
        return *n;
    }
    template <class T>
    T& as() const {
        return static_cast<T&>(node());
    }
};
struct ScriptRef : NodeRef {};
#if defined(TC_HAVE_IO)
struct ReadRef : NodeRef {};
struct WriteRef : NodeRef {};
#endif

nb::object wrap(const GraphPtr& g, graph::Node* n);

// One param's settings as the scene file writes them (value, keys, expression), as text.
std::string paramSnapshot(const graph::Graph& g, const graph::Node& n, const std::string& name) {
    return scene::nodeToJson(g, n)["params"][name].dump(0);
}

void PyEvents::emit(const char* event, graph::Node& node) {
    if (!self || subs.empty()) return;
    const auto copy = subs;  // a subscriber may subscribe or cancel
    nb::gil_scoped_acquire gil;  // edits may come from C++ too (the app, outside a script)
    for (const auto& s : copy) {
        if (!s->active) continue;
        try {
            if (!s->param.empty()) {
                if (std::string_view(event) != "changed" || s->node != node.id()) continue;
                std::string now = paramSnapshot(self->graph(), node, s->param);
                if (now == s->snapshot) continue;
                s->snapshot = std::move(now);
                s->fn(wrap(self, &node), s->param);
                continue;
            }
            s->fn(event, wrap(self, &node));
        } catch (nb::python_error& e) {
            e.discard_as_unraisable(s->param.empty() ? "tc.Graph.on_event callback" : "Script.on_param callback");
        }
    }
}

nb::object wrap(const GraphPtr& g, graph::Node* n) {
    if (!n) return nb::none();
    if (dynamic_cast<nodes::Script*>(n)) return nb::cast(ScriptRef{{g, n->id()}});
#if defined(TC_HAVE_IO)
    if (dynamic_cast<io::Read*>(n)) return nb::cast(ReadRef{{g, n->id()}});
    if (dynamic_cast<io::Write*>(n)) return nb::cast(WriteRef{{g, n->id()}});
#endif
    return nb::cast(NodeRef{g, n->id()});
}

graph::Interp interpFrom(const std::string& s) {
    if (s == "smooth") return graph::Interp::Smooth;
    if (s == "linear") return graph::Interp::Linear;
    if (s == "constant") return graph::Interp::Constant;
    throw nb::value_error(("unknown interpolation '" + s + "' (smooth, linear or constant)").c_str());
}
const char* interpName(graph::Interp i) {
    switch (i) {
    case graph::Interp::Constant: return "constant";
    case graph::Interp::Linear: return "linear";
    case graph::Interp::Smooth: return "smooth";
    }
    return "smooth";
}

// A number, or a sequence of numbers.
// A path's points from Python: a sequence of (x, y), (x, y, in_x, in_y, out_x, out_y) or those
// plus (width, feather); width defaults to 1, feather to 0.
std::vector<double> pathPoints(nb::handle seq) {
    std::vector<double> out;
    for (nb::handle pt : seq) {
        std::vector<double> v;
        for (nb::handle x : pt) v.push_back(nb::cast<double>(x));
        if (v.size() == 2) v.insert(v.end(), 4, 0.0);
        if (v.size() == 6) v.insert(v.end(), {1.0, 0.0});
        if (v.size() != 8)
            throw nb::value_error("a path point is (x, y), (x, y, in_x, in_y, out_x, out_y) or that plus (width, feather)");
        out.insert(out.end(), v.begin(), v.end());
    }
    return out;
}

// A path value from Python: a list of points; {'points': [...], 'closed': bool, 'shapes':
// [(count, closed), ...]}; or {'shapes': [{'points': [...], 'closed': bool}, ...]} (what the
// tc.path helpers make; a single shape dict works too).
struct PathValue {
    std::vector<double> points;
    std::optional<bool> closed;
    std::optional<std::vector<graph::PathShape>> shapes;
};
PathValue pathValue(nb::handle value) {
    PathValue out;
    if (!nb::isinstance<nb::dict>(value)) {
        out.points = pathPoints(value);
        return out;
    }
    nb::dict d = nb::borrow<nb::dict>(value);
    if (d.contains("closed")) out.closed = nb::cast<bool>(d["closed"]);
    if (d.contains("points")) out.points = pathPoints(d["points"]);
    if (d.contains("shapes")) {
        std::vector<graph::PathShape> shapes;
        bool dicts = false;
        for (nb::handle sh : d["shapes"]) {
            if (nb::isinstance<nb::dict>(sh)) {
                dicts = true;
                nb::dict sd = nb::borrow<nb::dict>(sh);
                const std::vector<double> pts = sd.contains("points") ? pathPoints(sd["points"]) : std::vector<double>{};
                out.points.insert(out.points.end(), pts.begin(), pts.end());
                shapes.push_back({int(pts.size() / graph::kPathComponents), sd.contains("closed") && nb::cast<bool>(sd["closed"])});
            } else {
                nb::sequence seq = nb::borrow<nb::sequence>(sh);
                if (nb::len(seq) != 2) throw nb::value_error("a path's shapes are (count, closed) pairs or {'points': [...], 'closed': bool}");
                shapes.push_back({nb::cast<int>(seq[0]), nb::cast<bool>(seq[1])});
            }
        }
        if (dicts && d.contains("points")) throw nb::value_error("give a path's points either in 'points' or in its shapes, not both");
        out.shapes = std::move(shapes);
        if (dicts) out.closed.reset();
    }
    return out;
}

std::vector<double> numbers(nb::handle v) {
    if (nb::isinstance<nb::float_>(v) || nb::isinstance<nb::int_>(v) || nb::isinstance<nb::bool_>(v)) return {nb::cast<double>(v)};
    std::vector<double> out;
    for (nb::handle h : v) out.push_back(nb::cast<double>(h));
    return out;
}
nb::object numbersOut(const std::vector<double>& v) {
    if (v.size() == 1) return nb::float_(v[0]);
    nb::list l;
    for (double d : v) l.append(d);
    return l;
}

// The input of `node` named `label` or numbered (an input array grows to reach "plates[3]").
int inputOf(graph::Node& node, const std::variant<int, std::string>& input) {
    if (const int* i = std::get_if<int>(&input)) {
        if (*i < 0 || *i >= node.inputCount())
            throw nb::index_error(("input " + std::to_string(*i) + " out of range (" + std::to_string(node.inputCount()) + " inputs)").c_str());
        return *i;
    }
    const std::string& label = std::get<std::string>(input);
    const int i = node.inputIndex(label);
    if (i < 0) {
        std::string names;
        for (int k = 0; k < node.inputCount(); ++k) names += (names.empty() ? "" : ", ") + node.inputLabel(k);
        throw nb::key_error(("'" + node.name() + "' has no input '" + label + "' (inputs: " + (names.empty() ? "none" : names) + ")").c_str());
    }
    return i;
}

GraphPtr loaded(const scene::LoadResult& r, const GraphPtr& g) {
    if (!r.ok) throw std::runtime_error(r.error);
    return g;
}

nb::dict uiDict(const scene::SceneUi& ui) {
    nb::dict d;
    d["frame"] = ui.frame;
    d["viewed"] = ui.viewed;
    d["range"] = std::make_pair(ui.first, ui.last);
    d["fps"] = ui.fps;
    d["loop"] = ui.loop;
    d["display"] = ui.display;
    d["view"] = ui.view;
    return d;
}

// A rendered image: planar float32 channels over `bounds`.
struct Image {
    std::shared_ptr<image::ImageBuffer> buffer;
    int channelIndex(const std::string& name) const {
        const int c = buffer->channels().indexOf(name);
        if (c < 0) {
            std::string names;
            for (const std::string& n : buffer->channels()) names += (names.empty() ? "" : ", ") + n;
            throw nb::key_error(("no channel '" + name + "' (channels: " + (names.empty() ? "none" : names) + ")").c_str());
        }
        return c;
    }
};

// array_api: an array object with the buffer protocol and DLPack (numpy.asarray, memoryview, torch.from_dlpack).
using Plane = nb::ndarray<nb::array_api, float, nb::ndim<2>, nb::c_contig>;

Plane plane(const Image& img, const std::string& name) {
    const int c = img.channelIndex(name);
    const core::Box2i& b = img.buffer->bounds();
    // The array keeps the image's buffer alive.
    auto* keep = new std::shared_ptr<image::ImageBuffer>(img.buffer);
    nb::capsule owner(keep, [](void* p) noexcept { delete static_cast<std::shared_ptr<image::ImageBuffer>*>(p); });
    float* data = b.empty() ? nullptr : img.buffer->row(c, b.y1);
    return Plane(data, {std::size_t(std::max(0, b.height())), std::size_t(std::max(0, b.width()))}, owner);
}

// Whether `name` is an output param of the script (`output int whites;`).
bool isOutput(const ScriptRef& r, const std::string& name) { return graph::findOutput(r.as<nodes::Script>(), name) != nullptr; }

struct Renderer {
    std::unique_ptr<render::TileCache> cache;
    std::unique_ptr<render::Evaluator> ev;
    Renderer(int threads, int cacheMb) {
        if (cacheMb < 16) throw nb::value_error("cache_mb must be >= 16");
        cache = std::make_unique<render::TileCache>(std::size_t(cacheMb) << 20);
        ev = std::make_unique<render::Evaluator>(*cache, render::EvaluatorOptions{threads});
    }
};

// The app's graphs, wrapped once each (so tc.app.graph() is always the same object).
std::map<graph::Graph*, std::weak_ptr<GraphHandle>>& appGraphs() {
    static std::map<graph::Graph*, std::weak_ptr<GraphHandle>> m;
    return m;
}
tc::python::App*& currentApp() {
    static tc::python::App* a = nullptr;
    return a;
}
tc::python::App& requireApp() {
    if (!currentApp()) throw std::runtime_error("not running inside the tech-comper app (tc.app is the app's open graph, viewer, ...)");
    return *currentApp();
}
GraphPtr appGraph() {
    graph::Graph& g = requireApp().graph();
    auto& m = appGraphs();
    if (auto it = m.find(&g); it != m.end())
        if (GraphPtr p = it->second.lock()) return p;
    auto p = std::make_shared<GraphHandle>(g);
    m[&g] = p;
    return p;
}

}  // namespace

namespace tc::python {
void setApp(App* app) { currentApp() = app; }
App* app() { return currentApp(); }
void forgetGraph(graph::Graph* graph) {
    auto& m = appGraphs();
    if (auto it = m.find(graph); it != m.end()) {
        if (GraphPtr p = it->second.lock()) {
            if (p->events) graph->removeListener(p->events.get());  // the window's graph is going
            p->external = nullptr;
        }
        m.erase(it);
    }
}
}  // namespace tc::python

NB_MODULE(tech_comper, m) {
    m.doc() = "tech-comper: node-based compositing driven by expression scripts (graphs, scripts, scenes, rendering, undo, OCIO)";
    m.attr("__version__") = "0.1.0";

    // --- Nodes ---
    nb::class_<NodeRef>(m, "Node", "A node of a Graph (a handle: valid while the node is in its graph)")
        .def_prop_ro("type", [](const NodeRef& r) { return std::string(r.node().typeName()); })
        .def_prop_ro("id", [](const NodeRef& r) { return r.node().id(); }, "Stable 64-bit id (kept through renames, saved in scenes)")
        .def_prop_ro("graph", [](const NodeRef& r) { return r.g; })
        .def_prop_rw(
            "name", [](const NodeRef& r) { return r.node().name(); },
            [](NodeRef& r, const std::string& name) {
                if (!r.g->graph().rename(r.node(), name)) throw nb::value_error(("the name '" + name + "' is empty or taken").c_str());
                r.g->edited();
            })
        .def_prop_rw(
            "position",
            [](const NodeRef& r) {
                const auto p = r.g->graph().position(r.node());
                return std::make_pair(p.x, p.y);
            },
            [](NodeRef& r, std::pair<double, double> p) {
                r.g->graph().setPosition(r.node(), p.first, p.second);
                r.g->edited();
            })
        .def_prop_ro("alive", [](const NodeRef& r) { return r.g->graph().findById(r.id) != nullptr; }, "False once the node was removed")
        .def_prop_ro(
            "inputs",
            [](const NodeRef& r) {
                std::vector<std::string> out;
                graph::Node& n = r.node();
                for (int i = 0; i < n.inputCount(); ++i) out.push_back(n.inputLabel(i).empty() ? std::to_string(i) : n.inputLabel(i));
                return out;
            },
            "Input names (an input array shows its elements and one free slot)")
        .def_prop_ro(
            "input_hints",
            [](const NodeRef& r) {
                std::vector<std::tuple<std::string, std::string>> out;
                graph::Node& n = r.node();
                for (int i = 0; i < n.inputCount(); ++i) out.emplace_back(n.inputTitle(i), n.inputTooltip(i));
                return out;
            },
            "Per input, (title, tooltip): a Script's `input plate \"Plate\" tooltip \"...\";`, else the name and ''")
        .def(
            "input",
            [](const NodeRef& r, const std::variant<int, std::string>& input) {
                graph::Node& n = r.node();
                return wrap(r.g, const_cast<graph::Node*>(n.input(inputOf(n, input))));
            },
            "input"_a, "The node connected to an input (by name or index), or None")
        .def_prop_ro("missing_inputs", [](const NodeRef& r) { return r.node().missingInputs(); },
                     "Required inputs that aren't connected (the node's image is empty while there are any)")
        .def("bounds", [](const NodeRef& r, double frame) { return toTuple(r.node().getRegionOfDefinition(graph::RenderContext{frame})); },
             "frame"_a = 1.0, "The pixels it produces at a frame: (x1, y1, x2, y2), y up")
        .def("format", [](const NodeRef& r, double frame) { return toTuple(r.node().getFormat(graph::RenderContext{frame})); }, "frame"_a = 1.0,
             "The display window at a frame")
        .def(
            "channels",
            [](const NodeRef& r, double frame) {
                std::vector<std::string> out;
                for (const std::string& c : r.node().getChannels(graph::RenderContext{frame})) out.push_back(c);
                return out;
            },
            "frame"_a = 1.0)
        .def("__eq__", [](const NodeRef& a, const NodeRef& b) { return a.g == b.g && a.id == b.id; })
        .def("__hash__", [](const NodeRef& r) { return nb::hash(nb::int_(r.id)); })
        .def("__repr__", [](const NodeRef& r) {
            graph::Node* n = r.g->graph().findById(r.id);
            return n ? "<" + std::string(n->typeName()) + " '" + n->name() + "'>" : std::string("<removed node>");
        });

    nb::class_<ScriptRef, NodeRef>(m, "Script", "A script node (gather or scatter)")
        .def_prop_rw(
            "script", [](const ScriptRef& r) { return r.as<nodes::Script>().source(); },
            [](ScriptRef& r, const std::string& s) {
                r.as<nodes::Script>().setSource(s);
                r.g->edited();
            },
            "The script; setting it compiles (see ok, diagnostics, check())")
        .def_prop_rw(
            "macro", [](const ScriptRef& r) { return r.as<nodes::Script>().macro(); },
            [](ScriptRef& r, const std::string& s) {
                r.as<nodes::Script>().setMacro(s);
                r.g->edited();
            },
            "The macro this node is (a name from tc.macros()), empty for a plain script; scenes load the macro's file when found")
        .def_prop_ro("ok", [](const ScriptRef& r) { return r.as<nodes::Script>().ok(); }, "The script compiled")
        .def_prop_ro("is_scatter", [](const ScriptRef& r) { return r.as<nodes::Script>().isScatter(); })
        .def_prop_ro(
            "diagnostics",
            [](const ScriptRef& r) {
                std::vector<std::tuple<std::string, int, int, std::string>> out;
                for (const auto& d : r.as<nodes::Script>().diagnostics())
                    out.emplace_back(d.severity == expr::Diagnostic::Severity::Error ? "error" : "warning", d.line, d.column, d.message);
                return out;
            },
            "(severity, line, column, message) of the last compile")
        .def(
            "check",
            [](const ScriptRef& r) {
                const auto& e = r.as<nodes::Script>();
                if (!e.ok()) throw std::runtime_error(expr::formatDiagnostics(e.source(), e.diagnostics()));
            },
            "Raises RuntimeError with the messages (line:col and the source line) if the script doesn't compile")
        .def_prop_ro(
            "params",
            [](const ScriptRef& r) {
                std::vector<std::string> out;
                for (const auto& k : r.as<nodes::Script>().knobs()) out.push_back(k->name());
                return out;
            },
            "The script's params (knobs), in declaration order")
        .def(
            "choices",
            [](const ScriptRef& r, const std::string& name) {
                const graph::Knob* k = r.as<nodes::Script>().knob(name);
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                return k->hints().choices;
            },
            "name"_a, "A choice param's options (its value is the index of one); [] for other params")
        .def(
            "on_param",
            [](const ScriptRef& r, const std::string& name, nb::callable fn) {
                graph::Node& n = r.node();
                if (!r.as<nodes::Script>().knob(name)) throw nb::key_error(("no param '" + name + "'").c_str());
                if (!r.g->events) {
                    r.g->events = std::make_unique<PyEvents>();
                    r.g->graph().addListener(r.g->events.get());
                }
                PyEvents& ev = *r.g->events;
                ev.self = r.g;
                std::erase_if(ev.subs, [](const auto& s) { return !s->active; });
                auto sub = std::make_shared<EventSub>();
                sub->fn = std::move(fn);
                sub->graph = r.g;
                sub->node = r.id;
                sub->param = name;
                sub->snapshot = paramSnapshot(r.g->graph(), n, name);
                ev.subs.push_back(sub);
                return EventSubscription{sub};
            },
            "name"_a, "fn"_a,
            "Calls fn(node, name) when this param's settings change: its value, keys or expression, from the UI, a script, "
            "undo or a load (compared with what it was at the last call). Read the new value with get(). Returns a "
            "Subscription; keep it or call cancel(). An exception in fn is printed, not raised into the edit.")
        .def(
            "get",
            [](const ScriptRef& r, const std::string& name, double frame) {
                const graph::Knob* k = r.as<nodes::Script>().knob(name);
                if (!k && isOutput(r, name))
                    throw nb::value_error(("'" + name + "' is an output: Renderer.measure(node, frame) gives its value").c_str());
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                if (k->kind() == graph::KnobKind::Text) return nb::object(nb::str(k->textValue().c_str()));  // a link's: the linked value
                std::vector<double> v(std::size_t(k->components()));
                k->values(frame, v);
                if (k->kind() == graph::KnobKind::Path) {
                    nb::list pts;
                    for (std::size_t p = 0; p + 7 < v.size(); p += 8)
                        pts.append(nb::make_tuple(v[p], v[p + 1], v[p + 2], v[p + 3], v[p + 4], v[p + 5], v[p + 6], v[p + 7]));
                    nb::dict d;
                    d["closed"] = k->closed();
                    d["points"] = pts;
                    nb::list shapes;
                    for (const graph::PathShape& sh : k->shapes()) shapes.append(nb::make_tuple(sh.points, sh.closed));
                    d["shapes"] = shapes;
                    return nb::object(d);
                }
                return numbersOut(v);
            },
            "name"_a, "frame"_a = 1.0,
            "A param's value at a frame: a float, a list for vectors, matrices, arrays, cameras, a colorspace's name (str; '' = the "
            "default), or for a path {'closed': bool (the first shape's), 'points': [(x, y, in_x, in_y, out_x, out_y, width, "
            "feather), ...], 'shapes': [(count, closed), ...]}")
        .def(
            "set",
            [](ScriptRef& r, const std::string& name, nb::handle value) {
                nodes::Script& e = r.as<nodes::Script>();
                const graph::Knob* k = e.knob(name);
                if (!k && isOutput(r, name)) throw nb::value_error(("'" + name + "' is an output: read-only, the script measures it").c_str());
                if (k && k->kind() == graph::KnobKind::Path) {
                    const PathValue pv = pathValue(value);
                    try {
                        e.setParamPath(name, pv.points, pv.closed, pv.shapes ? &*pv.shapes : nullptr);
                    } catch (const std::invalid_argument& ex) {
                        throw nb::value_error(ex.what());
                    }
                } else if (k && !k->hints().choices.empty() && nb::isinstance<nb::str>(value)) {  // a choice by its option
                    const std::string o = nb::cast<std::string>(value);
                    const auto& opts = k->hints().choices;
                    const auto it = std::find(opts.begin(), opts.end(), o);
                    if (it == opts.end()) throw nb::value_error(("'" + o + "' isn't one of the options of '" + name + "'").c_str());
                    e.setParam(name, std::vector<double>{static_cast<double>(it - opts.begin())});
                } else if (nb::isinstance<nb::str>(value)) {
                    e.setParamText(name, nb::cast<std::string>(value));
                } else {
                    e.setParam(name, numbers(value));
                }
                r.g->edited();
            },
            "name"_a, "value"_a,
            "Sets a param to a constant (removes its animation); a colorspace param takes a name (str), a choice its option's "
            "index or text; a path a list of points "
            "((x, y), (x, y, in_x, in_y, out_x, out_y) or that plus (width, feather)), {'points': [...], 'closed': bool, 'shapes': "
            "[(count, closed), ...]} or {'shapes': [{'points': [...], 'closed': bool}, ...]} (tc.path's shapes)")
        .def(
            "set_key",
            [](ScriptRef& r, const std::string& name, double frame, nb::handle value, const std::string& interp) {
                const graph::Knob* k = r.as<nodes::Script>().knob(name);
                const bool path = k && k->kind() == graph::KnobKind::Path;
                r.as<nodes::Script>().setParamKey(name, frame, path ? pathValue(value).points : numbers(value), interpFrom(interp));
                r.g->edited();
            },
            "name"_a, "frame"_a, "value"_a, "interp"_a = "smooth", "Keys a param at a frame (smooth, linear or constant)")
        .def(
            "keys",
            [](const ScriptRef& r, const std::string& name) {
                const graph::Knob* k = r.as<nodes::Script>().knob(name);
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                std::vector<std::vector<std::tuple<double, double, std::string>>> out(std::size_t(k->components()));
                for (int i = 0; i < k->components(); ++i)
                    for (const graph::Key& key : k->curve(i).keys()) out[std::size_t(i)].emplace_back(key.frame, key.value, interpName(key.interp));
                return out;
            },
            "name"_a, "Per component, its keys as (frame, value, interp); empty lists when not animated")
        .def(
            "set_expression",
            [](ScriptRef& r, const std::string& name, const std::string& text, std::optional<int> component) {
                const std::string err = r.as<nodes::Script>().setParamExpression(name, component.value_or(-1), text);
                if (!err.empty()) throw nb::value_error(err.c_str());
                r.g->edited();
            },
            "name"_a, "text"_a, "component"_a = nb::none(),
            "A knob expression on every component (or one): 'other.gain * 2 + frame * 0.1'; '' removes it. A colorspace or display "
            "param takes a link to another of its kind: 'grade.src'. Raises on errors (syntax, unknown names, cycles)")
        .def(
            "expressions",
            [](const ScriptRef& r, const std::string& name) {
                const graph::Knob* k = r.as<nodes::Script>().knob(name);
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                std::vector<std::string> out;
                if (k->kind() == graph::KnobKind::Text) out.push_back(k->textLink());  // a text param's link
                for (int i = 0; i < k->components(); ++i) out.push_back(k->expression(i));
                return out;
            },
            "name"_a, "Per component, its knob expression ('' = none); a colorspace or display param: [its link]")
        .def(
            "set_slopes",
            [](ScriptRef& r, const std::string& name, double frame, double in, std::optional<double> out, std::optional<int> component) {
                auto& e = r.as<nodes::Script>();
                graph::Knob* k = e.knob(name);
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                if (component && (*component < 0 || *component >= k->components())) throw nb::index_error("no such component");
                const int c0 = component ? *component : 0, c1 = component ? *component + 1 : k->components();
                for (int i = c0; i < c1; ++i)
                    if (!std::any_of(k->curve(i).keys().begin(), k->curve(i).keys().end(), [&](const graph::Key& key) { return key.frame == frame; }))
                        throw nb::value_error(("'" + name + "' has no key at frame " + std::to_string(frame)).c_str());
                e.aboutToChange();
                for (int i = c0; i < c1; ++i) k->setSlopes(frame, i, in, out ? *out : in, out.has_value());
                e.notifyChanged();
                r.g->edited();
            },
            "name"_a, "frame"_a, "slope_in"_a, "slope_out"_a = nb::none(), "component"_a = nb::none(),
            "Sets the tangent (value per frame) of the key at `frame` on every component (or one): tied, or broken when slope_out is given")
        .def(
            "auto_slopes",
            [](ScriptRef& r, const std::string& name, double frame, std::optional<int> component) {
                auto& e = r.as<nodes::Script>();
                graph::Knob* k = e.knob(name);
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                if (component && (*component < 0 || *component >= k->components())) throw nb::index_error("no such component");
                e.aboutToChange();
                for (int i = component ? *component : 0; i < (component ? *component + 1 : k->components()); ++i) k->setAutoSlopes(frame, i);
                e.notifyChanged();
                r.g->edited();
            },
            "name"_a, "frame"_a, "component"_a = nb::none(), "Back to automatic tangents at the key at `frame`")
        .def(
            "slopes",
            [](const ScriptRef& r, const std::string& name) {
                const graph::Knob* k = r.as<nodes::Script>().knob(name);
                if (!k) throw nb::key_error(("no param '" + name + "'").c_str());
                std::vector<std::vector<std::tuple<double, double, double, bool>>> out(std::size_t(k->components()));
                for (int i = 0; i < k->components(); ++i) {
                    const graph::Curve& c = k->curve(i);
                    for (std::size_t j = 0; j < c.keys().size(); ++j)
                        out[std::size_t(i)].emplace_back(c.keys()[j].frame, c.slopeIn(j), c.slopeOut(j), c.keys()[j].userSlope);
                }
                return out;
            },
            "name"_a, "Per component, its keys' tangents as (frame, slope_in, slope_out, set by the user)")
        .def_prop_rw(
            "format", [](const ScriptRef& r) { return toTuple(r.as<nodes::Script>().format()); },
            [](ScriptRef& r, const Box& b) {
                r.as<nodes::Script>().setFormat(toBox(b));
                r.g->edited();
            },
            "The image without a first input: (x1, y1, x2, y2); empty (0, 0, 0, 0): the graph's format")
        .def_prop_rw(
            "frame_window", [](const ScriptRef& r) { return r.as<nodes::Script>().frameWindow(); },
            [](ScriptRef& r, std::optional<std::pair<int, int>> w) {
                auto& e = r.as<nodes::Script>();
                if (w) e.setFrameWindow(w->first, w->second);
                else e.clearFrameWindow();
                r.g->edited();
            },
            "Frames relative to the current one that computed-frame reads may use, or None")
        .def_prop_rw(
            "disabled", [](const ScriptRef& r) { return r.as<nodes::Script>().disabled(); },
            [](ScriptRef& r, bool on) {
                r.as<nodes::Script>().setDisabled(on);
                r.g->edited();
            },
            "Disabled: the first input passes through unchanged (black rgba without one)")
        .def_prop_rw(
            "clamp_black", [](const ScriptRef& r) { return r.as<nodes::Script>().clampBlack(); },
            [](ScriptRef& r, bool on) {
                r.as<nodes::Script>().setClampBlack(on);
                r.g->edited();
            })
        .def_prop_rw(
            "clamp_white", [](const ScriptRef& r) { return r.as<nodes::Script>().clampWhite(); },
            [](ScriptRef& r, bool on) {
                r.as<nodes::Script>().setClampWhite(on);
                r.g->edited();
            })
        .def_prop_rw(
            "clamp_alpha", [](const ScriptRef& r) { return r.as<nodes::Script>().clampAlpha(); },
            [](ScriptRef& r, bool on) {
                r.as<nodes::Script>().setClampAlpha(on);
                r.g->edited();
            })
        .def_prop_rw(
            "mode",
            [](const ScriptRef& r) { return std::string(r.as<nodes::Script>().mode() == nodes::Script::Mode::Additive ? "additive" : "normalized"); },
            [](ScriptRef& r, const std::string& m) {
                if (m != "additive" && m != "normalized") throw nb::value_error("mode is 'normalized' or 'additive'");
                r.as<nodes::Script>().setMode(m == "additive" ? nodes::Script::Mode::Additive : nodes::Script::Mode::Normalized);
                r.g->edited();
            },
            "Scatter scripts: how writes resolve")
        .def_prop_rw(
            "depth_tolerance", [](const ScriptRef& r) { return r.as<nodes::Script>().depthTolerance(); },
            [](ScriptRef& r, double t) {
                r.as<nodes::Script>().setDepthTolerance(t);
                r.g->edited();
            });
    m.attr("Expression") = m.attr("Script");  // the node's old name, for scripts written before the rename

#if defined(TC_HAVE_IO)
    nb::class_<ReadRef, NodeRef>(m, "Read", "Reads image files (frame patterns: plate.####.exr)")
        .def_prop_rw(
            "path", [](const ReadRef& r) { return r.as<io::Read>().path(); },
            [](ReadRef& r, const std::string& p) {
                r.as<io::Read>().setPath(p);
                r.g->edited();
            })
        .def_prop_rw(
            "colorspace", [](const ReadRef& r) { return r.as<io::Read>().colorspace(); },
            [](ReadRef& r, const std::string& c) {
                r.as<io::Read>().setColorspace(c);
                r.g->edited();
            },
            "The files' colorspace; empty: automatic (float files the working space, 8/16-bit sRGB)")
        .def_prop_rw(
            "premultiplied", [](const ReadRef& r) { return r.as<io::Read>().premultiplied(); },
            [](ReadRef& r, bool on) {
                r.as<io::Read>().setPremultiplied(on);
                r.g->edited();
            },
            "rgb is premultiplied by alpha: divided by it before the colour conversion and multiplied back after")
        .def("resolved_colorspace", [](const ReadRef& r, double frame) { return r.as<io::Read>().resolvedColorspace(frame); }, "frame"_a = 1.0)
        .def("reload", [](ReadRef& r) { r.as<io::Read>().reload(); }, "Look at the files on disk again")
        .def(
            "file_info",
            [](const ReadRef& r, double frame) {
                const auto h = r.as<io::Read>().header(frame);
                nb::dict d;
                d["path"] = h->path;
                d["error"] = h->error;
                d["format"] = toTuple(h->format);
                d["data_window"] = toTuple(h->dataWindow);
                std::vector<std::string> ch;
                for (const std::string& c : h->channels) ch.push_back(c);
                d["channels"] = ch;
                d["float"] = h->floatData;
                nb::list parts;
                for (const auto& p : h->parts) {
                    nb::dict pd;
                    pd["name"] = p.name;
                    pd["data_window"] = toTuple(p.dataWindow);
                    std::vector<std::string> pc;
                    for (int c : p.channels) pc.push_back(h->channels[std::size_t(c)]);
                    pd["channels"] = pc;
                    parts.append(pd);
                }
                d["parts"] = parts;
                d["skipped_parts"] = h->skippedParts;
                return d;
            },
            "frame"_a = 1.0,
            "The file at a frame: path, error, format, data_window, channels, float, parts (name, data_window, "
            "channels per part read), skipped_parts (deep parts)");

    nb::class_<WriteRef, NodeRef>(m, "Write", "Writes its input to files")
        .def_prop_rw(
            "path", [](const WriteRef& r) { return r.as<io::Write>().path(); },
            [](WriteRef& r, const std::string& p) {
                r.as<io::Write>().setPath(p);
                r.g->edited();
            })
        .def_prop_rw(
            "frames", [](const WriteRef& r) { return std::make_pair(r.as<io::Write>().firstFrame(), r.as<io::Write>().lastFrame()); },
            [](WriteRef& r, std::pair<int, int> f) {
                r.as<io::Write>().setFrameRange(f.first, f.second);
                r.g->edited();
            })
        .def_prop_rw(
            "channels", [](const WriteRef& r) { return r.as<io::Write>().channels(); },
            [](WriteRef& r, std::vector<std::string> c) {
                r.as<io::Write>().setChannels(std::move(c));
                r.g->edited();
            },
            "Channels to write (empty: all)")
        .def_prop_rw(
            "half", [](const WriteRef& r) { return r.as<io::Write>().half(); },
            [](WriteRef& r, bool h) {
                r.as<io::Write>().setHalf(h);
                r.g->edited();
            })
        .def_prop_rw(
            "multipart", [](const WriteRef& r) { return r.as<io::Write>().multipart(); },
            [](WriteRef& r, bool m) {
                r.as<io::Write>().setMultipart(m);
                r.g->edited();
            },
            "One EXR part per layer (rgba, depth, ...) instead of one part with every channel")
        .def_prop_rw(
            "compression", [](const WriteRef& r) { return r.as<io::Write>().compression(); },
            [](WriteRef& r, const std::string& c) {
                r.as<io::Write>().setCompression(c);
                r.g->edited();
            })
        .def_prop_rw(
            "colorspace", [](const WriteRef& r) { return r.as<io::Write>().colorspace(); },
            [](WriteRef& r, const std::string& c) {
                r.as<io::Write>().setColorspace(c);
                r.g->edited();
            },
            "The colorspace to write; empty: automatic (as it is for EXR/TIFF, sRGB for 8/16-bit)")
        .def_prop_rw(
            "premultiplied", [](const WriteRef& r) { return r.as<io::Write>().premultiplied(); },
            [](WriteRef& r, bool on) {
                r.as<io::Write>().setPremultiplied(on);
                r.g->edited();
            },
            "rgb is premultiplied by alpha: divided by it before the colour conversion and multiplied back after");
#endif

    // --- Graphs and scenes ---
    nb::class_<EventSubscription>(m, "Subscription", "A Graph.on_event subscription")
        .def("cancel", [](EventSubscription& s) {
            if (!s.sub || !s.sub->active) return;
            s.sub->active = false;
            s.sub->fn = nb::callable();  // releases the callable (and whatever it refers to)
            if (GraphPtr g = s.sub->graph.lock(); g && g->events) g->events->releaseIfIdle();
        }, "Stops the calls; the last one cancelled also lets the graph go")
        .def_prop_ro("active", [](const EventSubscription& s) { return s.sub && s.sub->active; });

    nb::class_<GraphHandle>(m, "Graph", "Nodes and their connections")
        .def(nb::init<>())
        .def_prop_rw(
            "format", [](const GraphPtr& g) { return toTuple(g->graph().format()); },
            [](const GraphPtr& g, const Box& b) {
                g->graph().setFormat(toBox(b));
                g->edited();
            },
            "The scene format (x1, y1, x2, y2): the image of Script nodes without a first input and "
            "without a format of their own. Empty in a new Graph; scene files that have one set it")
        .def_prop_rw(
            "ocio", [](const GraphPtr& g) { return g->graph().ocio(); },
            [](const GraphPtr& g, const std::string& s) {
                g->graph().setOcio(s);
                g->edited();
            },
            "The scene's OCIO config setting: a config file (relative: from the scene file's folder) or an OCIO URI; "
            "'' for the default. Saved in scenes; only stored: tc.color.load / set_current switch the process's config")
        .def(
            "create",
            [](const GraphPtr& g, const std::string& type, std::optional<std::string> name) {
                graph::Node* n = scene::createNode(g->graph(), type);
                if (!n) {
                    std::string types;
                    for (const std::string& t : scene::nodeTypes()) types += (types.empty() ? "" : ", ") + t;
                    throw nb::value_error(("unknown node type '" + type + "' (types: " + types + ")").c_str());
                }
                if (name && !g->graph().rename(*n, *name)) {
                    g->graph().remove(*n);
                    throw nb::value_error(("the name '" + *name + "' is empty or taken").c_str());
                }
                g->edited();
                return wrap(g, n);
            },
            "type"_a, "name"_a = nb::none(), "A new node: 'Script', 'Read' or 'Write'")
        .def(
            "expression",
            [](const GraphPtr& g, const std::string& script, std::optional<std::string> name) {
                if (g->history) g->history->get().begin();  // one step, labelled "Create <name>"
                struct End {
                    GraphHandle& g;
                    ~End() {
                        if (g.history) g.history->get().end();
                    }
                } end{*g};
                graph::Node* n = scene::createNode(g->graph(), "Script");
                if (name && !g->graph().rename(*n, *name)) {
                    g->graph().remove(*n);
                    throw nb::value_error(("the name '" + *name + "' is empty or taken").c_str());
                }
                static_cast<nodes::Script*>(n)->setSource(script);
                return wrap(g, n);
            },
            "script"_a, "name"_a = nb::none(), "A new Script with a script (check .ok / .check())")
        .def_prop_ro("nodes",
                     [](const GraphPtr& g) {
                         nb::list l;
                         for (graph::Node* n : g->graph().nodes()) l.append(wrap(g, n));
                         return l;
                     })
        .def("__len__", [](const GraphPtr& g) { return g->graph().size(); })
        .def("find", [](const GraphPtr& g, const std::string& name) { return wrap(g, g->graph().find(name)); }, "name"_a, "A node by name, or None")
        .def("find_id", [](const GraphPtr& g, std::uint64_t id) { return wrap(g, g->graph().findById(id)); }, "id"_a, "A node by id, or None")
        .def(
            "on_event",
            [](const GraphPtr& g, nb::callable fn) {
                if (!g->events) {
                    g->events = std::make_unique<PyEvents>();
                    g->graph().addListener(g->events.get());
                }
                PyEvents& ev = *g->events;
                ev.self = g;
                // Cancelled subscribers are dropped here (not while one is being called).
                std::erase_if(ev.subs, [](const auto& s) { return !s->active; });
                auto sub = std::make_shared<EventSub>();
                sub->fn = std::move(fn);
                sub->graph = g;
                ev.subs.push_back(sub);
                return EventSubscription{sub};
            },
            "fn"_a,
            "Calls fn(event, node) for changes of the graph: 'about_to_change' (before a node's settings, inputs, name, position "
            "or removal change; may come several times per edit; don't edit the graph from it), 'added', 'removed' (the node is "
            "still there), 'changed' (settings, knobs, errors), 'connection' (an input changed) or 'moved'. Returns a Subscription; "
            "keep it or call cancel(). An exception in fn is printed, not raised into the edit.")
        .def(
            "remove",
            [](const GraphPtr& g, NodeRef& n) {
                if (n.g != g) throw nb::value_error("the node belongs to another graph");
                g->graph().remove(n.node());
                g->edited();
            },
            "node"_a, "Removes a node (disconnecting what reads it)")
        .def(
            "connect",
            [](const GraphPtr& g, NodeRef& node, const std::variant<int, std::string>& input, std::optional<NodeRef> source) {
                if (node.g != g || (source && source->g != g)) throw nb::value_error("the nodes belong to another graph");
                graph::Node& n = node.node();
                const int i = inputOf(n, input);
                if (!g->graph().connect(n, i, source ? &source->node() : nullptr)) throw nb::value_error("that connection would make a cycle");
                g->edited();
            },
            "node"_a, "input"_a, "source"_a.none(), "Connects an input (name or index) to source (None disconnects)")
        .def(
            "save",
            [](const GraphPtr& g, const std::string& path) {
                const std::string err = scene::saveFile(path, g->graph());
                if (!err.empty()) throw std::runtime_error(err);
            },
            "path"_a, "Saves a .tcs scene")
        .def("to_string", [](const GraphPtr& g) { return scene::save(g->graph()); }, "The scene as .tcs text");

    m.def(
        "macros", [] { return scene::MacroLibrary::instance().names(); },
        "The macros found in tc.macro_folders() (scripts saved as <name>.tcx)");
    m.def("macro_folders", [] { return scene::MacroLibrary::instance().folders(); },
          "Where macros are looked for, earlier folders first: ~/.tech-comper/macros, then TC_MACRO_PATH");
    m.def("reload_macros", [] { scene::MacroLibrary::instance().reload(); }, "Looks for macros in the folders again");
    m.def(
        "load_scene",
        [](const std::string& path) {
            auto g = std::make_shared<GraphHandle>();
            const auto r = scene::loadFile(path, g->graph());
            loaded(r, g);
            return std::make_tuple(g, uiDict(r.ui), r.warnings);
        },
        "path"_a, "Loads a .tcs scene: (graph, ui settings, warnings)");
    m.def(
        "scene_from_string",
        [](const std::string& text) {
            auto g = std::make_shared<GraphHandle>();
            const auto r = scene::load(text, g->graph());
            loaded(r, g);
            return std::make_tuple(g, uiDict(r.ui), r.warnings);
        },
        "text"_a, "Loads .tcs text: (graph, ui settings, warnings)");
    m.def("node_types", &scene::nodeTypes);

    // --- Images and rendering ---
    nb::class_<Image>(m, "Image", "Rendered pixels: img['rgba.red'] is a zero-copy float32 array (height, width), row 0 at the bottom")
        .def_prop_ro("bounds", [](const Image& i) { return toTuple(i.buffer->bounds()); })
        .def_prop_ro("width", [](const Image& i) { return i.buffer->bounds().width(); })
        .def_prop_ro("height", [](const Image& i) { return i.buffer->bounds().height(); })
        .def_prop_ro("channels",
                     [](const Image& i) {
                         std::vector<std::string> out;
                         for (const std::string& c : i.buffer->channels()) out.push_back(c);
                         return out;
                     })
        .def("__getitem__", &plane, "channel"_a)
        .def("__contains__", [](const Image& i, const std::string& c) { return i.buffer->channels().contains(c); })
        .def("__len__", [](const Image& i) { return i.buffer->channelCount(); })
        .def(
            "pixel",
            [](const Image& i, int x, int y) {
                if (!i.buffer->bounds().contains(x, y)) throw nb::index_error("the pixel is outside the image's bounds");
                nb::dict d;
                for (int c = 0; c < i.buffer->channelCount(); ++c) d[i.buffer->channels()[std::size_t(c)].c_str()] = i.buffer->at(c, x, y);
                return d;
            },
            "x"_a, "y"_a, "Every channel's value at (x, y), y up");

    nb::class_<Renderer>(m, "Renderer", "Renders nodes (threads: 0 = all CPUs; a tile cache of cache_mb)")
        .def(nb::init<int, int>(), "threads"_a = 0, "cache_mb"_a = 4096)
        .def_prop_ro("threads", [](const Renderer& r) { return r.ev->threads(); })
        .def(
            "render",
            [](Renderer& r, const NodeRef& node, double frame, std::optional<Box> region, std::optional<std::vector<std::string>> channels) {
                graph::Node& n = node.node();
                const graph::RenderContext ctx{frame};
                const core::Box2i roi = region ? toBox(*region) : n.getRegionOfDefinition(ctx);
                image::ChannelSet want;
                if (channels)
                    for (const std::string& c : *channels) want.insert(c);
                RenderScope scope(*node.g);
                return cancellable([&](const std::atomic<bool>& cancel) {
                    const graph::RenderContext c{frame, &cancel};
                    return Image{std::make_shared<image::ImageBuffer>(channels ? r.ev->readRegion(&n, c, roi, want) : r.ev->readRegion(&n, c, roi))};
                });
            },
            "node"_a, "frame"_a = 1.0, "region"_a = nb::none(), "channels"_a = nb::none(),
            "The node's pixels at a frame (its bounds, or region (x1, y1, x2, y2)); channels: a list of names to render only those "
            "(the ones the node has), else all")
        .def(
            "measure",
            [](Renderer& r, const NodeRef& node, double frame) {
                graph::Node& n = node.node();
                nb::dict out;
                const graph::Measurable* m = n.measurable();
                if (!m) return out;
                RenderScope scope(*node.g);
                const auto values = cancellable([&](const std::atomic<bool>& cancel) { return r.ev->measure(n, graph::RenderContext{frame, &cancel}); });
                for (const graph::NodeOutput& o : m->outputs()) {
                    nb::list v;
                    for (int i = 0; i < o.components; ++i) {
                        const double x = values->at(std::size_t(o.first + i));
                        if (o.integer) v.append(static_cast<long long>(x));
                        else v.append(x);
                    }
                    if (o.components == 1) out[o.name.c_str()] = v[0];
                    else out[o.name.c_str()] = nb::tuple(v);
                }
                return out;
            },
            "node"_a, "frame"_a = 1.0,
            "What the node's script measures over its whole image at a frame: {output name: an int, a float or a tuple}; {} for a "
            "node without outputs")
        .def(
            "sample",
            [](Renderer& r, const NodeRef& node, double frame, int x, int y, const std::string& channel) {
                graph::Node& n = node.node();
                RenderScope scope(*node.g);
                return cancellable([&](const std::atomic<bool>& cancel) { return r.ev->sample(n, graph::RenderContext{frame, &cancel}, x, y, channel); });
            },
            "node"_a, "frame"_a, "x"_a, "y"_a, "channel"_a = "rgba.red", "One pixel's value (0 outside the image)")
#if defined(TC_HAVE_IO)
        .def(
            "write",
            [](Renderer& r, const WriteRef& w, std::optional<std::pair<int, int>> frames) {
                const io::Write& node = w.as<io::Write>();
                const int first = frames ? frames->first : node.firstFrame(), last = frames ? frames->second : node.lastFrame();
                std::vector<std::string> written;
                RenderScope scope(*w.g);
                for (int f = first; f <= last; ++f) {
                    const std::string err = cancellable([&](const std::atomic<bool>& cancel) { return node.render(*r.ev, f, &cancel); });
                    if (!err.empty()) throw std::runtime_error("frame " + std::to_string(f) + ": " + err);
                    written.push_back(io::resolveFramePath(node.path(), f));
                }
                return written;
            },
            "write"_a, "frames"_a = nb::none(), "Renders a Write node's frames (or (first, last)); returns the files written")
        .def(
            "write_frame",
            [](Renderer& r, const NodeRef& node, double frame, const std::string& path, std::vector<std::string> channels, bool half,
               const std::string& compression, std::optional<std::string> colorspace, bool multipart) {
                graph::Node& n = node.node();
                io::WriteOptions o;
                o.format = n.getFormat(graph::RenderContext{frame});
                o.channels = std::move(channels);
                o.half = half;
                o.multipart = multipart;
                o.compression = compression;
                o.colorspace = colorspace ? *colorspace : io::autoWriteColorspace(path);
                RenderScope scope(*node.g);
                const std::string err = cancellable([&](const std::atomic<bool>& cancel) { return io::writeFrame(*r.ev, n, frame, path, o, &cancel); });
                if (!err.empty()) throw std::runtime_error(err);
                return io::resolveFramePath(path, frame);
            },
            "node"_a, "frame"_a, "path"_a, "channels"_a = std::vector<std::string>{}, "half"_a = false, "compression"_a = "zip",
            "colorspace"_a = nb::none(), "multipart"_a = false, "Renders any node at a frame into a file (path may hold ####); returns the file")
#endif
        ;

    // --- Undo ---
    struct Step {
        scene::History* h;
        std::string label;
    };
    nb::class_<Step>(m, "HistoryStep")
        .def("__enter__", [](Step& s) { s.h->begin(s.label); })
        .def("__exit__", [](Step& s, nb::args) { s.h->end(); });
    nb::class_<History>(m, "History", "Undo and redo for a Graph: each edit from Python is one step, or one per 'with history.step(...)'")
        .def(nb::init<GraphPtr>(), "graph"_a)
        .def("undo", [](History& h) { return h.get().undo(); })
        .def("redo", [](History& h) { return h.get().redo(); })
        .def_prop_ro("can_undo", [](History& h) { return h.get().canUndo(); })
        .def_prop_ro("can_redo", [](History& h) { return h.get().canRedo(); })
        .def_prop_ro("undo_label", [](History& h) { return h.get().undoLabel(); })
        .def_prop_ro("redo_label", [](History& h) { return h.get().redoLabel(); })
        .def_prop_ro("undo_count", [](History& h) { return h.get().undoCount(); })
        .def("clear", [](History& h) { h.get().clear(); })
        .def("step", [](History& h, const std::string& label) { return Step{&h.get(), label}; }, "label"_a = "", nb::keep_alive<0, 1>(),
             "A context manager: everything inside is one undo step");

    // --- Path shapes (graph/path_shapes.h): dicts Script.set / set_key take ---
    nb::module_ path = m.def_submodule(
        "path", "Shapes for path params: each a dict {'points': [(x, y, in_x, in_y, out_x, out_y, width, feather), ...], 'closed': "
                "bool}; shapes(a, b, ...) puts several in one param. Image coordinates (y up), counter-clockwise");
    auto shapeDict = [](const graph::ShapePoints& s) {
        nb::list pts;
        for (std::size_t p = 0; p + 7 < s.points.size(); p += 8)
            pts.append(nb::make_tuple(s.points[p], s.points[p + 1], s.points[p + 2], s.points[p + 3], s.points[p + 4], s.points[p + 5],
                                      s.points[p + 6], s.points[p + 7]));
        nb::dict d;
        d["points"] = pts;
        d["closed"] = s.closed;
        return d;
    };
    auto shapeFrom = [](nb::handle h) {
        graph::ShapePoints s;
        if (!nb::isinstance<nb::dict>(h)) {
            s.points = pathPoints(h);
            return s;
        }
        nb::dict d = nb::borrow<nb::dict>(h);
        if (d.contains("shapes")) throw nb::value_error("expected one shape ({'points': [...], 'closed': bool}), got several");
        if (d.contains("points")) s.points = pathPoints(d["points"]);
        s.closed = !d.contains("closed") || nb::cast<bool>(d["closed"]);
        return s;
    };
    path.def("rect", [shapeDict](double x, double y, double w, double h, double radius) { return shapeDict(graph::rectShape(x, y, w, h, radius)); },
             "x"_a, "y"_a, "width"_a, "height"_a, "radius"_a = 0.0, "A rectangle from its lower-left corner; radius rounds its corners");
    path.def(
        "ellipse",
        [shapeDict](double cx, double cy, double rx, std::optional<double> ry, double rotation) {
            return shapeDict(graph::ellipseShape(cx, cy, rx, ry ? *ry : rx, rotation));
        },
        "cx"_a, "cy"_a, "rx"_a, "ry"_a = nb::none(), "rotation"_a = 0.0, "An ellipse (four smooth points), rotated in degrees");
    path.def("circle", [shapeDict](double cx, double cy, double r) { return shapeDict(graph::ellipseShape(cx, cy, r, r)); }, "cx"_a, "cy"_a, "r"_a);
    path.def(
        "polygon",
        [shapeDict](nb::handle pts, bool closed) {
            std::vector<double> xy;
            for (nb::handle p : pts) {
                nb::sequence q = nb::borrow<nb::sequence>(p);
                if (nb::len(q) != 2) throw nb::value_error("polygon takes (x, y) pairs");
                xy.push_back(nb::cast<double>(q[0]));
                xy.push_back(nb::cast<double>(q[1]));
            }
            return shapeDict(graph::polygonShape(xy, closed));
        },
        "points"_a, "closed"_a = true, "Corner points through (x, y) pairs (closed=False: a polyline)");
    path.def(
        "star",
        [shapeDict](double cx, double cy, double outer, double inner, int tips, double rotation) {
            return shapeDict(graph::starShape(cx, cy, outer, inner, tips, rotation));
        },
        "cx"_a, "cy"_a, "outer"_a, "inner"_a, "points"_a = 5, "rotation"_a = 0.0, "A star, its first tip up, turned in degrees");
    path.def("reverse", [shapeDict, shapeFrom](nb::handle s) { return shapeDict(graph::reversedShape(shapeFrom(s))); }, "shape"_a,
             "The shape the other way round (inside another: a hole for nonzero fill)");
    path.def(
        "transform",
        [shapeDict, shapeFrom](nb::handle s, std::pair<double, double> translate, nb::handle scale, double rotate, std::pair<double, double> center) {
            double sx = 1, sy = 1;
            if (nb::isinstance<nb::float_>(scale) || nb::isinstance<nb::int_>(scale)) {
                sx = sy = nb::cast<double>(scale);
            } else {
                nb::sequence q = nb::borrow<nb::sequence>(scale);
                if (nb::len(q) != 2) throw nb::value_error("scale is a number or (sx, sy)");
                sx = nb::cast<double>(q[0]), sy = nb::cast<double>(q[1]);
            }
            return shapeDict(graph::transformedShape(shapeFrom(s), translate.first, translate.second, sx, sy, rotate, center.first, center.second));
        },
        "shape"_a, "translate"_a = std::make_pair(0.0, 0.0), "scale"_a = 1.0, "rotate"_a = 0.0, "center"_a = std::make_pair(0.0, 0.0),
        "Scaled and rotated (degrees) about center, then moved");
    path.def(
        "shapes",
        [](nb::args shapes) {
            nb::list l;
            for (nb::handle s : shapes) {
                if (nb::isinstance<nb::dict>(s) && nb::borrow<nb::dict>(s).contains("shapes")) {
                    for (nb::handle t : nb::borrow<nb::dict>(s)["shapes"]) l.append(t);
                } else {
                    l.append(s);
                }
            }
            nb::dict d;
            d["shapes"] = l;
            return d;
        },
        "Several shapes in one path param: {'shapes': [...]} (Script.set takes it)");
    path.def(
        "svg",
        [shapeDict](const std::string& d, std::optional<double> height) {
            std::string error;
            const auto shapes = graph::svgShapes(d, height ? *height : 0.0, error);
            if (!error.empty()) throw nb::value_error(error.c_str());
            nb::list l;
            for (const auto& s : shapes) l.append(shapeDict(s));
            nb::dict out;
            out["shapes"] = l;
            return out;
        },
        "d"_a, "height"_a = nb::none(),
        "SVG path data (M L H V C S Q T Z, no arcs) as shapes, one per subpath; height flips y (SVG is y-down): y -> height - y");

    // --- Colour (OCIO) ---
    nb::module_ color = m.def_submodule("color", "OCIO configs: the colorspaces Reads, Writes and viewers convert between");
    // Configs are immutable; nanobind holds them as non-const shared pointers.
    using ConfigPtr = std::shared_ptr<color::Config>;
    auto mut = [](std::shared_ptr<const color::Config> c) { return std::const_pointer_cast<color::Config>(std::move(c)); };
    nb::class_<color::Config>(color, "Config")
        .def_prop_ro("source", &color::Config::source)
        .def_prop_ro("id", &color::Config::id)
        .def_prop_ro("is_builtin", &color::Config::isBuiltin)
        .def_prop_ro("working_space", &color::Config::workingSpace)
        .def_prop_ro("colorspaces", &color::Config::colorSpaces)
        .def_prop_ro("displays", &color::Config::displays)
        .def("views", &color::Config::views, "display"_a)
        .def_prop_ro("default_display", &color::Config::defaultDisplay)
        .def("default_view", &color::Config::defaultView, "display"_a)
        .def("role", &color::Config::role, "name"_a)
        .def("auto_space", &color::Config::autoSpace, "float_data"_a);
    color.attr("ocio_available") = color::kOcioAvailable;
    color.def("current", [mut]() -> ConfigPtr { return mut(color::Config::current()); }, "The config in use ($OCIO, else OCIO's built-in, else sRGB)");
    color.def("builtin_srgb", [mut]() -> ConfigPtr { return mut(color::Config::builtinSrgb()); });
    color.def(
        "load",
        [mut](const std::string& path) -> ConfigPtr {
            std::string error;
            auto c = color::Config::load(path, error);
            if (!c) throw std::runtime_error(error);
            return mut(std::move(c));
        },
        "path"_a, "A config file or OCIO URI (ocio://default)");
    color.def("set_current", [](std::optional<ConfigPtr> c) { color::Config::setCurrent(c ? *c : nullptr); }, "config"_a.none(),
              "Use this config from now on (None: back to the default lookup)");

    // --- The app (inside tech-comper only) ---
    nb::module_ app = m.def_submodule("app", "The tech-comper app's open graph, selection, frame and viewer (scripts run inside the app)");
    app.def("available", [] { return currentApp() != nullptr; }, "Running inside the app");
    app.def("graph", &appGraph, "The open graph (the same Graph type; each script run is one undo step)");
    app.def(
        "selected",
        [] {
            GraphPtr g = appGraph();
            nb::list l;
            for (graph::Node* n : requireApp().selected()) l.append(wrap(g, n));
            return l;
        },
        "The nodes selected in the node graph");
    app.def("frame", [] { return requireApp().frame(); }, "The timeline's frame");
    app.def("set_frame", [](double f) { requireApp().setFrame(f); }, "frame"_a);
    app.def(
        "view", [](std::optional<NodeRef> n) { requireApp().view(n ? &n->node() : nullptr); }, "node"_a.none(),
        "Shows a node in the viewer (None: nothing)");
    app.def("open", [](const NodeRef& n) { requireApp().open(&n.node()); }, "node"_a, "Opens a node's properties panel");
    app.def("_write", [](const std::string& text, bool error) { requireApp().write(text, error); });
    app.def(
        "add_menu",
        [](const std::string& path, nb::callable fn, std::optional<std::string> shortcut) {
            // The callable lives as long as the menu entry; dropped with the GIL held.
            std::shared_ptr<PyObject> holder(fn.release().ptr(), [](PyObject* p) {
                nb::gil_scoped_acquire gil;
                Py_DECREF(p);
            });
            auto run = [holder]() -> bool {
                nb::gil_scoped_acquire gil;
                try {
                    nb::handle(holder.get())();
                    return true;
                } catch (nb::python_error& e) {
                    e.restore();
                    PyErr_Print();
                    return false;
                }
            };
            const std::string error = requireApp().addMenu(path, shortcut.value_or(""), std::move(run));
            if (!error.empty()) throw nb::value_error(error.c_str());
        },
        "path"_a, "fn"_a, "shortcut"_a = nb::none(),
        "Adds a menu entry ('Tools/My tool') that calls fn() (each call one undo step, cancellable), with an optional shortcut "
        "('Ctrl+Shift+T'); replaces an entry with the same path");
    app.def(
        "remove_menu", [](const std::string& path) { return requireApp().removeMenu(path); }, "path"_a,
        "Removes a menu entry a script added (False if there is none)");
}
