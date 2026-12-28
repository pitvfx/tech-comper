#include "tc/nodes/script.h"

#include "tc/graph/dependencies.h"
#include "tc/graph/graph.h"
#include "tc/graph/hash_memo.h"

#include "tc/render/parallel.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <thread>
#include <unordered_map>
#include <limits>
#include <cctype>
#include <cmath>
#include <map>
#include <stdexcept>

#include "tc/expr/camera.h"
#include "tc/expr/circle.h"
#include "tc/expr/fuse.h"
#include "tc/expr/host.h"

namespace tc::nodes {

namespace {

// A kernel cheap enough per pixel to fuse into its readers' strips (Node::fusable): about as
// cheap to compute again as its image is to read back from memory. No loops (blocks are in
// reverse post-order, so a branch to an earlier block is a back edge), no noise, colour or path
// calls, local arrays or writes, and a weighted operation count under a budget (a grade or the
// ACES fit is ~20-40).
bool cheapKernel(const expr::ir::Function& f) {
    using expr::BuiltinFn;
    using expr::ir::Op;
    int cost = 0;
    for (expr::ir::BlockId bi = 0; bi < f.blocks.size(); ++bi) {
        for (expr::ir::ValueId v : f.blocks[bi].insts) {
            const expr::ir::Inst& I = f[v];
            const int n = std::max(1, I.type.components());
            if ((I.op == Op::Br || I.op == Op::CondBr) && (I.target[0] <= bi || (I.op == Op::CondBr && I.target[1] <= bi))) return false;
            switch (I.op) {
            case Op::Const: case Op::Builtin: case Op::Uniform: case Op::Phi: case Op::Br: case Op::CondBr: case Op::Ret: break;
            case Op::Sample: cost += f.samples[static_cast<std::size_t>(I.imm)].filter == expr::Filter::None ? 2 : 24; break;
            case Op::Div: case Op::Mod: cost += 4 * n; break;
            case Op::MatVec: case Op::VecMat: cost += 9; break;
            case Op::MatMat: cost += 27; break;
            case Op::Splat: case Op::Load: case Op::Store: return false;
            case Op::Call:
                switch (static_cast<BuiltinFn>(I.imm)) {
                case BuiltinFn::Sin: case BuiltinFn::Cos: case BuiltinFn::Tan: case BuiltinFn::Exp: case BuiltinFn::Log:
                case BuiltinFn::Pow: case BuiltinFn::Atan2: case BuiltinFn::Sqrt: case BuiltinFn::Inverse: cost += 6 * n; break;
                case BuiltinFn::Random: case BuiltinFn::Noise: case BuiltinFn::Fbm: case BuiltinFn::ColorCall: return false;
                default:
                    if (I.imm >= static_cast<int>(BuiltinFn::PathDraw)) return false;
                    cost += n;
                }
                break;
            default: cost += n;
            }
        }
    }
    return cost <= 96;
}


bool isIdentifier(std::string_view s) {
    if (s.empty() || std::isdigit(static_cast<unsigned char>(s[0]))) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

bool reservedName(std::string_view s) {
    static constexpr std::string_view keywords[] = {"if", "else", "for", "while", "break", "continue", "return", "let", "true", "false", "param"};
    for (std::string_view k : keywords)
        if (s == k) return true;
    for (std::string_view k : expr::kBuiltinVarNames)
        if (s == k) return true;
    for (std::string_view k : expr::kBuiltinFnNames)
        if (s == k) return true;
    if (expr::parseTypeName(s)) return true;
    if (expr::parseFilter(s)) return true;
    if (s == "write") return true;
    return false;
}

std::size_t valueCount(const expr::UniformDecl& d) {
    return static_cast<std::size_t>(d.type.components()) * static_cast<std::size_t>(std::max(d.arrayLength, 1));
}

}  // namespace

namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();

// v = min(max(v, lo), hi), NaN kept (the comparisons are false for NaN).
void clampRow(float* row, int n, float lo, float hi) {
    for (int i = 0; i < n; ++i) {
        float v = row[i];
        v = v < lo ? lo : v;
        v = hi < v ? hi : v;
        row[i] = v;
    }
}

}  // namespace

std::pair<float, float> Script::clampRange(std::string_view channel) const {
    float lo = -kInf, hi = kInf;
    if (channel == "rgba.alpha") {
        if (clampAlpha_) lo = 0.0f, hi = 1.0f;
    } else if (channel == "rgba.red" || channel == "rgba.green" || channel == "rgba.blue") {
        if (clampBlack_) lo = 0.0f;
        if (clampWhite_) hi = 1.0f;
    }
    return {lo, hi};
}

int Script::kernelFrame(const graph::RenderContext& ctx) { return static_cast<int>(std::lround(ctx.frame)); }

Script::Script() : ViewNode(0) {}

std::vector<std::string> Script::inputNames() const {
    std::vector<std::string> out;
    for (const Slot& s : slots_) out.push_back(s.name);
    return out;
}

void Script::setInput(int i, const graph::Node* node) {
    aboutToChange();
    if (i < 0 || i >= inputCount())
        throw std::out_of_range("Script: no input " + std::to_string(i) + " (the script declares " +
                                std::to_string(inputCount()) + ")");
    slots_[static_cast<std::size_t>(i)].node = node;
    ViewNode::setInput(i, node);
    syncArrayLength();
}

namespace {
// "plates[3]" as an element of array `name` -> 3, else -1.
int elementOf(std::string_view label, std::string_view name) {
    if (label.size() < name.size() + 3 || label.substr(0, name.size()) != name || label[name.size()] != '[' || label.back() != ']')
        return -1;
    const std::string_view digits = label.substr(name.size() + 1, label.size() - name.size() - 2);
    if (digits.empty() || digits.size() > 5 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return -1;
    return std::stoi(std::string(digits));
}
}  // namespace

std::optional<std::pair<std::string, int>> Script::arrayElement(std::string_view label) const {
    if (!program_) return std::nullopt;
    for (const expr::Program::InputArray& a : program_->inputArrays)
        if (const int k = elementOf(label, a.name); k >= 0) return std::pair{a.name, k};
    return std::nullopt;
}

bool Script::resizeArrays(const std::map<std::string, int>& lengths) {
    aboutToChange();
    if (!program_ || program_->inputArrays.empty() || lengths == host_.inputArrayLengths) return false;
    host_.inputArrayLengths = lengths;
    fixedArrayLength_ = true;  // these lengths, even before an array's last element is connected
    recompile();               // keeps connections by name
    fixedArrayLength_ = false;
    return true;
}

// Each array's length: up to its last element connected.
void Script::syncArrayLength() {
    if (!program_ || program_->inputArrays.empty()) return;
    std::map<std::string, int> lengths;
    for (const expr::Program::InputArray& a : program_->inputArrays) lengths[a.name] = 0;
    for (const Slot& s : slots_)
        if (s.node)
            if (const auto e = arrayElement(s.name)) lengths[e->first] = std::max(lengths[e->first], e->second + 1);
    resizeArrays(lengths);
}

int Script::inputIndex(std::string_view label) {
    if (const int i = ViewNode::inputIndex(label); i >= 0) return i;
    const auto e = arrayElement(label);
    if (!e || e->second + 1 <= program_->inputArray(e->first)->length) return -1;
    std::map<std::string, int> lengths;
    for (const expr::Program::InputArray& a : program_->inputArrays) lengths[a.name] = a.length;
    lengths[e->first] = e->second + 1;  // plates[k] exists now (its connection decides whether it stays)
    resizeArrays(lengths);
    return ViewNode::inputIndex(label);
}

std::vector<std::string> Script::missingInputs() const {
    std::vector<std::string> out;
    if (!program_ || disabled_) return out;
    for (int i = 0; i < graphInputs() && i < inputCount(); ++i)
        if (!program_->inputOptional[static_cast<std::size_t>(i)] && !input(i)) out.push_back(inputLabel(i));
    for (const expr::Program::InputArray& a : program_->inputArrays)
        if (!a.optional && a.length == 0) out.push_back(a.name + "[]");
    return out;
}

bool Script::hasMissingInputs() const {
    if (!program_ || disabled_) return false;
    for (int i = 0; i < graphInputs() && i < inputCount(); ++i)
        if (!program_->inputOptional[static_cast<std::size_t>(i)] && !input(i)) return true;
    return std::any_of(program_->inputArrays.begin(), program_->inputArrays.end(),
                       [](const expr::Program::InputArray& a) { return !a.optional && a.length == 0; });
}

std::string Script::inputLabel(int i) const {
    return i >= 0 && static_cast<std::size_t>(i) < slots_.size() ? slots_[static_cast<std::size_t>(i)].name : std::string();
}

// An input's hint: its own, or its array's (an element's title gets its index: "Plates 2").
std::string Script::inputTitle(int i) const {
    const std::string name = inputLabel(i);
    if (!program_) return name;
    if (const auto* h = program_->inputHint(name); h && !h->label.empty()) return h->label;
    if (const auto e = arrayElement(name))
        if (const auto* h = program_->inputHint(e->first); h && !h->label.empty()) return h->label + " " + std::to_string(e->second);
    return name;
}

std::string Script::inputTooltip(int i) const {
    const std::string name = inputLabel(i);
    if (!program_) return {};
    if (const auto* h = program_->inputHint(name)) return h->tooltip;
    if (const auto e = arrayElement(name))
        if (const auto* h = program_->inputHint(e->first)) return h->tooltip;
    return {};
}

void Script::setInput(std::string_view name, const graph::Node* node) {
    aboutToChange();
    for (std::size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i].name == name) return setInput(static_cast<int>(i), node);
    if (node && arrayElement(name)) {  // plates[k] past the end: grow to it
        if (const int i = inputIndex(name); i >= 0) return setInput(i, node);
    }
    if (!program_) {  // no script yet: remembered until one declares the input
        pending_.emplace_back(std::string(name), node);
        return;
    }
    std::string have;
    for (const Slot& s : slots_) have += (have.empty() ? "" : ", ") + s.name;
    throw std::invalid_argument("Script: no input '" + std::string(name) + "'" +
                                (have.empty() ? std::string(" (the script declares none)") : " (inputs: " + have + ")"));
}

void Script::rebuildInputs() {
    // Connections follow the input's name: reordering keeps them, renaming drops them.
    std::vector<Slot> next;
    std::vector<std::string> names = program_->host.inputs;
    if (program_->feedback >= 0) names.erase(names.begin() + program_->feedback);  // the node itself: no slot
    // Each array's free slot, after the program's inputs: connecting it adds the next element.
    for (const expr::Program::InputArray& a : program_->inputArrays) names.push_back(a.name + "[" + std::to_string(a.length) + "]");
    for (const std::string& name : names) {
        Slot s{name, nullptr};
        for (const auto& [n, node] : pending_)
            if (n == name) s.node = node;
        for (const Slot& old : slots_)
            if (old.name == name) s.node = old.node;
        next.push_back(std::move(s));
    }
    slots_ = std::move(next);
    pending_.clear();
    setInputCount(static_cast<int>(slots_.size()));
    for (std::size_t i = 0; i < slots_.size(); ++i) ViewNode::setInput(static_cast<int>(i), slots_[i].node);
}

void Script::setDepthTolerance(double tolerance) {
    aboutToChange();
    if (!(tolerance >= 0.0) || !std::isfinite(tolerance))
        throw std::invalid_argument("Script: the depth tolerance must be a finite number >= 0");
    depthTolerance_ = tolerance;
}

void Script::setMacro(std::string name) {
    aboutToChange();
    if (name == macro_) return;
    macro_ = std::move(name);
    notifyChanged();
}

void Script::setClampBlack(bool on) {
    aboutToChange();
    if (on == clampBlack_) return;
    clampBlack_ = on;
    notifyChanged();
}

void Script::setClampWhite(bool on) {
    aboutToChange();
    if (on == clampWhite_) return;
    clampWhite_ = on;
    notifyChanged();
}

void Script::setDisabled(bool on) {
    aboutToChange();
    if (on == disabled_) return;
    disabled_ = on;
    notifyChanged();
}

std::optional<int> Script::isIdentity(const graph::RenderContext&) const {
    if (disabled_ && firstInput()) return 0;
    return std::nullopt;
}

void Script::setClampAlpha(bool on) {
    aboutToChange();
    if (on == clampAlpha_) return;
    clampAlpha_ = on;
    notifyChanged();
}

void Script::declareUniform(const std::string& name, expr::Type type, int arrayLength) {
    aboutToChange();
    if (!isIdentifier(name) || reservedName(name))
        throw std::invalid_argument("Kernel node: '" + name + "' can't be used as a uniform name");
    if (type.isVoid() || type.scalar == expr::Scalar::UntypedReal || arrayLength < 0)
        throw std::invalid_argument("Kernel node: invalid type for uniform '" + name + "'");
    const expr::UniformDecl decl{name, type, arrayLength};
    auto it = std::find_if(host_.uniforms.begin(), host_.uniforms.end(), [&](const auto& u) { return u.name == name; });
    if (it == host_.uniforms.end()) {
        host_.uniforms.push_back(decl);
        uniforms_.emplace_back(valueCount(decl), 0.0);
    } else {
        *it = decl;
        uniforms_[static_cast<std::size_t>(it - host_.uniforms.begin())].assign(valueCount(decl), 0.0);
    }
    if (!source_.empty()) recompile();
}

void Script::setUniform(std::string_view name, std::vector<double> values) {
    aboutToChange();
    auto it = std::find_if(host_.uniforms.begin(), host_.uniforms.end(), [&](const auto& u) { return u.name == name; });
    if (it == host_.uniforms.end())
        throw std::invalid_argument("Kernel node: no uniform '" + std::string(name) + "' is declared");
    if (values.size() != valueCount(*it))
        throw std::invalid_argument("Kernel node: uniform '" + std::string(name) + "' needs " +
                                    std::to_string(valueCount(*it)) + " values, got " + std::to_string(values.size()));
    uniforms_[static_cast<std::size_t>(it - host_.uniforms.begin())] = std::move(values);
}

const expr::Diagnostics& Script::setSource(std::string source) {
    aboutToChange();
    source_ = std::move(source);
    recompile();
    return diags_;
}

void Script::clearFrameWindow() {
    if (!windowSet_) return;
    aboutToChange();
    windowSet_ = false;
    if (!source_.empty()) recompile();
}

void Script::setFrameWindow(int first, int last) {
    aboutToChange();
    windowSet_ = true;
    windowFirst_ = std::min(first, last);
    windowLast_ = std::max(first, last);
    if (!source_.empty()) recompile();  // the frame-window warning depends on it
}

graph::Knob* Script::knob(std::string_view name) {
    for (auto& k : knobs_)
        if (k->name() == name) return k.get();
    return nullptr;
}

const graph::Knob* Script::knob(std::string_view name) const {
    return const_cast<Script*>(this)->knob(name);
}

bool Script::referencesNode(std::string_view node) const {
    for (const auto& k : knobs_) {
        const std::string& link = k->textLink();
        if (const auto dot = link.find('.'); dot != std::string::npos && std::string_view(link).substr(0, dot) == node) return true;
    }
    for (const auto& k : knobs_)
        for (int i = 0; i < k->components(); ++i)
            if (const graph::KnobExpr* e = k->parsedExpression(i))
                for (const auto& r : e->refs())
                    if (r.node == node) return true;
    return false;
}

void Script::renameReferences(std::string_view from, std::string_view to) {
    for (auto& k : knobs_) k->renameNode(std::string(from), std::string(to));
}

std::string Script::setParamExpression(std::string_view name, int component, const std::string& text) {
    graph::Knob* k = knob(name);
    if (!k) return "no param '" + std::string(name) + "'";
    if (k->kind() == graph::KnobKind::Text) return setTextLink(*k, text);
    if (component >= k->components()) return "'" + std::string(name) + "' has no component " + std::to_string(component);
    const int c0 = component < 0 ? 0 : component, c1 = component < 0 ? k->components() : component + 1;
    if (!text.empty() && text.find_first_not_of(" \t\n") != std::string::npos) {
        std::string error;
        const auto e = graph::KnobExpr::parse(text, error);
        if (!e) return error;
        const graph::Graph* g = graph();
        // A bare param (empty node name) is this node's.
        const auto nodeOf = [&](const graph::KnobExpr::Ref& r) -> const graph::Node* {
            return r.node.empty() ? this : (g ? g->find(r.node) : nullptr);
        };
        // Every reference resolves now.
        for (const auto& r : e->refs()) {
            const graph::Node* n = nodeOf(r);
            if (!n) return "no node '" + r.node + "'";
            const std::string where = r.node.empty() ? "this node " : "'" + r.node + "' ";
            const graph::Knob* rk = n->findKnob(r.knob);
            if (const graph::NodeOutput* o = rk ? nullptr : graph::findOutput(*n, r.knob)) {
                if (n == this) return "a param can't read its own node's output '" + r.knob + "'; read it in the script";
                if (r.component >= o->components) return "'" + r.node + "." + r.knob + "' has no component " + std::to_string(r.component);
                continue;
            }
            if (!rk && n != this && n->measurable()) return where + "has no param or output '" + r.knob + "'";
            if (!rk || rk->kind() == graph::KnobKind::Text) return where + "has no param '" + r.knob + "' with numbers";
            const std::string what = r.node.empty() ? "this node's '" + r.knob + "'" : "'" + r.node + "." + r.knob + "'";
            if (r.component >= rk->components()) return what + " has no component " + std::to_string(r.component);
        }
        // No cycle: nothing it reads needs this knob's components, through knobs or (outputs) images.
        bool measured = false;
        for (int c = c0; c < c1; ++c) {
            const graph::Dependency self{this, k, c};
            for (const auto& r : e->refs()) {
                const graph::Node* n = nodeOf(r);
                const graph::Knob* rk = n->findKnob(r.knob);
                const graph::Dependency read = rk ? graph::Dependency{n, rk, r.component >= 0 ? r.component : c} : graph::Dependency{n};
                measured = measured || !rk || graph::reachesOutput(*n, *rk, read.component);
                if (!graph::reaches(read, self)) continue;
                if (graph::reachesByKnobs(read, self)) return "this makes a cycle: '" + std::string(name) + "' would depend on itself";
                return "this makes a loop: '" + n->name() + "' needs '" + this->name() + "'";
            }
        }
        // Frames are chosen before anything renders, so by no measured value: this knob, or one
        // that follows it.
        const auto refuse = [](const graph::Knob& f) {
            return "'" + f.name() + "' chooses which frames are read, so it can't read a measured value";
        };
        const auto refuseAt = [](const graph::Knob& f) {
            return "'" + f.name() + "' reads another knob at a measured frame: which frames are read must be known before rendering";
        };
        for (const auto& r : e->refs())
            if (r.choosesFrame)
                if (const graph::Node* n = nodeOf(r); !n->findKnob(r.knob) || graph::reachesOutput(*n, *n->findKnob(r.knob), r.component)) return refuseAt(*k);
        if (measured && knobChoosesFrames(*k)) return refuse(*k);
        if (measured && g)
            for (const graph::Node* n : g->nodes())
                for (int i = 0; i < n->knobCount(); ++i) {
                    const graph::Knob& f = *n->knobAt(i);
                    if (!f.hasExpression()) continue;
                    const bool chooses = n->knobChoosesFrames(f);
                    for (int fc = 0; fc < f.components(); ++fc)
                        for (int c = c0; c < c1; ++c) {
                            if (chooses && graph::reachesByKnobs({n, &f, fc}, {this, k, c})) return refuse(f);
                            const graph::KnobExpr* x = f.parsedExpression(fc);
                            for (std::size_t r = 0; x && r < x->refs().size(); ++r) {
                                const auto& ref = x->refs()[r];
                                if (!ref.choosesFrame) continue;
                                const graph::Node* rn = ref.node.empty() ? n : g->find(ref.node);
                                const graph::Knob* rk = rn ? rn->findKnob(ref.knob) : nullptr;
                                if (rk && graph::reachesByKnobs({rn, rk, ref.component}, {this, k, c})) return refuseAt(f);
                            }
                        }
                }
    }
    aboutToChange();
    for (int c = c0; c < c1; ++c) k->setExpression(c, text);
    notifyChanged();
    return {};
}

// A text param (colorspace, display) links to another of the same kind: `Node.param` or `param`.
std::string Script::setTextLink(graph::Knob& k, const std::string& text) {
    graph::Knob probe(k.name(), graph::KnobKind::Text, {});
    if (std::string error = probe.setTextLink(text); !error.empty()) return error;
    if (!probe.textLink().empty()) {
        const std::string& link = probe.textLink();
        const auto dot = link.find('.');
        const std::string node = dot == std::string::npos ? std::string() : link.substr(0, dot);
        const std::string param = dot == std::string::npos ? link : link.substr(dot + 1);
        const graph::Graph* g = graph();
        const graph::Node* n = node.empty() ? this : (g ? g->find(node) : nullptr);
        if (!n) return "no node '" + node + "'";
        const graph::Knob* target = n->findKnob(param);
        const std::string what = node.empty() ? "this node's '" + param + "'" : "'" + link + "'";
        if (!target) return (node.empty() ? std::string("this node ") : "'" + node + "' ") + "has no param '" + param + "'";
        if (target->kind() != graph::KnobKind::Text || target->hints().typeName != k.hints().typeName)
            return what + " isn't " + (k.hints().typeName == "display" ? std::string("a display") : std::string("a colorspace")) + " param like '" + k.name() + "'";
        // No cycle: following links never comes back to this knob.
        const graph::Knob* at = target;
        const graph::Node* atNode = n;
        for (int guard = 0; at; ++guard) {
            if (at == &k) return "this makes a cycle: '" + k.name() + "' would depend on itself";
            if (guard > 1000) return "the links it follows are too deeply chained";
            const std::string& l = at->textLink();
            if (l.empty()) break;
            const auto d = l.find('.');
            const graph::Node* nn = d == std::string::npos ? atNode : (g ? g->find(l.substr(0, d)) : nullptr);
            at = nn ? nn->findKnob(d == std::string::npos ? l : l.substr(d + 1)) : nullptr;
            atNode = nn;
        }
    }
    aboutToChange();
    (void)k.setTextLink(text);
    notifyChanged();
    return {};
}

graph::Knob& Script::knobOrThrow(std::string_view name) {
    if (graph::Knob* k = knob(name)) return *k;
    std::string have;
    for (const auto& k : knobs_) have += (have.empty() ? "" : ", ") + k->name();
    throw std::invalid_argument("Kernel node: no param '" + std::string(name) + "'" +
                                (have.empty() ? std::string(" (the script declares none)") : " (params: " + have + ")"));
}

void Script::setParam(std::string_view name, const std::vector<double>& values) {
    aboutToChange();
    knobOrThrow(name).setValues(values);
    notifyChanged();
}

void Script::setParamPath(std::string_view name, std::span<const double> points, std::optional<bool> closed,
                              const std::vector<graph::PathShape>* shapes) {
    graph::Knob& k = knobOrThrow(name);
    if (k.kind() != graph::KnobKind::Path) throw std::invalid_argument("param '" + std::string(name) + "' isn't a path");
    static_assert(graph::kPathComponents == expr::kPathStride);
    if (points.size() % graph::kPathComponents != 0)
        throw std::invalid_argument("a path has 8 numbers per point (x, y, inX, inY, outX, outY, width, feather)");
    if (shapes) {
        int total = 0;
        for (const graph::PathShape& sh : *shapes) total += sh.points;
        if (total != static_cast<int>(points.size() / graph::kPathComponents))
            throw std::invalid_argument("the shapes hold " + std::to_string(total) + " points, the path has " +
                                        std::to_string(points.size() / graph::kPathComponents));
    }
    aboutToChange();
    while (k.pathPoints() > 0) k.removePathPoint(k.pathPoints() - 1);
    for (std::size_t p = 0; p < points.size() / graph::kPathComponents; ++p)
        k.insertPathPoint(int(p), points.subspan(p * graph::kPathComponents, graph::kPathComponents));
    if (shapes) k.setShapes(*shapes);
    if (closed) k.setClosed(*closed);
    notifyChanged();
}

void Script::setParamText(std::string_view name, std::string text) {
    graph::Knob& k = knobOrThrow(name);
    if (k.kind() != graph::KnobKind::Text) throw std::invalid_argument("param '" + std::string(name) + "' isn't a colorspace (it holds numbers)");
    aboutToChange();
    k.setText(std::move(text));
    notifyChanged();
}

void Script::setParamKey(std::string_view name, double frame, const std::vector<double>& values, graph::Interp interp) {
    aboutToChange();
    knobOrThrow(name).setKeys(frame, values, interp);
    notifyChanged();
}

void Script::rebuildKnobs() {
    std::vector<std::unique_ptr<graph::Knob>> next;
    for (const expr::ParamInfo& p : program_->params) {
        const graph::KnobKind kind = p.path                               ? graph::KnobKind::Path
                                     : p.colorspace                         ? graph::KnobKind::Text
                                     : p.type.scalar == expr::Scalar::Bool  ? graph::KnobKind::Bool
                                     : p.type.scalar == expr::Scalar::Int ? graph::KnobKind::Int
                                                                          : graph::KnobKind::Real;
        auto old = std::find_if(knobs_.begin(), knobs_.end(), [&](const auto& k) { return k && k->name() == p.name; });
        // Keep what the artist set; an untouched knob follows the script's (possibly new) default.
        const bool sameShape = old != knobs_.end() && (*old)->kind() == kind &&
                               static_cast<std::size_t>((*old)->components()) == p.defaults.size() &&
                               ((*old)->hints().typeName == "camera") == p.camera &&  // a dmat3 isn't a camera
                               ((*old)->hints().typeName == "circle") == p.circle &&
                               ((*old)->hints().typeName == "display") == p.display &&  // nor a colorspace a display
                               ((*old)->hints().typeName == "channel") == p.channel;
        // A path keeps its points (any number) while the script still declares a path of that name.
        const bool samePath = p.path && old != knobs_.end() && (*old)->kind() == graph::KnobKind::Path;
        if ((sameShape || samePath) && !(*old)->isDefault()) {
            next.push_back(std::move(*old));
            next.back()->setDefaultText(p.defaultText);
        } else {
            next.push_back(std::make_unique<graph::Knob>(p.name, kind, p.defaults));
            next.back()->setDefaultText(p.defaultText);
            next.back()->setText(p.defaultText);
        }
        graph::Knob::UiHints hints;
        hints.hasRange = p.hasRange;
        hints.rangeLo = p.rangeLo;
        hints.rangeHi = p.rangeHi;
        hints.label = p.label;
        hints.tooltip = p.tooltip;
        hints.color = p.color;
        hints.hidden = p.hidden;
        hints.choices = p.choices;
        hints.typeName = !p.choices.empty() ? "choice" : p.camera ? "camera" : p.circle ? "circle" : p.path ? "path" : p.display ? "display" : p.channel ? "channel" : p.colorspace ? "colorspace" : expr::typeName(p.type);
        hints.from = p.channelFrom;
        hints.rows = p.camera || p.circle || p.path ? 1 : p.type.rows;
        hints.cols = p.camera || p.circle || p.path ? 1 : p.type.cols;
        hints.arrayLength = p.arrayLength;
        next.back()->setHints(std::move(hints));
        next.back()->setOwner(this);
    }
    knobs_ = std::move(next);
}

void Script::recompileImpl() {
    expr::CompileResult r = expr::compile(source_, host_);
    // An input array: as long as the connections by its elements' names need (they survive edits).
    if (r.program && !r.program->inputArrays.empty() && !fixedArrayLength_) {
        std::map<std::string, int> lengths;
        for (const expr::Program::InputArray& a : r.program->inputArrays) lengths[a.name] = 0;
        auto need = [&](const std::string& label, const graph::Node* node) {
            if (!node) return;
            for (auto& [name, length] : lengths)
                if (const int k = elementOf(label, name); k >= 0) length = std::max(length, k + 1);
        };
        for (const Slot& s : slots_) need(s.name, s.node);
        for (const auto& [n, node] : pending_) need(n, node);
        if (lengths != host_.inputArrayLengths) {
            host_.inputArrayLengths = lengths;
            r = expr::compile(source_, host_);
        }
    } else if (r.program && r.program->inputArrays.empty()) {
        host_.inputArrayLengths.clear();
    }
    program_ = std::move(r.program);
    cheap_ = program_ && cheapKernel(program_->function);
    // Reads at frames from knobs aren't fused (fusion splices reads at constant frames).
    if (program_)
        for (const expr::InputAccess& a : program_->access)
            if (!a.frameRefs.empty()) cheap_ = false;
    channelReads_ = false;
    if (program_)
        for (const expr::ir::SampleRef& s : program_->function.samples)
            for (const std::string& ch : s.channels)
                if (ch.rfind(expr::kChannelParamPrefix, 0) == 0) channelReads_ = true;
    diags_ = std::move(r.diagnostics);
    rebuildOutputs();
    if (program_) {
        rebuildKnobs();
        rebuildInputs();
    }
    core::bumpEditEpoch();  // what its knobs and outputs are is settled only now (graph/dependencies.h)
    if (!program_ || windowSet_) return;
    if (program_->paramFrames.computed)
        diags_.warning(program_->paramFrames.computedAt,
                       "this param@(...) frame is computed, so the node can't tell which frames to evaluate the param at; "
                       "set a frame window, or other frames read the nearest one evaluated");
    for (int i = 0; i < program_->host.numInputs(); ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        const expr::Program::FrameRadius& fr = program_->frameRadius[static_cast<std::size_t>(i)];
        if (program_->measure && program_->access[static_cast<std::size_t>(i)].framesBounded) {
            // The measure block's own reads.
            const expr::InputAccess& b = program_->measure->access[static_cast<std::size_t>(i)];
            if (b.read && !b.framesBounded && fr.constant < 0 && fr.param.empty())
                diags_.warning(b.unboundedFrameAt, "the frame of this " + program_->host.inputs[static_cast<std::size_t>(i)] +
                                                       "(...) read is computed, so the node can't tell which frames to load; "
                                                       "set a frame window, or frames other than the current one read 0");
        }
        if (a.read && !a.framesBounded && fr.constant < 0 && fr.param.empty())
            diags_.warning(a.unboundedFrameAt, "the frame of this " + program_->host.inputs[static_cast<std::size_t>(i)] +
                                                   "(...) read is computed, so the node can't tell which frames to load; "
                                                   "set a frame window, or frames other than the current one read 0");
    }
}

void Script::recompile() {
    recompileImpl();
    notifyChanged();  // inputs, kind or errors may have changed

}

std::pair<int, int> Script::paramFrameRange(const graph::RenderContext& ctx) const {
    const expr::ParamFrames& pf = program_->paramFrames;
    const int f0 = kernelFrame(ctx);
    int lo = pf.exact ? pf.minOffset : 0, hi = pf.exact ? pf.maxOffset : 0;
    if (pf.computed && windowSet_) {
        lo = pf.exact ? std::min(lo, windowFirst_) : windowFirst_;
        hi = pf.exact ? std::max(hi, windowLast_) : windowLast_;
    }
    hi = std::min(hi, lo + expr::kMaxParamFrames - 1);
    return {f0 + lo, f0 + hi};
}

std::vector<std::string> Script::passThroughChannels(const graph::RenderContext& ctx) const {
    std::vector<std::string> out;
    if (!program_ || !firstInput()) return out;
    const auto& written = program_->function.outputs;
    for (const std::string& c : input(0)->getChannels(ctx)) {
        if (isScatter() && (!program_->splatMovesPixel || c == "write.weight" || c == "write.depth")) continue;  // a scatter makes its own
        if (std::find(written.begin(), written.end(), c) == written.end()) out.push_back(c);
    }
    return out;
}

// RoD, format and channels follow the first input: within a request they come from its memo
// (RenderContext::hashes), so a chain doesn't walk everything below it at every level.
core::Box2i Script::getRegionOfDefinition(const graph::RenderContext& ctx) const {
    if (hasMissingInputs()) return {};  // a required input isn't connected: nothing renders
    if (!firstInput()) return effectiveFormat();
    core::Box2i b;
    if (ctx.hashes && ctx.hashes->findRod(this, ctx.frame, b)) return b;
    b = firstInput()->getRegionOfDefinition(ctx);
    if (ctx.hashes) ctx.hashes->insertRod(this, ctx.frame, b);
    return b;
}

std::vector<core::Box2i> Script::getRegionsOfInterest(const graph::RenderContext& ctx,
                                                          const core::Box2i& outRoi) const {
    std::vector<core::Box2i> rois(static_cast<std::size_t>(readCount()));
    if (!program_) return rois;
    if (disabled_) {  // a pass-through (or black)
        if (firstInput()) rois[0] = outRoi.intersect(firstInput()->getRegionOfDefinition(ctx));
        return rois;
    }
    // Pass-through channels are copied from A at each output pixel.
    const bool passThrough = !passThroughChannels(ctx).empty();
    auto roiOf = [&](int i, const core::Box2i& rod, bool copy) { return readRegionOf(ctx, *program_, i, outRoi, rod, copy); };
    for (int i = 0; i < graphInputs() && i < inputCount(); ++i) {
        const expr::InputAccess& a = program_->access[static_cast<std::size_t>(i)];
        const bool copy = i == 0 && passThrough;
        if (!input(i) || (!a.read && !copy)) continue;
        rois[static_cast<std::size_t>(i)] = roiOf(i, input(i)->getRegionOfDefinition(ctx), copy);
    }
    if (readsItself() && program_->access[static_cast<std::size_t>(program_->feedback)].read)
        rois.back() = roiOf(program_->feedback, getRegionOfDefinition(ctx), false);
    return rois;
}

core::Box2i Script::readRegionOf(const graph::RenderContext& ctx, const expr::Program& program, int i, const core::Box2i& outRoi,
                                 const core::Box2i& rod, bool copy) const {
    const expr::InputAccess& a = program.access[static_cast<std::size_t>(i)];
    if (!a.read) return outRoi.intersect(rod);
    // The offsets of every read: constants, or ranges proven for loops (evaluated with the knobs).
    std::optional<core::Box2i> off;
    if (a.roiBounded) off = core::Box2i{a.dxMin, a.dyMin, a.dxMax + 1, a.dyMax + 1};
    else if (a.sitesBounded && !rod.empty()) {
        const core::Box2i me = getRegionOfDefinition(ctx);
        off = expr::readOffsets(program, i, uniformsAt(ctx), kernelFrame(ctx), me.width(), me.height());
    }
    if (!off || rod.empty()) return rod;
    // Reads at x + dx, y + dy, each clamped into the RoD (the edge rule). Clamping is
    // monotonic, so clamping the box's corners bounds every clamped read.
    const core::Box2i r{outRoi.x1 + off->x1, outRoi.y1 + off->y1, outRoi.x2 + off->x2 - 1, outRoi.y2 + off->y2 - 1};
    core::Box2i roi{std::clamp(r.x1, rod.x1, rod.x2 - 1), std::clamp(r.y1, rod.y1, rod.y2 - 1),
                    std::clamp(r.x2 - 1, rod.x1, rod.x2 - 1) + 1, std::clamp(r.y2 - 1, rod.y1, rod.y2 - 1) + 1};
    if (copy) roi = roi.unite(outRoi.intersect(rod));
    return roi;
}

int Script::readsItselfDepth() const {
    int depth = 1;
    if (readsItself())
        for (int o : program_->access[static_cast<std::size_t>(program_->feedback)].frameOffsets) depth = std::max(depth, -o);
    return depth;
}

int Script::feedbackStart(const graph::RenderContext& ctx) const {
    const expr::Program::FrameRadius& s = program_->feedbackStart;
    if (s.param.empty()) return s.constant;
    const graph::Knob* k = knob(s.param);
    const double v = k ? k->value(ctx.frame, 0) : 0.0;
    return v != v ? 0 : static_cast<int>(std::clamp(std::round(v), double(INT32_MIN / 2), double(INT32_MAX / 2)));  // as an int knob reads
}

std::vector<int> Script::inputFramesFor(const graph::RenderContext& ctx, const expr::Program& program, int i, bool copy) const {
    const int f0 = kernelFrame(ctx);
    const expr::InputAccess& a = program.access[static_cast<std::size_t>(i)];
    if (!a.read && !copy) return {};
    std::vector<int> offsets = a.read ? a.frameOffsets : std::vector<int>{};
    if (copy) offsets.push_back(0);
    // Frames given by int params, at their values at this frame (as the kernel reads them).
    for (const expr::InputAccess::FrameRef& r : a.read ? a.frameRefs : std::vector<expr::InputAccess::FrameRef>{}) {
        const std::string& name = program.host.uniforms[static_cast<std::size_t>(r.uniform)].name;
        const graph::Knob* k = program.host.uniforms[static_cast<std::size_t>(r.uniform)].param ? knob(name) : nullptr;
        const double v = k ? k->value(ctx.frame, 0) : 0.0;
        const int value = v != v ? 0 : static_cast<int>(std::clamp(std::round(v), double(INT32_MIN / 4), double(INT32_MAX / 4)));
        offsets.push_back(r.absolute ? value - f0 : r.sign * value);
    }
    if (a.read && !a.framesBounded) {
        // Computed frames: the declared frame radius (`input plate frames r;`, clamped there),
        // else the node's frame window.
        if (const int r = frameRadius(ctx, program, i); r >= 0) {
            for (int o = -r; o <= r; ++o) offsets.push_back(o);
        } else if (windowSet_) {
            for (int o = windowFirst_; o <= windowLast_; ++o) offsets.push_back(o);
        }
    }
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    for (int& o : offsets) o += f0;
    return offsets;
}

std::vector<std::vector<int>> Script::framesFor(const graph::RenderContext& ctx) const {
    std::vector<std::vector<int>> frames(static_cast<std::size_t>(readCount()));
    if (!program_) return frames;
    const int f0 = kernelFrame(ctx);
    if (disabled_) {  // a pass-through of the first input at the frame (or black)
        if (firstInput()) frames[0].push_back(f0);
        return frames;
    }
    if (readsItself()) {  // itself at frame - k (k >= 1, checked by compile), from the start on
        const int start = feedbackStart(ctx);
        for (int o : program_->access[static_cast<std::size_t>(program_->feedback)].frameOffsets)
            if (o < 0 && f0 + o >= start) frames.back().push_back(f0 + o);
    }
    const bool passThrough = !passThroughChannels(ctx).empty();
    for (int i = 0; i < graphInputs() && i < inputCount(); ++i)
        frames[static_cast<std::size_t>(i)] = inputFramesFor(ctx, *program_, i, i == 0 && passThrough);
    return frames;
}

int Script::frameRadius(const graph::RenderContext& ctx, const expr::Program& program, int input) const {
    if (input < 0 || static_cast<std::size_t>(input) >= program.frameRadius.size()) return -1;
    const expr::Program::FrameRadius& r = program.frameRadius[static_cast<std::size_t>(input)];
    if (r.constant >= 0) return r.constant;
    if (r.param.empty()) return -1;
    const graph::Knob* k = knob(r.param);
    if (!k) return -1;
    const double v = k->value(ctx.frame, 0);
    return v != v ? 0 : static_cast<int>(std::clamp(std::round(v), 0.0, 256.0));  // as the kernel's clamp
}

std::optional<graph::FramesNeeded> Script::getFramesNeeded(const graph::RenderContext& ctx) const {
    graph::FramesNeeded out;
    for (const auto& list : framesFor(ctx)) out.emplace_back(list.begin(), list.end());
    return out;
}

void Script::hashHostUniforms(core::Hasher& h) const {
    h.add(host_.uniforms.size());
    for (std::size_t u = 0; u < host_.uniforms.size(); ++u) {
        const expr::UniformDecl& d = host_.uniforms[u];
        h.add(std::string_view(d.name)).add(d.type.scalar).add(d.type.rows).add(d.type.cols).add(d.arrayLength);
        h.add(uniforms_[u].size());
        if (!uniforms_[u].empty()) h.add(uniforms_[u].data(), uniforms_[u].size() * sizeof(double));
    }
}

void Script::hashKnobValue(core::Hasher& h, const graph::Knob& k, double frame, const graph::RenderContext& ctx) const {
    const bool own = knobChoosesFrames(k);  // as knobContext
    for (int i = 0; i < k.components(); ++i) {
        if (own) h.add(k.value(frame, i));
        else k.hashValue(h, frame, i, ctx);
    }
}

void Script::hashKnob(core::Hasher& h, const graph::Knob& k, const graph::RenderContext& ctx) const {
    h.add(std::string_view(k.name())).add(k.components());
    hashKnobValue(h, k, ctx.frame, ctx);
    if (k.kind() == graph::KnobKind::Text) h.add(std::string_view(k.textValue()));  // a link's: the linked param's
    if (k.kind() == graph::KnobKind::Path) {  // the points are its components, hashed above; then the shapes
        h.add(static_cast<std::uint64_t>(k.shapes().size()));
        for (const graph::PathShape& sh : k.shapes()) h.add(sh.points).add(sh.closed);
    }
}

void Script::hashParams(core::Hasher& h, const graph::RenderContext& ctx) const {
    h.add(disabled_);
    if (disabled_) return;  // the script and knobs don't matter then
    h.add(std::string_view(source_));
    hashHostUniforms(h);
    h.add(knobs_.size());
    for (const auto& k : knobs_) hashKnob(h, *k, ctx);
    // Its own outputs: by what they are measured from (hashing never measures).
    if (readsOwnOutputs() && ctx.measures) {
        const std::vector<double> frames = ownOutputFrames(ctx);
        h.add(frames.size());
        for (double f : frames) {
            graph::RenderContext at = ctx;
            at.frame = f;
            h.add(f).add(ctx.measures->key(*this, at));
        }
        for (int i : outputReads_) {  // which of them each read gives
            const expr::OutputRead& r = program_->outputReads[static_cast<std::size_t>(i)];
            h.add(r.at ? outputReadFrame(r, ctx) : outputFramesRadius(program_->outputParams[static_cast<std::size_t>(r.output)], ctx));
        }
    }
    // Colour functions convert through the config: another config, other pixels.
    if (program_ && program_->usesColor()) h.add(std::string_view(color::Config::current()->id()));
    // format_width / height and cameras: the format is in the pixels.
    if (program_ && program_->usesFormat) {
        const core::Box2i f = getFormat(ctx);
        h.add(f.x1).add(f.y1).add(f.x2).add(f.y2);
    }
    // Params read at other frames: their values at every frame of the table.
    if (program_ && program_->paramFrames.used() && knobs_.size() == program_->params.size()) {
        const auto [first, last] = paramFrameRange(ctx);
        h.add(first).add(last);
        for (int p : program_->paramFrames.params) {
            const graph::Knob& k = *knobs_[static_cast<std::size_t>(p)];
            for (int f = first; f <= last; ++f) hashKnobValue(h, k, f, ctx);
        }
    }
    h.add(windowSet_).add(windowFirst_).add(windowLast_);
    h.add(effectiveFormat()).add(mode_).add(depthTolerance_);
    h.add(clampBlack_).add(clampWhite_).add(clampAlpha_);
}

expr::UniformValues Script::callUniforms(const graph::RenderContext& ctx, bool pixels) const {
    if (!program_ || (program_->params.empty() && program_->connected.empty() && outputs_.empty())) return uniforms_;
    expr::UniformValues uniforms = uniformsAt(ctx);
    if (pixels && readsOwnOutputs()) {
        std::map<double, std::shared_ptr<const graph::MeasureValues>> measured;
        if (ctx.measures)
            for (double f : ownOutputFrames(ctx)) {
                graph::RenderContext at = ctx;
                at.frame = f;
                measured[f] = ctx.measures->values(*this, at);
            }
        // Appends output o at frame f (0 when it isn't measured).
        const auto append = [&](std::vector<double>& to, const expr::OutputInfo& o, double f) {
            const auto it = measured.find(f);
            for (int c = 0; c < o.type.components(); ++c)
                to.push_back(it != measured.end() && it->second ? (*it->second)[static_cast<std::size_t>(o.firstSlot + c)] : 0.0);
        };
        for (const expr::OutputInfo& o : program_->outputParams) {
            std::vector<double>& u = uniforms[static_cast<std::size_t>(o.uniform)];
            u.clear();
            append(u, o, ctx.frame);
        }
        for (int i : outputReads_) {
            const expr::OutputRead& r = program_->outputReads[static_cast<std::size_t>(i)];
            const expr::OutputInfo& o = program_->outputParams[static_cast<std::size_t>(r.output)];
            std::vector<double>& u = uniforms[static_cast<std::size_t>(r.uniform)];
            u.clear();
            if (r.at) {
                append(u, o, outputReadFrame(r, ctx));
                continue;
            }
            const int n = outputFramesRadius(o, ctx), f0 = kernelFrame(ctx);
            for (int f = f0 - n; f <= f0 + n; ++f) append(u, o, f);
            uniforms[static_cast<std::size_t>(r.firstUniform)] = {double(f0 - n)};
        }
    }
    // Per-frame tables for param@(f).
    const expr::ParamFrames& pf = program_->paramFrames;
    if (pf.used() && knobs_.size() == program_->params.size()) {
        const auto [first, last] = paramFrameRange(ctx);
        uniforms[static_cast<std::size_t>(pf.frame0Uniform)] = {double(first)};
        for (std::size_t k = 0; k < pf.params.size(); ++k) {
            const graph::Knob& knob = *knobs_[static_cast<std::size_t>(pf.params[k])];
            const std::size_t count = static_cast<std::size_t>(last - first + 1);
            if (program_->params[static_cast<std::size_t>(pf.params[k])].camera) {
                // One table per member, from the camera at each frame.
                std::vector<double>* t = &uniforms[static_cast<std::size_t>(pf.tableUniforms[k])];
                t[0].resize(9 * count), t[1].resize(3 * count), t[2].resize(count), t[3].resize(count);
                double v[expr::kCameraComponents];
                for (int f = first; f <= last; ++f) {
                    const std::size_t i = static_cast<std::size_t>(f - first);
                    knob.values(f, v, knobContext(knob, ctx));
                    const expr::CameraUniforms c = expr::cameraUniforms(v);
                    std::copy(c.rotation.begin(), c.rotation.end(), t[0].begin() + std::ptrdiff_t(9 * i));
                    std::copy(c.position.begin(), c.position.end(), t[1].begin() + std::ptrdiff_t(3 * i));
                    t[2][i] = c.focal;
                    t[3][i] = c.haperture;
                }
                continue;
            }
            if (program_->params[static_cast<std::size_t>(pf.params[k])].circle) {
                // One table per member: center, radius, rotation at each frame.
                std::vector<double>* t = &uniforms[static_cast<std::size_t>(pf.tableUniforms[k])];
                for (std::size_t m = 0; m < std::size(expr::kCircleMembers); ++m)
                    t[m].resize(static_cast<std::size_t>(expr::kCircleMemberSize[m]) * count);
                double v[expr::kCircleComponents] = {};
                for (int f = first; f <= last; ++f) {
                    const std::size_t i = static_cast<std::size_t>(f - first);
                    if (knob.components() == expr::kCircleComponents) knob.values(f, v, knobContext(knob, ctx));
                    for (std::size_t m = 0; m < std::size(expr::kCircleMembers); ++m)
                        for (int c = 0; c < expr::kCircleMemberSize[m]; ++c)
                            t[m][static_cast<std::size_t>(expr::kCircleMemberSize[m]) * i + std::size_t(c)] = v[expr::kCircleMemberFirst[m] + c];
                }
                continue;
            }
            std::vector<double>& table = uniforms[static_cast<std::size_t>(pf.tableUniforms[k])];
            const std::size_t comps = static_cast<std::size_t>(knob.components());
            table.resize(comps * count);
            for (int f = first; f <= last; ++f)
                knob.values(f, std::span<double>(table.data() + comps * static_cast<std::size_t>(f - first), comps), knobContext(knob, ctx));
        }
    }
    return uniforms;
}

Script::CallSetup::CallSetup(const Script& node, const graph::RenderContext& ctx,
                                 std::span<const image::TileView> views, std::vector<std::vector<int>> readFrames, bool pixels)
    : frames(std::move(readFrames)), inputs(frames.size()) {
    std::size_t next = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        inputs[i].views = views.subspan(next, frames[i].size());
        inputs[i].frames = frames[i];
        next += frames[i].size();
    }
    if (pixels && node.readsItself()) {  // reads: graph inputs, then itself; the kernel's feedback input is its last
        const std::size_t fb = static_cast<std::size_t>(node.program_->feedback);
        expr::InputFrames own = inputs.back();
        inputs.resize(std::max(inputs.size() - 1, fb + 1));
        inputs[fb] = own;
    }
    const core::Box2i rod = node.getRegionOfDefinition(ctx);
    exec.frame = kernelFrame(ctx);
    exec.width = rod.width();
    exec.height = rod.height();
    const core::Box2i format = node.getFormat(ctx);
    exec.formatWidth = format.width();
    exec.formatHeight = format.height();
    exec.inputs = std::span<const expr::InputFrames>(inputs).first(std::min(inputs.size(), std::size_t(node.programInputs())));
    uniforms = node.callUniforms(ctx, pixels);
    exec.uniforms = &uniforms;
    exec.threads = render::detail::currentConcurrency();
    // For both kernels: the measure block may be the only one that reads a picked channel.
    if (node.program_)
        for (const expr::ParamInfo& p : node.program_->params)
            if (p.channel) channelParams.emplace_back(std::string(expr::kChannelParamPrefix) + p.name, node.channelOf(p.name));
    exec.channelParams = channelParams;
    // Colour functions: one processor per site, and the working space's XYZ matrices.
    // Paths: each site's points at the frame, flattened and indexed once (expr::pathData caches).
    if (node.program_ && !node.program_->paths.empty()) {
        for (const int param : node.program_->paths) {
            const graph::Knob* k = static_cast<std::size_t>(param) < node.knobs_.size() ? node.knobs_[static_cast<std::size_t>(param)].get() : nullptr;
            if (!k || k->kind() != graph::KnobKind::Path || k->components() == 0) {
                pathData.push_back(nullptr);
                pathPtrs.push_back(nullptr);
                continue;
            }
            std::vector<double> v(static_cast<std::size_t>(k->components()));
            k->values(ctx.frame, v, &ctx);
            std::vector<expr::ShapeSpec> shapes;
            for (const graph::PathShape& sh : k->shapes()) shapes.push_back({sh.points, sh.closed});
            pathData.push_back(expr::pathData(v, shapes));
            pathPtrs.push_back(pathData.back().get());
        }
        exec.paths = pathPtrs;
    }
    if (node.program_ && node.program_->usesColor()) {
        const auto config = color::Config::current();
        const auto& sites = node.program_->colorSites;
        colorProcessors.reserve(sites.size());
        for (const expr::ColorSite& s : sites) {
            const std::string from = s.fromParam >= 0 ? node.colorspaceOf(s.fromParam) : s.from;
            try {
                if (!s.look.empty()) {
                    colorProcessors.push_back(config->lookProcessor(s.look, s.inverse, s.fromParam >= 0 || !s.from.empty() ? from : std::string()));
                } else if (s.display && s.displayParam >= 0) {
                    const auto [display, view] = node.displayOf(s.displayParam);
                    colorProcessors.push_back(config->displayProcessor(display, view, s.inverse, from));
                } else if (s.display) {
                    colorProcessors.push_back(config->displayProcessor(s.displayName, s.view, s.inverse, from));
                } else {
                    const std::string to = s.toParam >= 0 ? node.colorspaceOf(s.toParam) : s.to;
                    colorProcessors.push_back(config->processor(from, to));
                }
            } catch (const std::exception& e) {
                throw std::runtime_error("line " + std::to_string(s.loc.line) + ": " + e.what());
            }
        }
        for (const color::Processor& p : colorProcessors) colorProcs.push_back(p.isNoOp() ? nullptr : &p);
        exec.colorProcs = colorProcs;
        exec.colorApply = [](const void* p, float* rgb) { static_cast<const color::Processor*>(p)->applyPixel(rgb); };
        exec.colorApplyRows = [](const void* p, float* r, float* g, float* b, std::int64_t n) {
            static_cast<const color::Processor*>(p)->apply(r, g, b, std::size_t(n));
        };
        if (node.program_->usesColorMatrix) {
            const auto& m = config->xyz();
            std::copy(m.toXyz.begin(), m.toXyz.end(), colorMatrix.begin());
            std::copy(m.fromXyz.begin(), m.fromXyz.end(), colorMatrix.begin() + 9);
            exec.colorMatrix = colorMatrix.data();
        }
    }
}

std::pair<std::string, std::string> Script::displayOf(int param) const {
    const std::size_t k = static_cast<std::size_t>(param);
    const std::string s = k < knobs_.size() ? knobs_[k]->textValue() : std::string();
    const auto config = color::Config::current();
    const std::size_t nl = s.find('\n');
    std::string display = nl == std::string::npos ? std::string() : s.substr(0, nl);
    std::string view = nl == std::string::npos ? std::string() : s.substr(nl + 1);
    if (display.empty()) display = config->defaultDisplay();
    if (view.empty()) view = config->defaultView(display);
    return {display, view};
}

std::string Script::channelOf(std::string_view param) const {
    const graph::Knob* k = knob(param);
    if (!k) return {};
    const std::string& t = k->textValue();
    return t.empty() ? k->defaultText() : t;
}

std::string Script::colorspaceOf(int param) const {
    const std::size_t k = static_cast<std::size_t>(param);
    std::string s = k < knobs_.size() ? knobs_[k]->textValue() : std::string();
    if (s.empty() && program_ && k < program_->params.size()) s = program_->params[k].defaultText;
    return s.empty() ? color::Config::current()->workingSpace() : s;
}

expr::UniformValues Script::uniformsAt(const graph::RenderContext& ctx) const {
    expr::UniformValues uniforms = uniforms_;
    if (!program_) return uniforms;
    uniforms.resize(program_->host.uniforms.size());
    // connected(...): 1 where the input is connected (an array's table has a 0 at each end).
    for (const expr::Program::ConnectedUniform& c : program_->connected) {
        std::vector<double>& dst = uniforms[static_cast<std::size_t>(c.uniform)];
        dst.assign(static_cast<std::size_t>(c.array ? c.count + 2 : 1), 0.0);
        for (int k = 0; k < c.count; ++k) {
            const int i = c.first + k;
            const bool on = i < inputCount() && input(i) != nullptr;
            dst[static_cast<std::size_t>(c.array ? k + 1 : 0)] = on ? 1.0 : 0.0;
        }
    }
    for (std::size_t k = 0; k < program_->params.size() && k < knobs_.size(); ++k) {
        const graph::Knob& knob = *knobs_[k];
        if (program_->params[k].colorspace || program_->params[k].path) continue;  // text / points: resolved per call
        std::vector<double>* dst = &uniforms[static_cast<std::size_t>(program_->params[k].uniform)];
        if (program_->params[k].camera && knob.components() == expr::kCameraComponents) {
            double v[expr::kCameraComponents];
            knob.values(ctx.frame, v, knobContext(knob, ctx));
            const expr::CameraUniforms c = expr::cameraUniforms(v);
            dst[0].assign(c.rotation.begin(), c.rotation.end());
            dst[1].assign(c.position.begin(), c.position.end());
            dst[2] = {c.focal};
            dst[3] = {c.haperture};
            continue;
        }
        if (program_->params[k].circle) {
            double v[expr::kCircleComponents] = {};
            if (knob.components() == expr::kCircleComponents) knob.values(ctx.frame, v, knobContext(knob, ctx));
            for (std::size_t m = 0; m < std::size(expr::kCircleMembers); ++m)
                dst[m].assign(v + expr::kCircleMemberFirst[m], v + expr::kCircleMemberFirst[m] + expr::kCircleMemberSize[m]);
            continue;
        }
        dst->resize(static_cast<std::size_t>(knob.components()));
        knob.values(ctx.frame, *dst, knobContext(knob, ctx));
    }
    return uniforms;
}

core::Box2i Script::effectiveFormat() const {
    if (!format_.empty() || !graph()) return format_;
    return graph()->format();
}

core::Box2i Script::getFormat(const graph::RenderContext& ctx) const {
    if (!firstInput()) return effectiveFormat();
    core::Box2i b;
    if (ctx.hashes && ctx.hashes->findFormat(this, ctx.frame, b)) return b;
    b = firstInput()->getFormat(ctx);
    if (ctx.hashes) ctx.hashes->insertFormat(this, ctx.frame, b);
    return b;
}

image::ChannelSet Script::getChannels(const graph::RenderContext& ctx) const {
    if (disabled_ && firstInput()) return firstInput()->getChannels(ctx);
    if (!program_ || disabled_) return image::rgbaChannels();  // a compile error or disabled without an input: black rgba
    if (!firstInput() || !ctx.hashes) return channelsOf(ctx);
    image::ChannelSet out;
    if (ctx.hashes->findChannels(this, ctx.frame, out)) return out;
    out = channelsOf(ctx);
    ctx.hashes->insertChannels(this, ctx.frame, out);
    return out;
}

image::ChannelSet Script::channelsOf(const graph::RenderContext& ctx) const {
    if (isScatter()) {
        // Every channel a write adds: the source's (warped with it), the script's new ones, then
        // the summed weight and nearest depth.
        image::ChannelSet out;
        if (firstInput() && program_->splatMovesPixel)
            for (const std::string& c : firstInput()->getChannels(ctx))
                if (c != "write.weight" && c != "write.depth") out.insert(c);
        for (const std::string& c : program_->function.outputs) out.insert(c);
        out.insert("write.weight");
        out.insert("write.depth");
        return out;
    }
    // The first input's channels (passed through or rewritten), then the new ones the script writes.
    image::ChannelSet out = firstInput() ? firstInput()->getChannels(ctx) : image::ChannelSet{};
    for (const std::string& c : program_->function.outputs) out.insert(c);
    return out;
}

bool Script::readsAtSamples(const graph::RenderContext&, int input) const {
    // Not the node itself (a feedback read): its earlier frames render full, as the state is.
    if (!program_ || disabled_ || isScatter() || input < 0 || input >= graphInputs() || input >= inputCount()) return false;
    const expr::InputAccess& a = program_->access[static_cast<std::size_t>(input)];
    return !a.read || (a.roiBounded && a.dxMin == 0 && a.dxMax == 0 && a.dyMin == 0 && a.dyMax == 0);
}

image::ChannelSet Script::channelsToRender(const graph::RenderContext& ctx, const image::ChannelSet& missing) const {
    if (!program_ || disabled_) return getChannels(ctx);
    if (isScatter()) {  // only the channels asked for (the accumulators are per channel anyway)
        const image::ChannelSet all = getChannels(ctx);
        image::ChannelSet out;
        for (const std::string& c : missing)
            if (all.contains(c)) out.insert(c);
        return out;
    }
    const auto& written = program_->function.outputs;
    const bool kernel = std::any_of(written.begin(), written.end(), [&](const std::string& c) { return missing.contains(c); });
    if (!kernel) return missing;
    image::ChannelSet out = missing;
    for (const std::string& c : written) out.insert(c);
    return out;
}

std::string Script::readChannel(const std::string& c) const {
    return c.rfind(expr::kChannelParamPrefix, 0) == 0 ? channelOf(std::string_view(c).substr(expr::kChannelParamPrefix.size())) : c;
}

std::vector<image::ChannelSet> Script::getChannelsNeeded(const graph::RenderContext& ctx, const image::ChannelSet& channels) const {
    if (disabled_) {  // a pass-through of the first input (or black)
        std::vector<image::ChannelSet> out(static_cast<std::size_t>(readCount()));
        if (firstInput()) out[0] = channels;
        return out;
    }
    if (program_ && isScatter()) {
        // The first input gives the asked channels it has (a scatter copies them through and
        // starts its out channels from them) and what the script reads; the others what it reads.
        std::vector<image::ChannelSet> out(static_cast<std::size_t>(inputCount()));
        if (inputCount() > 0) {
            const image::ChannelSet have = input(0)->getChannels(ctx);
            for (const std::string& c : channels)
                if (have.contains(c)) out[0].insert(c);
        }
        for (const expr::ir::SampleRef& s : program_->function.samples)
            if (s.input >= 0 && s.input < inputCount())
                for (const std::string& c : s.channels) out[static_cast<std::size_t>(s.input)].insert(readChannel(c));
        return out;
    }
    std::vector<image::ChannelSet> out(static_cast<std::size_t>(readCount()));
    if (!program_) return out;  // a compile error renders black: nothing to read
    const auto& written = program_->function.outputs;
    const bool kernel = std::any_of(written.begin(), written.end(), [&](const std::string& c) { return channels.contains(c); });
    if (kernel)
        for (const expr::ir::SampleRef& s : program_->function.samples) {
            const int r = readOf(s.input);
            if (s.input >= 0 && r < readCount() && (r == inputCount() || s.input < graphInputs()))
                for (const std::string& c : s.channels) out[static_cast<std::size_t>(r)].insert(readChannel(c));
        }
    if (inputCount() > 0)
        for (const std::string& c : channels)
            if (std::find(written.begin(), written.end(), c) == written.end()) out[0].insert(c);  // passed through
    return out;
}

void Script::renderTileViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                                 image::ImageBuffer& out, const core::Box2i& region) const {
    if (!program_ || disabled_) return;  // compile error, or disabled without an input: black (out starts zeroed)
    if (isScatter()) {
        assert(region == out.bounds());  // whole image
        renderScatter(ctx, inputs, out);
    } else {
        renderGather(ctx, inputs, out, region);
    }
}

void Script::renderSampledViews(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                                    image::ImageBuffer& out, const core::Box2i& region, int step) const {
    if (!program_ || disabled_ || isScatter()) return;
    renderGather(ctx, inputs, out, region, step);
}

void Script::renderGather(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                              image::ImageBuffer& out, const core::Box2i& region, int step) const {
    const CallSetup call(*this, ctx, inputs);
    // The kernel computes every written channel; a render of passed-through channels only skips it.
    if (!program_->function.outputs.empty() && out.channels().contains(program_->function.outputs.front())) {
        // The full-resolution pixels of `region` (the same box when step is 1).
        const core::Box2i pixels{region.x1 * step, region.y1 * step, (region.x2 - 1) * step + 1, (region.y2 - 1) * step + 1};
        expr::execute(*program_, call.exec, pixels, out, backend_, step);
        // The clamps, on the channels the script wrote (the strip is still in cache).
        for (const std::string& name : program_->function.outputs) {
            const auto [lo, hi] = clampRange(name);
            if (lo == -kInf && hi == kInf) continue;
            const int oc = out.channels().indexOf(name);
            if (oc < 0) continue;
            for (int y = region.y1; y < region.y2; ++y) clampRow(out.row(oc, y) + (region.x1 - out.bounds().x1), region.width(), lo, hi);
        }
    }

    // Channels of A the script doesn't write: copied from A at the kernel's frame. The output
    // isn't cleared beforehand (writesEveryPixel), so whatever can't be copied is set to 0: the
    // frame isn't one the script reads, or the view doesn't cover the region.
    const std::vector<std::string> pass = passThroughChannels(ctx);
    if (pass.empty()) return;
    const image::TileView* view = nullptr;
    if (!call.inputs.empty()) {
        const expr::InputFrames& a = call.inputs[0];
        const auto f = std::find(a.frames.begin(), a.frames.end(), kernelFrame(ctx));
        if (f != a.frames.end()) view = &a.views[static_cast<std::size_t>(f - a.frames.begin())];
    }
    copyPassThrough(view, pass, out, region, step);
}

void Script::copyPassThrough(const image::TileView* view, const std::vector<std::string>& pass, image::ImageBuffer& out,
                                 const core::Box2i& region, int step) {
    if (step > 1) {  // the samples (sample i at pixel i * step), 0 outside the view
        // The samples inside the view: [sx1, sx2) x [sy1, sy2).
        const core::Box2i vb = view ? view->bounds() : core::Box2i{};
        auto firstIn = [step](int lo) { return image::floorDiv(lo + step - 1, step); };  // first i with i * step >= lo
        const core::Box2i live = view ? region.intersect({firstIn(vb.x1), firstIn(vb.y1), firstIn(vb.x2), firstIn(vb.y2)}) : core::Box2i{};
        for (const std::string& name : pass) {
            const int oc = out.channels().indexOf(name);
            if (oc < 0) continue;
            const int vc = view ? view->channelIndex(name) : -1;
            if (vc < 0 || live != region)
                for (int y = region.y1; y < region.y2; ++y) std::fill_n(out.row(oc, y) + (region.x1 - out.bounds().x1), region.width(), 0.0f);
            if (vc < 0 || live.empty()) continue;
            for (int y = live.y1; y < live.y2; ++y) {
                float* row = out.row(oc, y) - out.bounds().x1;
                // Runs of samples within one cached tile: one lookup each, then strided reads.
                for (int x = live.x1; x < live.x2;) {
                    const int px = x * step;
                    const int tileEnd = ((px >> image::kTileShift) + 1) << image::kTileShift;  // first pixel of the next tile column
                    const int end = std::min(live.x2, firstIn(tileEnd));
                    const image::TileView::Pixel p = view->pixel(px, y * step);
                    const float* from = p.planes[vc] + p.offset;
                    for (int i = 0; i < end - x; ++i) row[x + i] = from[std::size_t(i) * std::size_t(step)];
                    x = end;
                }
            }
        }
        return;
    }
    const core::Box2i live = view ? region.intersect(view->bounds()) : core::Box2i{};
    for (const std::string& name : pass) {
        const int oc = out.channels().indexOf(name);
        if (oc < 0) continue;
        const int vc = view ? view->channelIndex(name) : -1;
        if (vc < 0 || live != region)
            for (int y = region.y1; y < region.y2; ++y) std::fill_n(out.row(oc, y) + (region.x1 - out.bounds().x1), region.width(), 0.0f);
        if (vc < 0) continue;
        for (int y = live.y1; y < live.y2; ++y) {
            float* row = out.row(oc, y) - out.bounds().x1;
            // Row runs within one cached tile are contiguous: copy them whole.
            for (int x = live.x1; x < live.x2;) {
                const int end = std::min(live.x2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                const image::TileView::Pixel p = view->pixel(x, y);
                std::memcpy(row + x, p.planes[vc] + p.offset, sizeof(float) * static_cast<std::size_t>(end - x));
                x = end;
            }
        }
    }
}

// ---- one kernel for a fused chain --------------------------------------------------------------

namespace {

// How to build a merged program: a program, and the fused upstreams to merge into it in order
// (inputs > 0 first, so the others keep their indices; input 0 last).
struct FuseRecipe {
    std::shared_ptr<const expr::Program> program;
    struct Copy {  // the upstream at frame + frameOffset
        int frameOffset = 0;
        std::shared_ptr<const FuseRecipe> recipe;
        std::vector<std::pair<float, float>> clamps;  // per output of the child's merged program
        int passInput = 0;
    };
    struct Child {
        int slot = 0;
        std::vector<Copy> copies;  // the one at offset 0 first, when there is one
        std::vector<std::string> extra;
    };
    std::vector<Child> children;
};

std::shared_ptr<const expr::Program> buildFused(const FuseRecipe& r) {
    std::shared_ptr<const expr::Program> cur = r.program;
    for (const FuseRecipe::Child& c : r.children) {
        std::vector<expr::FuseCopy> copies;
        for (const FuseRecipe::Copy& k : c.copies) {
            auto up = buildFused(*k.recipe);
            if (!up) return nullptr;
            copies.push_back({k.frameOffset, {up, k.clamps, k.passInput}});
        }
        cur = expr::fuse(*cur, c.slot, copies, c.extra);
        if (!cur) return nullptr;
    }
    return cur;
}

Script::FusedKernels startMode() {
    const char* e = std::getenv("TC_FUSE_KERNELS");
    if (e && std::string_view(e) == "off") return Script::FusedKernels::Off;
    if (e && std::string_view(e) == "now") return Script::FusedKernels::Now;
    return Script::FusedKernels::Background;
}
std::atomic<Script::FusedKernels> fusedMode{startMode()};

// Merged kernels by key (the programs' keys, the slots, clamps and extra outputs), compiled on a
// thread of their own; at most kMaxEntries, the least recently used dropped.
class FusedKernelCache {
public:
    static FusedKernelCache& get() {
        static FusedKernelCache c;
        return c;
    }
    // The kernel for `key`, or null while it compiles (or if it can't be built); `recipe` builds it.
    std::shared_ptr<const expr::Program> find(const std::string& key, const std::function<std::shared_ptr<const FuseRecipe>()>& recipe,
                                              bool jit, bool now) {
        std::unique_lock lock(mutex_);
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            it->second.used = ++clock_;
            return it->second.program;  // null while queued or when it failed
        }
        Entry& e = entries_[key];
        e.used = ++clock_;
        trim();
        if (now) {
            lock.unlock();
            auto program = compile(*recipe(), key, jit);
            lock.lock();
            if (auto again = entries_.find(key); again != entries_.end()) again->second.program = program;
            return program;
        }
        queue_.push_back({key, recipe(), jit});
        if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
        cv_.notify_all();
        return nullptr;
    }
    void wait() {
        std::unique_lock lock(mutex_);
        idle_.wait(lock, [&] { return queue_.empty() && !busy_; });
    }
    int compiles() const { return compiles_.load(); }
    ~FusedKernelCache() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

private:
    static constexpr std::size_t kMaxEntries = 256;
    struct Entry {
        std::shared_ptr<const expr::Program> program;
        std::uint64_t used = 0;
    };
    struct Job {
        std::string key;
        std::shared_ptr<const FuseRecipe> recipe;
        bool jit = false;
    };
    FusedKernelCache() {
#if defined(TC_HAS_JIT)
        (void)expr::jitStats();  // the JIT engine first, so it outlives this cache's worker
#endif
    }
    std::shared_ptr<const expr::Program> compile(const FuseRecipe& recipe, const std::string& key, bool jit) {
        try {
            auto merged = buildFused(recipe);
            if (!merged) return nullptr;
            auto p = std::make_shared<expr::Program>(*merged);
            expr::finishFused(*p, key, jit);
            ++compiles_;
            return p;
        } catch (const std::exception&) {
            return nullptr;  // never merged: the chain renders node by node
        }
    }
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            Job job = std::move(queue_.front());
            queue_.pop_front();
            busy_ = true;
            lock.unlock();
            auto program = compile(*job.recipe, job.key, job.jit);
            lock.lock();
            busy_ = false;
            if (auto it = entries_.find(job.key); it != entries_.end()) it->second.program = std::move(program);
            if (queue_.empty()) idle_.notify_all();
        }
    }
    void trim() {
        while (entries_.size() > kMaxEntries) {
            auto oldest = entries_.begin();
            for (auto it = entries_.begin(); it != entries_.end(); ++it)
                if (it->second.used < oldest->second.used) oldest = it;
            entries_.erase(oldest);
        }
    }
    std::mutex mutex_;
    std::condition_variable cv_, idle_;
    std::unordered_map<std::string, Entry> entries_;
    std::deque<Job> queue_;
    std::thread worker_;
    std::uint64_t clock_ = 0;
    bool busy_ = false, stop_ = false;
    std::atomic<int> compiles_{0};
};

bool usesSize(const expr::ir::Function& f) {
    for (const expr::ir::Inst& I : f.insts)
        if (I.op == expr::ir::Op::Builtin && I.imm != int(expr::BuiltinVar::X) && I.imm != int(expr::BuiltinVar::Y) &&
            I.imm != int(expr::BuiltinVar::Frame))
            return true;
    return false;
}

void appendClamp(std::string& key, float lo, float hi) {
    key += std::isfinite(lo) ? std::to_string(lo) : std::string("-");
    key += ',';
    key += std::isfinite(hi) ? std::to_string(hi) : std::string("-");
    key += ';';
}

}  // namespace

void Script::setFusedKernels(FusedKernels mode) { fusedMode = mode; }
Script::FusedKernels Script::fusedKernels() { return fusedMode; }
void Script::waitForFusedKernels() { FusedKernelCache::get().wait(); }
int Script::fusedKernelCompiles() { return FusedKernelCache::get().compiles(); }

// A node with its fused reads merged in: what to build (recipe, key), and what a call needs.
struct Script::FusePlan {
    std::shared_ptr<FuseRecipe> recipe = std::make_shared<FuseRecipe>();
    std::string key;
    std::vector<std::string> outputs;               // of the merged program
    std::vector<std::pair<float, float>> clamps;    // per output (extras: none, already applied)
    std::vector<expr::InputFrames> inputs;          // per input of the merged program
    std::vector<std::vector<int>> frames;           // storage for inputs[i].frames
    int passInput = 0;                              // the input channels pass through from, or -1
    expr::UniformValues uniforms;
};

bool Script::describeFused(const graph::RenderContext& ctx, const graph::ViewNode::FusedReads& reads, const image::ChannelSet& needed,
                               FusePlan& plan) const {
    if (!program_ || isScatter()) return false;
    const int frame = kernelFrame(ctx);
    plan.frames = framesFor(ctx);
    const std::size_t n = plan.frames.size();
    plan.inputs.resize(n);
    std::size_t next = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (next + plan.frames[i].size() > reads.views.size()) return false;
        plan.inputs[i].views = std::span<const image::TileView>(reads.views).subspan(next, plan.frames[i].size());
        plan.inputs[i].frames = plan.frames[i];
        next += plan.frames[i].size();
    }
    if (next != reads.views.size()) return false;
    plan.inputs.resize(std::min(n, std::size_t(programInputs())));
    plan.uniforms = callUniforms(ctx);
    plan.recipe->program = program_;
    plan.key = program_->key;
    plan.key += "|clamps ";
    plan.outputs = program_->function.outputs;
    for (const std::string& c : plan.outputs) {
        plan.clamps.push_back(clampRange(c));
        appendClamp(plan.key, plan.clamps.back().first, plan.clamps.back().second);
    }
    plan.passInput = firstInput() && programInputs() > 0 ? 0 : -1;

    // The fused inputs: read (if at all) only at the pixel, at frames frame + c; every frame of
    // such an input fused (a copy of the upstream per frame).
    struct Fused {
        int input;
        std::vector<std::pair<int, std::size_t>> reads;  // (frame offset, read index), offset 0 first
    };
    std::vector<Fused> fused;
    next = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t count = plan.frames[i].size();
        std::size_t nodes = 0;
        for (std::size_t k = 0; k < count; ++k) nodes += reads.nodes[next + k] != nullptr;
        if (nodes > 0) {
            if (nodes != count || i >= plan.inputs.size()) return false;
            const expr::InputAccess& a = program_->access[i];
            if (a.read && (!a.roiBounded || a.dxMin || a.dxMax || a.dyMin || a.dyMax || !a.framesBounded || !a.frameRefs.empty())) return false;
            Fused f{static_cast<int>(i), {}};
            for (std::size_t k = 0; k < count; ++k) {
                const int offset = plan.frames[i][k] - frame;
                if (a.read && offset != 0 && std::find(a.frameOffsets.begin(), a.frameOffsets.end(), offset) == a.frameOffsets.end()) return false;
                f.reads.emplace_back(offset, next + k);
            }
            std::stable_sort(f.reads.begin(), f.reads.end(), [](const auto& a, const auto& b) { return (a.first == 0) > (b.first == 0); });
            if (i == 0 && f.reads.front().first != 0) return false;  // channels pass through from frame + 0
            fused.push_back(std::move(f));
        }
        next += count;
    }
    if (fused.empty()) return true;
    std::stable_sort(fused.begin(), fused.end(), [](const Fused& a, const Fused& b) { return (a.input == 0) < (b.input == 0); });
    const core::Box2i rod = getRegionOfDefinition(ctx), format = getFormat(ctx);
    for (const Fused& f : fused) {
        const int input = f.input;
        // What this node takes from it: what its reads name, and (input 0) what it passes through.
        image::ChannelSet want;
        for (const expr::ir::SampleRef& s : program_->function.samples)
            if (s.input == input)
                for (const std::string& c : s.channels) want.insert(c);
        const auto& written = program_->function.outputs;
        if (input == 0)
            for (const std::string& c : needed)
                if (std::find(written.begin(), written.end(), c) == written.end()) want.insert(c);
        FuseRecipe::Child c;
        c.slot = input;
        plan.key += "|fuse " + std::to_string(input);
        std::vector<expr::InputFrames> copyInputs;
        for (std::size_t j = 0; j < f.reads.size(); ++j) {
            const auto [offset, k] = f.reads[j];
            const auto* child = dynamic_cast<const Script*>(reads.nodes[k]);
            if (!child) return false;
            const graph::RenderContext& cctx = reads.ctxs[k];
            if (child->kernelFrame(cctx) != frame + offset) return false;
            FusePlan sub;
            // Only the copy at the reader's frame gives the passed-through channels.
            image::ChannelSet wantHere = want;
            if (offset != 0) {
                wantHere = {};
                for (const expr::ir::SampleRef& s : program_->function.samples)
                    if (s.input == input)
                        for (const std::string& ch : s.channels) wantHere.insert(ch);
            }
            if (!child->describeFused(cctx, reads.inputs[k], wantHere, sub)) return false;
            // Its width / height / format must be this node's (they aren't passed apart).
            if (usesSize(child->program_->function) && (child->getRegionOfDefinition(cctx) != rod || child->getFormat(cctx) != format))
                return false;
            FuseRecipe::Copy copy;
            copy.frameOffset = offset;
            copy.recipe = sub.recipe;
            copy.clamps = sub.clamps;
            copy.passInput = sub.passInput;
            if (input == 0 && j == 0)
                for (const std::string& ch : needed)
                    if (std::find(written.begin(), written.end(), ch) == written.end() &&
                        std::find(sub.outputs.begin(), sub.outputs.end(), ch) != sub.outputs.end())
                        c.extra.push_back(ch);
            plan.key += " at " + std::to_string(offset) + " pass " + std::to_string(sub.passInput) + " {" + sub.key + "}";
            for (auto& u : sub.uniforms) plan.uniforms.push_back(std::move(u));
            if (input == 0 && j == 0) plan.passInput = sub.passInput;
            copyInputs.insert(copyInputs.end(), sub.inputs.begin(), sub.inputs.end());
            // The frame lists the spans point to: keep them alive with the plan.
            for (auto& fl : sub.frames) plan.frames.push_back(std::move(fl));
            c.copies.push_back(std::move(copy));
        }
        plan.key += " extra ";
        for (const std::string& ch : c.extra) plan.key += ch + ",";
        if (input == 0) {
            copyInputs.insert(copyInputs.end(), plan.inputs.begin() + 1, plan.inputs.end());
            plan.inputs = std::move(copyInputs);
            for (const std::string& ch : c.extra) {
                plan.outputs.push_back(ch);
                plan.clamps.emplace_back(-kInf, kInf);
            }
        } else {
            plan.inputs.insert(plan.inputs.end(), copyInputs.begin(), copyInputs.end());
        }
        plan.recipe->children.push_back(std::move(c));
    }
    return true;
}

// What a tile's strips share when they run a merged kernel (prepareFused).
struct Script::FusedCall {
    FusePlan plan;
    std::shared_ptr<const expr::Program> merged;
    std::unique_ptr<CallSetup> call;
    std::vector<std::string> pass;  // channels nothing in the chain writes
    const image::TileView* passView = nullptr;  // where they pass through from (null: 0)
};

std::shared_ptr<const void> Script::prepareFused(const graph::RenderContext& ctx, const graph::ViewNode::FusedReads& reads,
                                                     const image::ChannelSet& channels, int) const {
    if (readsOwnOutputs()) return nullptr;  // its values aren't part of a merged kernel
    const FusedKernels mode = fusedMode;
    if (mode == FusedKernels::Off || !program_ || disabled_ || channelReads_ || isScatter() || program_->feedback >= 0 || program_->function.outputs.empty() ||
        !channels.contains(program_->function.outputs.front()))
        return nullptr;
    auto f = std::make_shared<FusedCall>();
    FusePlan& plan = f->plan;
    if (!describeFused(ctx, reads, channels, plan) || plan.recipe->children.empty()) return nullptr;
    const bool jit = program_->jit != nullptr;
    const auto recipe = plan.recipe;
    f->merged = FusedKernelCache::get().find(plan.key + (jit ? "|jit" : "|interp"), [&] { return recipe; }, jit, mode == FusedKernels::Now);
    if (!f->merged) return nullptr;
    f->call = std::make_unique<CallSetup>(*this, ctx, reads.views);
    f->call->exec.inputs = plan.inputs;
    f->call->exec.uniforms = &plan.uniforms;
    for (const std::string& c : passThroughChannels(ctx))
        if (std::find(plan.outputs.begin(), plan.outputs.end(), c) == plan.outputs.end()) f->pass.push_back(c);
    if (plan.passInput >= 0 && static_cast<std::size_t>(plan.passInput) < plan.inputs.size()) {
        const expr::InputFrames& a = plan.inputs[static_cast<std::size_t>(plan.passInput)];
        const auto it = std::find(a.frames.begin(), a.frames.end(), kernelFrame(ctx));
        if (it != a.frames.end()) f->passView = &a.views[static_cast<std::size_t>(it - a.frames.begin())];
    }
    return f;
}

void Script::renderFused(const graph::RenderContext&, const void* prepared, image::ImageBuffer& out, const core::Box2i& region,
                             int step) const {
    const auto& f = *static_cast<const FusedCall*>(prepared);
    const core::Box2i pixels{region.x1 * step, region.y1 * step, (region.x2 - 1) * step + 1, (region.y2 - 1) * step + 1};
    expr::execute(*f.merged, f.call->exec, pixels, out, backend_, step);
    for (const std::string& name : program_->function.outputs) {
        const auto [lo, hi] = clampRange(name);
        if (lo == -kInf && hi == kInf) continue;
        const int oc = out.channels().indexOf(name);
        if (oc < 0) continue;
        for (int y = region.y1; y < region.y2; ++y) clampRow(out.row(oc, y) + (region.x1 - out.bounds().x1), region.width(), lo, hi);
    }
    if (!f.pass.empty()) copyPassThrough(f.passView, f.pass, out, region, step);
}

void Script::renderScatter(const graph::RenderContext& ctx, std::span<const image::TileView> inputs,
                               image::ImageBuffer& out) const {
    const core::Box2i& box = out.bounds();  // the whole RoD (rendersWholeImage)
    if (box.empty()) return;
    // Row bands, on the evaluator's threads when it has several (one thread: the serial path of
    // executeSplat, same result without the recording overhead).
    const bool threaded = render::detail::currentConcurrency() > 1;
    auto forRows = [&](const std::function<void(int y1, int y2)>& body) {
        constexpr int kRows = 16;
        const int bands = (box.height() + kRows - 1) / kRows;
        render::detail::parallelFor(bands, [&](int b) {
            ctx.throwIfCancelled();
            body(box.y1 + b * kRows, std::min(box.y1 + (b + 1) * kRows, box.y2));
        });
    };

    const CallSetup call(*this, ctx, inputs);
    const core::Box2i source = firstInput() ? firstInput()->getRegionOfDefinition(ctx) : core::Box2i{};
    // The channels each write adds: the script's out channels, then the source's other channels
    // (pass channels, read at the source pixel from flat copies of the first input).
    const std::vector<std::string>& values = program_->function.outputs;
    std::vector<std::string> pass;  // the pass channels the output holds (the rest are neither copied nor read)
    for (const std::string& c : passThroughChannels(ctx))
        if (out.channels().contains(c)) pass.push_back(c);
    const std::size_t nch = values.size() + pass.size();
    if (static_cast<int>(nch) > expr::kMaxSplatChannels)
        throw std::runtime_error("Script: a scatter adds at most " + std::to_string(expr::kMaxSplatChannels) + " channels, this one " +
                                 std::to_string(nch));
    const image::TileView* view = nullptr;
    if (!call.inputs.empty()) {
        const expr::InputFrames& a = call.inputs[0];
        const auto f = std::find(a.frames.begin(), a.frames.end(), kernelFrame(ctx));
        if (f != a.frames.end()) view = &a.views[static_cast<std::size_t>(f - a.frames.begin())];
    }
    const std::size_t sw = static_cast<std::size_t>(source.width()), sn = static_cast<std::size_t>(std::max<std::int64_t>(source.area(), 0));
    std::unique_ptr<float[]> passBuf(pass.empty() ? nullptr : new float[sn * pass.size()]);

    // Accumulators: one double plane per channel plus the weight over the output (and the nearest
    // depth for depth-tested writes), allocated uninitialised and cleared in parallel: ~100 MB for
    // rgba at 2K.
    const std::size_t w = static_cast<std::size_t>(box.width());
    const std::size_t n = static_cast<std::size_t>(box.area());
    const bool depth = program_->splatUsesDepth;
    // Planes np apart, not n: image areas are often multiples of 512 pixels, so n doubles is a
    // multiple of 4 KB and every pixel's read-modify-writes of the channels and the weight shared
    // their low 12 address bits (4K aliasing: false store-to-load dependencies, cache-set
    // conflicts). 2026-11-29, 2K translate scatter on 1 thread: 1170 -> 123 ms.
    // Threaded renders need none: executeSplat accumulates each block in a buffer of its own and
    // hands it to resolve (2026-12-10).
    const std::size_t np = n + 72;
    std::unique_ptr<double[]> acc(threaded ? nullptr : new double[np * (nch + 1)]);
    std::unique_ptr<double[]> zNear(depth && !threaded ? new double[n] : nullptr);
    if (!threaded)
        for (std::size_t c = 0; c <= nch; ++c) std::fill(acc.get() + c * np, acc.get() + c * np + n, 0.0);
    // The pass channels' copies, rows in parallel (0 where the source view has no such channel).
    if (!pass.empty() && sn > 0) {
        constexpr int kRows = 16;
        const int bands = (source.height() + kRows - 1) / kRows;
        render::detail::parallelFor(bands, [&](int bi) {
            ctx.throwIfCancelled();
            for (int y = source.y1 + bi * kRows; y < std::min(source.y2, source.y1 + (bi + 1) * kRows); ++y)
                for (std::size_t k = 0; k < pass.size(); ++k) {
                    float* row = passBuf.get() + k * sn + static_cast<std::size_t>(y - source.y1) * sw;
                    const int vc = view ? view->channelIndex(pass[k]) : -1;
                    for (int x = source.x1; x < source.x2; ++x) row[x - source.x1] = vc < 0 ? 0.0f : view->at(vc, x, y);
                }
        });
    }
    expr::SplatTarget target;
    target.box = box;
    target.stride = box.width();
    target.numValues = static_cast<int>(values.size());
    for (std::size_t c = 0; c < nch; ++c) target.planes.push_back(threaded ? nullptr : acc.get() + c * np);
    target.weight = threaded ? nullptr : acc.get() + nch * np;
    for (std::size_t k = 0; k < pass.size(); ++k) target.passPlanes.push_back(passBuf.get() + k * sn);
    target.passBox = source;
    target.passStride = source.width();
    target.zNear = zNear.get();  // executeSplat resets it
    target.depthTolerance = depthTolerance_;

    // Resolve: accumulators of a box (pointers at its corner) into out.
    std::vector<int> outCh(nch);
    for (std::size_t c = 0; c < nch; ++c) outCh[c] = out.channels().indexOf(c < values.size() ? values[c] : pass[c - values.size()]);
    const int ow = out.channels().indexOf("write.weight"), oz = out.channels().indexOf("write.depth");
    auto resolve = [&](const expr::SplatTarget::Block& b) {
        const std::size_t bw = static_cast<std::size_t>(b.box.width());
        for (int y = b.box.y1; y < b.box.y2; ++y) {
            const std::int64_t row = std::int64_t(y - b.box.y1) * b.stride;
            const double* wt = b.weight + row;
            const std::size_t ox = static_cast<std::size_t>(b.box.x1 - box.x1);
            for (std::size_t c = 0; c < nch; ++c) {
                if (outCh[c] < 0) continue;
                const double* v = b.planes[c] + row;
                float* o = out.row(outCh[c], y) + ox;
                for (std::size_t x = 0; x < bw; ++x)
                    // Normalised: only where the weights add up to something (negative lobes can cancel).
                    o[x] = mode_ == Mode::Additive ? float(v[x]) : (std::fabs(wt[x]) > 1e-6 ? float(v[x] / wt[x]) : 0.0f);
                if (c < values.size()) {  // the clamps apply to the script's channels (by name: rgba)
                    const auto [lo, hi] = clampRange(values[c]);
                    if (lo != -kInf || hi != kInf) clampRow(o, static_cast<int>(bw), lo, hi);
                }
            }
            if (ow >= 0) {
                float* o = out.row(ow, y) + ox;
                for (std::size_t x = 0; x < bw; ++x) o[x] = float(wt[x]);
            }
            if (oz >= 0) {
                float* o = out.row(oz, y) + ox;
                for (std::size_t x = 0; x < bw; ++x) o[x] = b.zNear ? float(b.zNear[row + std::int64_t(x)]) : std::numeric_limits<float>::infinity();
            }
        }
    };

    expr::ParallelFor parallel;
    // Every record and replay item checks for cancellation first (the serial path can't stop).
    if (threaded) {
        parallel = [&ctx](int count, const std::function<void(int)>& body) {
            render::detail::parallelFor(count, [&](int i) {
                ctx.throwIfCancelled();
                body(i);
            });
        };
        target.resolve = resolve;
    }
    expr::executeSplat(*program_, call.exec, source, target, backend_, parallel, [&ctx] { ctx.throwIfCancelled(); });
    if (threaded) return;

    // The serial path's accumulators, resolved in row bands.
    forRows([&](int y1, int y2) {
        const std::int64_t row = std::int64_t(y1 - box.y1) * std::int64_t(w);
        std::vector<const double*> planes(nch);
        for (std::size_t c = 0; c < nch; ++c) planes[c] = target.planes[c] + row;
        resolve(expr::SplatTarget::Block{core::Box2i{box.x1, y1, box.x2, y2}, planes.data(), target.weight + row,
                                         depth ? zNear.get() + row : nullptr, std::int64_t(w)});
    });
}

}  // namespace tc::nodes
