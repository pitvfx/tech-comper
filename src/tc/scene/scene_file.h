#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

#include "tc/color/color.h"
#include "tc/core/json.h"
#include "tc/graph/graph.h"

namespace tc::scene {

// What a UI wants back with the graph: the frame shown and the node in the viewer.
struct SceneUi {
    double frame = 1.0;
    std::string viewed;  // a node name, or empty
    // The timeline: frame range, playback speed, loop (missing in older files: these defaults).
    int first = 1, last = 100;
    double fps = 24.0;
    bool loop = true;
    // The viewer's OCIO display and view (empty: the config's defaults).
    std::string display, view;
};

// A scene file (.tcs) is JSON:
//   { "tech-comper": 1, "format": [0, 0, 1920, 1080] (the graph's scene format),
//     "ocio": "../config.ocio" (the graph's OCIO config setting, when set),
//     "ui": {"frame": 1001, "viewed": "comp", "range": [1001, 1100], "fps": 24, "loop": true},
//     "nodes": [ {"type": "Read", "name": "plate", "position": [0, 0], "path": "/shots/a.####.exr"},
//                {"type": "Expression", "name": "comp", "position": [0, 140],
//                 "script": "input plate;\n...", "format": [0, 0, 1920, 1080],
//                 "frameWindow": [-10, 10], "mode": "normalized", "depthTolerance": 0.02,
//                 "params": {"gain": {"value": [2], "keys": [[[1, 1, "linear"], [10, 3, "smooth"]]]}},
//                 "inputs": [{"input": "plate", "from": "plate"}]},
//                {"type": "Write", "name": "out", "path": "/out/comp.####.exr", "frames": [1001, 1100],
//                 "channels": ["rgba.red", "rgba.green"], "half": false, "compression": "zip",
//                 "inputs": [{"input": "in", "from": "comp"}]} ] }
// Params keep each component's constant ("value") and, for animated ones, its keys
// ([frame, value, interpolation]; an empty list = not animated). Inputs are matched by name (or
// by index for nodes without input names). Host-declared uniforms aren't saved (code sets them).
core::Json toJson(const graph::Graph& graph, const SceneUi& ui = {});
std::string save(const graph::Graph& graph, const SceneUi& ui = {});
// Writes atomically (a temporary file, then rename). Returns an error message, empty on success.
std::string saveFile(const std::string& path, const graph::Graph& graph, const SceneUi& ui = {});

struct LoadResult {
    bool ok = false;
    std::string error;                  // why nothing was loaded (bad JSON, not a scene)
    std::vector<std::string> warnings;  // what was skipped or changed ("node 3 (Foo): unknown type")
    SceneUi ui;
};

// Adds the scene's nodes to `graph` (meant to be empty: saved names are kept where they are
// free). Keeps going past problems it can report as warnings.
LoadResult load(std::string_view text, graph::Graph& graph);
LoadResult loadFile(const std::string& path, graph::Graph& graph);

// The scene's OCIO config (Graph::ocio, 2026-12-15). resolveOcio: an OCIO URI or an absolute path
// as it is, a relative path from the folder of `sceneFile` (the current directory without one),
// empty for empty. sceneConfig loads it: null for an empty setting (the default: the caller's own
// config), else the config, or null with `error` set ("can't load ../show.ocio: ...").
std::string resolveOcio(const std::string& setting, const std::string& sceneFile);
std::shared_ptr<const color::Config> sceneConfig(const graph::Graph& graph, const std::string& sceneFile, std::string& error);

// Copy and paste: copyNodes writes `nodes` as a scene (no "ui"; only the connections between
// them), the text the app puts on the clipboard. pasteNodes adds a scene's nodes to a graph that
// isn't empty: new ids, free names ("grade" -> "grade1", "blur2" -> "blur3" when taken, no
// warnings), and with `at` the nodes move together so their top-left is there. `nodes` are the
// pasted nodes in the text's order.
std::string copyNodes(const graph::Graph& graph, const std::vector<const graph::Node*>& nodes);
struct PasteResult {
    bool ok = false;
    std::string error;
    std::vector<std::string> warnings;
    std::vector<graph::Node*> nodes;
};
PasteResult pasteNodes(std::string_view text, graph::Graph& graph, std::optional<std::pair<double, double>> at = std::nullopt);

// One node as a scene file saves it: type, name, id (16 hex digits), position, settings, and
// its connected inputs ({"input": label or index, "from": source name}, or "fromId" with the
// source's id when sourcesById: undo snapshots).
core::Json nodeToJson(const graph::Graph& graph, const graph::Node& node, bool sourcesById = false);
// Sets the node's settings (not name, id, position or inputs) to those in `j`, a nodeToJson
// object, calling only the setters whose value differs (so applying an unchanged script doesn't
// recompile it). What can't be applied becomes a warning prefixed with `label`.
void applySettings(graph::Node& node, const core::Json& j, std::vector<std::string>& warnings, const std::string& label);
// Node ids as scene files write them: 16 lowercase hex digits. parseId gives 0 for anything else.
std::string idString(std::uint64_t id);
std::uint64_t parseId(std::string_view text);

// The node types a scene can create.
std::vector<std::string> nodeTypes();
// Creates a node of a known type (null for an unknown one).
graph::Node* createNode(graph::Graph& graph, std::string_view type);

}  // namespace tc::scene
