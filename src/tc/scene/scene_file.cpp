#include "tc/scene/scene_file.h"
#include "tc/scene/macros.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "tc/graph/knob.h"
#include "tc/nodes/script.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#include "tc/io/write.h"
#endif

namespace tc::scene {

namespace fs = std::filesystem;
using core::Json;

namespace {

constexpr int kVersion = 1;

const char* interpName(graph::Interp i) {
    switch (i) {
    case graph::Interp::Constant: return "constant";
    case graph::Interp::Linear: return "linear";
    case graph::Interp::Smooth: return "smooth";
    }
    return "smooth";
}

graph::Interp interpFrom(const std::string& s, bool& ok) {
    ok = true;
    if (s == "constant") return graph::Interp::Constant;
    if (s == "linear") return graph::Interp::Linear;
    if (s != "smooth") ok = false;
    return graph::Interp::Smooth;
}

Json box(const core::Box2i& b) { return Json(Json::Array{b.x1, b.y1, b.x2, b.y2}); }

// A path param saved before width and feather (6 numbers per point, no "pointSize"): the same
// with width 1 and feather 0 inserted per point, in the values, keys and expressions.
Json upgradePath(const Json& pj) {
    if (pj["pointSize"].isNumber() || !pj["value"].isArray() || pj["value"].asArray().size() % 6 != 0) return pj;
    Json out = Json::object();
    for (const auto& [key, val] : pj.asObject()) {
        if (key == "value" || key == "keys" || key == "expr") {
            const Json::Array& a = val.asArray();
            Json b = Json::array();
            for (std::size_t i = 0; i < a.size(); ++i) {
                b.push(a[i]);
                if (i % 6 == 5) {
                    b.push(key == "value" ? Json(1.0) : key == "keys" ? Json::array() : Json(std::string()));
                    b.push(key == "value" ? Json(0.0) : key == "keys" ? Json::array() : Json(std::string()));
                }
            }
            out.set(key, std::move(b));
        } else {
            out.set(key, val);
        }
    }
    out.set("pointSize", graph::kPathComponents);
    return out;
}

Json knobJson(const graph::Knob& k) {
    Json j = Json::object();
    if (k.kind() == graph::KnobKind::Text) {  // a colorspace param
        j.set("text", k.text());
        if (!k.textLink().empty()) {  // a link to another text param: "Node.param"
            Json e = Json::array();
            e.push(k.textLink());
            j.set("expr", std::move(e));
        }
        return j;
    }
    if (k.kind() == graph::KnobKind::Path) {  // a path: closed, a smooth flag per point; then its numbers as any knob's
        j.set("pointSize", graph::kPathComponents);
        j.set("closed", k.closed());  // the first shape's (the only one's)
        if (k.shapes().size() > 1) {  // several shapes: [points, closed] each
            Json shapes = Json::array();
            for (const graph::PathShape& sh : k.shapes()) {
                Json one = Json::array();
                one.push(sh.points);
                one.push(sh.closed);
                shapes.push(std::move(one));
            }
            j.set("shapes", std::move(shapes));
        }
        Json smooth = Json::array();
        for (int i = 0; i < k.pathPoints(); ++i) smooth.push(k.smooth(i));
        j.set("smooth", std::move(smooth));
    }
    Json value = Json::array();
    for (int i = 0; i < k.components(); ++i) value.push(k.animated(i) ? k.curve(i).keys().front().value : k.baseValue(0.0, i));
    // The constants: for animated components the stored constant isn't visible, so the first key's
    // value stands in (it is overwritten by the keys on load anyway).
    j.set("value", std::move(value));
    if (k.animated()) {
        Json keys = Json::array();
        for (int i = 0; i < k.components(); ++i) {
            Json list = Json::array();
            // [frame, value, interp], plus the user slope (tied) or slopes in and out (broken).
            for (const graph::Key& key : k.curve(i).keys()) {
                Json::Array a{key.frame, key.value, interpName(key.interp)};
                if (key.userSlope) {
                    a.push_back(key.slopeIn);
                    if (key.broken) a.push_back(key.slopeOut);
                }
                list.push(Json(std::move(a)));
            }
            keys.push(std::move(list));
        }
        j.set("keys", std::move(keys));
    }
    if (k.hasExpression()) {  // knob expressions, per component ("" = none)
        Json e = Json::array();
        for (int i = 0; i < k.components(); ++i) e.push(k.expression(i));
        j.set("expr", std::move(e));
    }
    return j;
}

}  // namespace

std::string idString(std::uint64_t id) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return buf;
}

std::uint64_t parseId(std::string_view text) {
    if (text.empty() || text.size() > 16) return 0;
    std::uint64_t v = 0;
    for (char c : text) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = v * 16 + std::uint64_t(d);
    }
    return v;
}

Json nodeToJson(const graph::Graph& graph, const graph::Node& node, bool sourcesById) {
    const graph::Node* n = &node;
    Json j = Json::object();
    j.set("type", std::string(n->typeName()));
    j.set("name", n->name());
    j.set("id", idString(n->id()));
    const auto p = graph.position(*n);
    j.set("position", Json(Json::Array{p.x, p.y}));
    if (const auto* e = dynamic_cast<const nodes::Script*>(n)) {
        if (!e->macro().empty()) j.set("macro", e->macro());
        if (e->disabled()) j.set("disabled", true);
        j.set("script", e->source());
        if (!e->format().empty()) j.set("format", box(e->format()));
        if (const auto w = e->frameWindow()) j.set("frameWindow", Json(Json::Array{w->first, w->second}));
        j.set("mode", e->mode() == nodes::Script::Mode::Additive ? "additive" : "normalized");
        j.set("depthTolerance", e->depthTolerance());
        j.set("clampBlack", e->clampBlack());
        j.set("clampWhite", e->clampWhite());
        j.set("clampAlpha", e->clampAlpha());
        Json params = Json::object();
        for (const auto& k : e->knobs()) params.set(k->name(), knobJson(*k));
        if (params.size()) j.set("params", std::move(params));
    }
#ifdef TC_HAVE_IO
    else if (const auto* r = dynamic_cast<const io::Read*>(n)) {
        j.set("path", r->path());
        if (!r->colorspace().empty()) j.set("colorspace", r->colorspace());
        if (r->premultiplied()) j.set("premultiplied", true);
    } else if (const auto* w = dynamic_cast<const io::Write*>(n)) {
        j.set("path", w->path());
        if (!w->colorspace().empty()) j.set("colorspace", w->colorspace());
        if (w->premultiplied()) j.set("premultiplied", true);
        j.set("frames", Json(Json::Array{w->firstFrame(), w->lastFrame()}));
        if (!w->channels().empty()) {
            Json ch = Json::array();
            for (const std::string& c : w->channels()) ch.push(c);
            j.set("channels", std::move(ch));
        }
        j.set("half", w->half());
        if (w->multipart()) j.set("multipart", true);
        j.set("compression", w->compression());
    }
#endif
    Json inputs = Json::array();
    for (int i = 0; i < n->inputCount(); ++i) {
        const graph::Node* src = n->input(i);
        if (!src) continue;
        Json c = Json::object();
        const std::string label = n->inputLabel(i);
        if (!label.empty()) c.set("input", label);
        else c.set("input", i);
        if (sourcesById) c.set("fromId", idString(src->id()));
        else c.set("from", src->name());
        inputs.push(std::move(c));
    }
    if (inputs.size()) j.set("inputs", std::move(inputs));
    return j;
}

void applySettings(graph::Node& node, const Json& j, std::vector<std::string>& warnings, const std::string& label) {
    graph::Node* n = &node;
    if (auto* e = dynamic_cast<nodes::Script*>(n)) {
        const Json& f = j["format"];
        const core::Box2i format = f.size() == 4 ? core::Box2i{int(f.asArray()[0].asNumber()), int(f.asArray()[1].asNumber()),
                                                               int(f.asArray()[2].asNumber()), int(f.asArray()[3].asNumber())}
                                                 : core::Box2i{};
        if (format != e->format()) e->setFormat(format);
        const Json& w = j["frameWindow"];
        if (w.size() == 2) {
            const int a = int(w.asArray()[0].asNumber()), b = int(w.asArray()[1].asNumber());
            if (e->frameWindow() != std::make_pair(std::min(a, b), std::max(a, b))) e->setFrameWindow(a, b);
        } else if (e->frameWindow()) {
            e->clearFrameWindow();
        }
        const auto mode = j["mode"].asString() == "additive" ? nodes::Script::Mode::Additive : nodes::Script::Mode::Normalized;
        if (mode != e->mode()) e->setMode(mode);
        if (j["depthTolerance"].isNumber() && j["depthTolerance"].asNumber() != e->depthTolerance()) {
            try {
                e->setDepthTolerance(j["depthTolerance"].asNumber());
            } catch (const std::exception&) {
                warnings.push_back(label + ": invalid depthTolerance, kept the default");
            }
        }
        // Missing (scenes before 2026-11-25): the defaults, black and white off, alpha on.
        if (j["clampBlack"].asBool(false) != e->clampBlack()) e->setClampBlack(j["clampBlack"].asBool(false));
        if (j["clampWhite"].asBool(false) != e->clampWhite()) e->setClampWhite(j["clampWhite"].asBool(false));
        if (j["clampAlpha"].asBool(true) != e->clampAlpha()) e->setClampAlpha(j["clampAlpha"].asBool(true));
        if (j["disabled"].asBool(false) != e->disabled()) e->setDisabled(j["disabled"].asBool(false));
        if (j["macro"].asString() != e->macro()) e->setMacro(j["macro"].asString());
        if (j["script"].asString() != e->source() || !e->program()) e->setSource(j["script"].asString());
        if (!e->ok()) warnings.push_back(label + ": the script doesn't compile (it renders black until fixed)");
        bool changed = false;
        for (const auto& [name, pj] : j["params"].asObject()) {
            graph::Knob* k = e->knob(name);
            if (!k) {
                warnings.push_back(label + ": param '" + name + "' isn't declared by the script, dropped");
                continue;
            }
            if (k->kind() == graph::KnobKind::Text || pj["text"].isString()) {
                if (k->kind() != graph::KnobKind::Text || !pj["text"].isString()) {
                    warnings.push_back(label + ": param '" + name + "' is " + (k->kind() == graph::KnobKind::Text ? "a colorspace in the script but numbers in the file"
                                                                                                                 : "numbers in the script but a colorspace in the file") + "; kept the default");
                    continue;
                }
                if (pj["text"].asString() != k->text()) {
                    if (!changed) e->aboutToChange();
                    changed = true;
                    k->setText(pj["text"].asString());
                }
                const Json::Array& link = pj["expr"].asArray();
                const std::string want = link.empty() ? std::string() : link[0].asString();
                if (want != k->textLink()) {
                    if (!changed) e->aboutToChange();
                    changed = true;
                    if (std::string error = k->setTextLink(want); !error.empty())
                        warnings.push_back(label + ": param '" + name + "': " + error + "; no link");
                }
                continue;
            }
            const Json upgraded = k->kind() == graph::KnobKind::Path ? upgradePath(pj) : Json();
            const Json& pjp = k->kind() == graph::KnobKind::Path ? upgraded : pj;
            const Json::Array& value = pjp["value"].asArray();
            if (k->kind() == graph::KnobKind::Path) {
                if (value.size() % graph::kPathComponents != 0) {
                    warnings.push_back(label + ": param '" + name + "' has " + std::to_string(value.size()) +
                                       " values, a path needs " + std::to_string(graph::kPathComponents) + " per point; kept the default");
                    continue;
                }
                if (knobJson(*k).dump(0) == pjp.dump(0)) continue;
                if (!changed) e->aboutToChange();
                changed = true;
                // As many points as the file has (their numbers, expressions and keys follow below).
                while (k->pathPoints() > 0) k->removePathPoint(k->pathPoints() - 1);
                const double zero[graph::kPathComponents] = {};
                for (std::size_t p = 0; p < value.size() / graph::kPathComponents; ++p) k->insertPathPoint(int(p), zero);
                k->setClosed(pjp["closed"].asBool(false));
                if (pjp["shapes"].isArray()) {
                    std::vector<graph::PathShape> shapes;
                    int total = 0;
                    for (const Json& one : pjp["shapes"].asArray()) {
                        const Json::Array& a = one.asArray();
                        const int n = a.size() > 0 ? static_cast<int>(a[0].asNumber(0.0)) : 0;
                        shapes.push_back({n, a.size() > 1 && a[1].asBool(false)});
                        total += n;
                    }
                    if (total == k->pathPoints()) k->setShapes(std::move(shapes));
                    else warnings.push_back(label + ": param '" + name + "': its shapes hold " + std::to_string(total) + " points, it has " +
                                            std::to_string(k->pathPoints()) + "; kept one shape");
                }
                const Json::Array& smooth = pjp["smooth"].asArray();
                for (int i = 0; i < k->pathPoints(); ++i) k->setSmooth(i, i < int(smooth.size()) ? smooth[std::size_t(i)].asBool(true) : true);
            }
            if (int(value.size()) != k->components()) {
                warnings.push_back(label + ": param '" + name + "' has " + std::to_string(value.size()) + " values, the script wants " +
                                   std::to_string(k->components()) + "; kept the default");
                continue;
            }
            if (knobJson(*k).dump(0) == pjp.dump(0)) continue;  // already so (undo of another knob)
            if (!changed) e->aboutToChange();
            changed = true;
            for (int i = 0; i < k->components(); ++i) k->setValue(i, value[std::size_t(i)].asNumber(k->baseValue(0.0, i)));
            {
                const Json::Array& ex = pjp["expr"].asArray();
                for (int i = 0; i < k->components(); ++i) {
                    const std::string t = i < int(ex.size()) ? ex[std::size_t(i)].asString() : std::string();
                    if (const std::string err = k->setExpression(i, t); !err.empty())
                        warnings.push_back(label + ": param '" + name + "': the expression '" + t + "': " + err);
                }
            }
            const Json::Array& keys = pjp["keys"].asArray();
            for (int i = 0; i < k->components() && i < int(keys.size()); ++i)
                for (const Json& key : keys[std::size_t(i)].asArray()) {
                    const Json::Array& kv = key.asArray();
                    if (kv.size() < 2) continue;
                    bool known = true;
                    const graph::Interp interp = kv.size() > 2 ? interpFrom(kv[2].asString(), known) : graph::Interp::Smooth;
                    if (!known) warnings.push_back(label + ": param '" + name + "': unknown interpolation '" + kv[2].asString() + "', smooth used");
                    graph::Key nk;
                    nk.frame = kv[0].asNumber();
                    nk.value = kv[1].asNumber();
                    nk.interp = interp;
                    if (kv.size() > 3 && kv[3].isNumber()) {  // user slopes: one (tied) or in and out (broken)
                        nk.userSlope = true;
                        nk.slopeIn = nk.slopeOut = kv[3].asNumber();
                        if (kv.size() > 4 && kv[4].isNumber()) {
                            nk.broken = true;
                            nk.slopeOut = kv[4].asNumber();
                        }
                    }
                    try {
                        k->setKey(i, nk);
                    } catch (const std::exception& e) {
                        warnings.push_back(label + ": param '" + name + "': " + e.what());
                    }
                }
        }
        if (changed) e->notifyChanged();
    }
#ifdef TC_HAVE_IO
    else if (auto* rd = dynamic_cast<io::Read*>(n)) {
        if (j["path"].asString() != rd->path()) rd->setPath(j["path"].asString());
        if (j["colorspace"].asString() != rd->colorspace()) rd->setColorspace(j["colorspace"].asString());
        const bool premult = j["premultiplied"].isBool() && j["premultiplied"].asBool();
        if (premult != rd->premultiplied()) rd->setPremultiplied(premult);
    } else if (auto* w = dynamic_cast<io::Write*>(n)) {
        if (j["path"].asString() != w->path()) w->setPath(j["path"].asString());
        const Json& f = j["frames"];
        if (f.size() == 2) {
            const int a = int(f.asArray()[0].asNumber()), b = int(f.asArray()[1].asNumber());
            if (a != w->firstFrame() || b != w->lastFrame()) {
                try {
                    w->setFrameRange(a, b);
                } catch (const std::exception&) {
                    warnings.push_back(label + ": invalid frame range, kept " + std::to_string(w->firstFrame()) + "-" + std::to_string(w->lastFrame()));
                }
            }
        }
        std::vector<std::string> channels;
        for (const Json& c : j["channels"].asArray()) channels.push_back(c.asString());
        if (channels != w->channels()) w->setChannels(std::move(channels));
        const bool half = j["half"].isBool() && j["half"].asBool();
        if (half != w->half()) w->setHalf(half);
        const bool multipart = j["multipart"].isBool() && j["multipart"].asBool();
        if (multipart != w->multipart()) w->setMultipart(multipart);
        if (j["compression"].isString() && j["compression"].asString() != w->compression()) w->setCompression(j["compression"].asString());
        if (j["colorspace"].asString() != w->colorspace()) w->setColorspace(j["colorspace"].asString());
        const bool premult = j["premultiplied"].isBool() && j["premultiplied"].asBool();
        if (premult != w->premultiplied()) w->setPremultiplied(premult);
    }
#endif
}

std::vector<std::string> nodeTypes() {
    std::vector<std::string> t{"Script"};
#ifdef TC_HAVE_IO
    t.push_back("Read");
    t.push_back("Write");
#endif
    return t;
}

graph::Node* createNode(graph::Graph& graph, std::string_view type) {
    if (type == "Script" || type == "Expression") return &graph.create<nodes::Script>();  // "Expression": scenes saved before the rename
#ifdef TC_HAVE_IO
    if (type == "Read") return &graph.create<io::Read>("");
    if (type == "Write") return &graph.create<io::Write>();
#endif
    return nullptr;
}

Json toJson(const graph::Graph& graph, const SceneUi& ui) {
    Json root = Json::object();
    root.set("tech-comper", kVersion);
    if (!graph.format().empty()) root.set("format", box(graph.format()));
    if (!graph.ocio().empty()) root.set("ocio", graph.ocio());
    Json u = Json::object();
    u.set("frame", ui.frame);
    if (!ui.viewed.empty()) u.set("viewed", ui.viewed);
    u.set("range", Json(Json::Array{ui.first, ui.last}));
    u.set("fps", ui.fps);
    u.set("loop", ui.loop);
    if (!ui.display.empty()) u.set("display", ui.display);
    if (!ui.view.empty()) u.set("view", ui.view);
    root.set("ui", std::move(u));
    Json list = Json::array();
    for (const graph::Node* n : graph.nodes()) list.push(nodeToJson(graph, *n));
    root.set("nodes", std::move(list));
    return root;
}

std::string save(const graph::Graph& graph, const SceneUi& ui) { return toJson(graph, ui).dump(2) + "\n"; }

std::string saveFile(const std::string& path, const graph::Graph& graph, const SceneUi& ui) {
    const fs::path dest(path);
    const fs::path tmp = dest.parent_path() / ("." + dest.filename().string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return "can't write " + path;
        out << save(graph, ui);
        if (!out) return "can't write " + path;
    }
    std::error_code ec;
    fs::rename(tmp, dest, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return "can't write " + path + ": " + ec.message();
    }
    return {};
}

namespace {

// load() and pasteNodes(): `paste` gives every node a new id and free names without warnings
// ("grade" -> "grade1" when taken), and moves the nodes so their top-left is at (atX, atY).
struct LoadOptions {
    bool paste = false;
    bool move = false;
    double atX = 0.0, atY = 0.0;
    std::vector<graph::Node*>* made = nullptr;
};

LoadResult loadImpl(std::string_view text, graph::Graph& graph, const LoadOptions& opt);

}  // namespace

LoadResult load(std::string_view text, graph::Graph& graph) { return loadImpl(text, graph, {}); }

std::string copyNodes(const graph::Graph& graph, const std::vector<const graph::Node*>& nodes) {
    std::vector<std::string> names;
    for (const graph::Node* n : nodes) names.push_back(n->name());
    auto inSet = [&](const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); };
    Json root = Json::object();
    root.set("tech-comper", kVersion);
    Json list = Json::array();
    // In the graph's order (sources usually first), whatever order the selection came in.
    for (const graph::Node* n : graph.nodes()) {
        if (std::find(nodes.begin(), nodes.end(), n) == nodes.end()) continue;
        Json j = nodeToJson(graph, *n);
        // Only connections inside the copied nodes.
        Json inputs = Json::array();
        for (const Json& c : j["inputs"].asArray())
            if (inSet(c["from"].asString())) inputs.push(c);
        j.set("inputs", std::move(inputs));
        list.push(std::move(j));
    }
    root.set("nodes", std::move(list));
    return root.dump(2) + "\n";
}

PasteResult pasteNodes(std::string_view text, graph::Graph& graph, std::optional<std::pair<double, double>> at) {
    PasteResult p;
    LoadOptions opt;
    opt.paste = true;
    opt.made = &p.nodes;
    if (at) {
        opt.move = true;
        opt.atX = at->first;
        opt.atY = at->second;
    }
    LoadResult r = loadImpl(text, graph, opt);
    p.ok = r.ok;
    p.error = std::move(r.error);
    p.warnings = std::move(r.warnings);
    return p;
}

namespace {

LoadResult loadImpl(std::string_view text, graph::Graph& graph, const LoadOptions& opt) {
    LoadResult r;
    std::string parseError;
    const Json root = Json::parse(text, parseError);
    if (!parseError.empty()) {
        r.error = "not a valid scene file: " + parseError;
        return r;
    }
    if (!root.isObject() || !root["tech-comper"].isNumber() || !root["nodes"].isArray()) {
        r.error = "not a tech-comper scene (no \"tech-comper\" version or \"nodes\" list)";
        return r;
    }
    if (root["tech-comper"].asNumber() > kVersion)
        r.warnings.push_back("written by a newer version (" + std::to_string(int(root["tech-comper"].asNumber())) + "); some settings may be lost");
    // The scene format (2026-12-15): set when the file has one. Older files have none and leave
    // the graph's as it is (their Script nodes saved formats of their own; the app gives a
    // graph without one 1920x1080). Pasting leaves the graph's alone.
    if (const Json& o = root["ocio"]; !opt.paste && o.isString()) graph.setOcio(o.asString());
    if (const Json& f = root["format"]; !opt.paste && f.size() == 4)
        graph.setFormat(core::Box2i{int(f.asArray()[0].asNumber()), int(f.asArray()[1].asNumber()), int(f.asArray()[2].asNumber()),
                                    int(f.asArray()[3].asNumber())});
    r.ui.frame = root["ui"]["frame"].asNumber(1.0);
    r.ui.viewed = root["ui"]["viewed"].asString();
    if (const Json& range = root["ui"]["range"]; range.size() == 2) {
        r.ui.first = int(range.asArray()[0].asNumber(1.0));
        r.ui.last = int(range.asArray()[1].asNumber(100.0));
    }
    r.ui.fps = root["ui"]["fps"].asNumber(24.0);
    if (!(r.ui.fps >= 1.0 && r.ui.fps <= 120.0)) r.ui.fps = 24.0;
    r.ui.loop = root["ui"]["loop"].asBool(true);
    r.ui.display = root["ui"]["display"].asString();
    r.ui.view = root["ui"]["view"].asString();

    // Pass 1: nodes and their settings. Pass 2: connections (every source exists by then).
    struct Made {
        graph::Node* node;
        const Json* json;
        std::string label;  // for messages
    };
    std::vector<Made> made;
    int index = 0;
    for (const Json& j : root["nodes"].asArray()) {
        ++index;
        const std::string type = j["type"].asString();
        const std::string label = "node " + std::to_string(index) + (j["name"].isString() ? " (" + j["name"].asString() + ")" : "");
        graph::Node* n = createNode(graph, type);
        if (!n) {
            r.warnings.push_back(label + ": unknown type '" + type + "', skipped");
            continue;
        }
        const Json& pos = j["position"];
        if (pos.size() == 2) graph.setPosition(*n, pos.asArray()[0].asNumber(), pos.asArray()[1].asNumber());
        if (const Json& id = j["id"]; id.isString() && !opt.paste) {
            const std::uint64_t want = parseId(id.asString());
            if (!want || !graph.setId(*n, want)) r.warnings.push_back(label + ": the id '" + id.asString() + "' is invalid or taken, a new one given");
        }
        if (j["macro"].isString() && !j["macro"].asString().empty() && (type == "Script" || type == "Expression")) {
            // A macro node: its file's code wins over the copy saved in the scene.
            const std::string name = j["macro"].asString();
            Json withFile = j;
            if (auto text = MacroLibrary::instance().find(name)) {
                withFile.set("script", *text);
            } else {
                std::string where;
                for (const std::string& f : MacroLibrary::instance().folders()) where += (where.empty() ? "" : ", ") + f;
                r.warnings.push_back(label + ": macro '" + name + "' wasn't found in " + (where.empty() ? "(no macro folders)" : where) +
                                     "; using the copy saved in the scene");
            }
            applySettings(*n, withFile, r.warnings, label);
        } else {
            applySettings(*n, j, r.warnings, label);
        }
        made.push_back({n, &j, label});
    }

    // Saved names: everything gets a temporary name first, so a saved name is never taken by
    // another loaded node's generated one.
    for (std::size_t k = 0; k < made.size(); ++k) graph.rename(*made[k].node, "\x01load" + std::to_string(k));
    for (std::size_t k = 0; k < made.size(); ++k) {
        const std::string want = (*made[k].json)["name"].asString();
        if (want.empty() || !graph.rename(*made[k].node, want)) {
            // Taken (a duplicate in the file, or the graph wasn't empty) or missing: a fresh name.
            // Pasting: the saved name without its trailing digits, numbered ("grade2" -> "grade3").
            std::string base = std::string(made[k].node->typeName());
            int first = 1;
            if (opt.paste && !want.empty()) {
                base = want;
                while (!base.empty() && std::isdigit(static_cast<unsigned char>(base.back()))) base.pop_back();
                const std::string digits = want.substr(base.size());
                if (base.empty()) base = made[k].node->typeName();
                else if (!digits.empty() && digits.size() < 9) first = std::stoi(digits) + 1;
            }
            for (int i = first;; ++i)
                if (graph.rename(*made[k].node, base + std::to_string(i))) break;
            if (!want.empty() && !opt.paste)
                r.warnings.push_back(made[k].label + ": the name '" + want + "' is taken, renamed " + made[k].node->name());
        }
    }
    if (opt.move && !made.empty()) {
        // The pasted group's top-left corner to (atX, atY), keeping the layout.
        double x0 = 1e300, y0 = 1e300;
        for (const Made& m : made) {
            const auto [x, y] = graph.position(*m.node);
            x0 = std::min(x0, x);
            y0 = std::min(y0, y);
        }
        for (const Made& m : made) {
            const auto [x, y] = graph.position(*m.node);
            graph.setPosition(*m.node, x - x0 + opt.atX, y - y0 + opt.atY);
        }
    }
    if (opt.made)
        for (const Made& m : made) opt.made->push_back(m.node);
    auto byName = [&](const std::string& name) -> graph::Node* {
        for (const Made& m : made)
            if ((*m.json)["name"].asString() == name) return m.node;
        return nullptr;
    };
    for (const Made& m : made) {
        for (const Json& c : (*m.json)["inputs"].asArray()) {
            const Json& in = c["input"];
            int input = -1;
            if (in.isString()) {
                input = m.node->inputIndex(in.asString());
            } else if (in.isNumber()) {
                input = int(in.asNumber());
            }
            graph::Node* src = byName(c["from"].asString());
            const std::string what = in.isString() ? "'" + in.asString() + "'" : std::to_string(input);
            if (input < 0 || input >= m.node->inputCount()) {
                r.warnings.push_back(m.label + ": no input " + what + ", its connection dropped");
                continue;
            }
            if (!src) {
                r.warnings.push_back(m.label + ": input " + what + " came from '" + c["from"].asString() + "', which isn't in the scene");
                continue;
            }
            if (!graph.restoreConnection(*m.node, input, src)) r.warnings.push_back(m.label + ": input " + what + " couldn't be connected (a cycle?)");
        }
    }
    r.ok = true;
    return r;
}

}  // namespace

std::string resolveOcio(const std::string& setting, const std::string& sceneFile) {
    if (setting.empty() || setting.rfind("ocio://", 0) == 0) return setting;
    const fs::path p(setting);
    // A path from the root ("/show/c.ocio", or "\\show" on Windows, where it isn't absolute without a
    // drive) is used as it is. Joined paths use forward slashes on every system (Windows takes them).
    if (p.is_absolute() || p.has_root_directory() || sceneFile.empty()) return setting;
    return (fs::path(sceneFile).parent_path() / p).lexically_normal().generic_string();
}

std::shared_ptr<const color::Config> sceneConfig(const graph::Graph& graph, const std::string& sceneFile, std::string& error) {
    error.clear();
    if (graph.ocio().empty()) return nullptr;
    const std::string path = resolveOcio(graph.ocio(), sceneFile);
    std::string why;
    auto config = color::Config::load(path, why);
    if (!config) error = "can't load the scene's OCIO config " + graph.ocio() + (path != graph.ocio() ? " (" + path + ")" : "") + ": " + why;
    return config;
}

LoadResult loadFile(const std::string& path, graph::Graph& graph) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        LoadResult r;
        r.error = "can't read " + path;
        return r;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return load(ss.str(), graph);
}

}  // namespace tc::scene
