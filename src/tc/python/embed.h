#pragma once

#include <functional>
#include <string>
#include <vector>

#include "tc/graph/graph.h"

// The app side of the tech_comper module, Qt-free: what `tc.app` offers when the module runs
// inside the tech-comper app (embedded Python). The app implements App and registers the module
// (PyInit_tech_comper) before starting Python.
namespace tc::python {

class App {
public:
    virtual ~App() = default;
    virtual graph::Graph& graph() = 0;                 // the open graph
    virtual std::vector<graph::Node*> selected() = 0;  // selected in the node graph
    virtual double frame() = 0;
    virtual void setFrame(double frame) = 0;
    virtual void view(graph::Node* node) = 0;  // show in the viewer (null: nothing)
    virtual void open(graph::Node* node) = 0;  // open its properties panel
    virtual void write(const std::string& text, bool error) = 0;  // sys.stdout / sys.stderr
    // A menu entry ("Tools/My tool": menus, then the entry) that calls `run` (the module's wrapper
    // of a Python callable: false when it raised, after printing the traceback), with an optional
    // shortcut ("Ctrl+Shift+T"). Replaces an entry with the same path. An error message, or empty.
    virtual std::string addMenu(const std::string& path, const std::string& shortcut, std::function<bool()> run) = 0;
    // False if no script added that entry.
    virtual bool removeMenu(const std::string& path) = 0;
    // Called about every 20 ms while a render from Python runs (with the GIL held): keeps the app
    // live (processes its events) and returns true once the user cancelled the script, which
    // cancels the render mid-frame.
    virtual bool poll() { return false; }
};

// The app scripts run in (null: none: tc.app functions then raise). Call with the GIL held or
// before Python starts.
void setApp(App* app);
App* app();
// `graph` is going away (its window closes): Python handles to it raise from now on.
void forgetGraph(graph::Graph* graph);

}  // namespace tc::python

struct _object;
// The module's init function (NB_MODULE), for PyImport_AppendInittab("tech_comper", ...).
// Same linkage as NB_MODULE's definition (PyMODINIT_FUNC): dllexport on Windows, or MSVC refuses it.
#ifdef _WIN32
extern "C" __declspec(dllexport) _object* PyInit_tech_comper();
#else
extern "C" _object* PyInit_tech_comper();
#endif
