#include "tc/graph/knob.h"

#include "tc/core/edit_epoch.h"

#include "tc/graph/dependencies.h"
#include "tc/graph/graph.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>

namespace tc::graph {

Knob::Knob(std::string name, KnobKind kind, std::vector<double> defaults)
    : name_(std::move(name)), kind_(kind), defaults_(std::move(defaults)), constants_(defaults_), curves_(defaults_.size()),
      exprText_(defaults_.size()), expr_(defaults_.size()) {
    if (kind_ == KnobKind::Path) {
        if (defaults_.size() % kPathComponents != 0) throw std::invalid_argument("knob '" + name_ + "': a path has " + std::to_string(kPathComponents) + " numbers per point");
        smooth_.assign(defaults_.size() / kPathComponents, true);
        if (!defaults_.empty()) shapes_ = {{static_cast<int>(defaults_.size() / kPathComponents), false}};
    }
}

namespace {
void requirePath(const Knob& k) {
    if (k.kind() != KnobKind::Path) throw std::logic_error("knob '" + k.name() + "' isn't a path");
}
}  // namespace

void Knob::insertPathPoint(int index, std::span<const double> point, bool newShape) {
    core::bumpEditEpoch();
    requirePath(*this);
    if (point.size() != static_cast<std::size_t>(kPathComponents)) throw std::invalid_argument("knob '" + name_ + "': a point has " + std::to_string(kPathComponents) + " numbers");
    if (index < 0 || index > pathPoints()) throw std::out_of_range("knob '" + name_ + "' has no point " + std::to_string(index));
    const auto at = static_cast<std::ptrdiff_t>(index) * kPathComponents;
    constants_.insert(constants_.begin() + at, point.begin(), point.end());
    curves_.insert(curves_.begin() + at, kPathComponents, Curve{});
    exprText_.insert(exprText_.begin() + at, kPathComponents, std::string{});
    expr_.insert(expr_.begin() + at, kPathComponents, nullptr);
    smooth_.insert(smooth_.begin() + index, true);
    const int total = pathPoints() - 1;  // before this point
    if (shapes_.empty()) {
        shapes_.push_back({1, false});
    } else if (newShape) {
        if (index == total) {
            shapes_.push_back({1, false});
        } else {
            const int s = shapeOf(index), start = shapeStart(s);
            if (index == start) {
                shapes_.insert(shapes_.begin() + s, PathShape{1, false});
            } else {  // split: the points from index on move to the new shape
                const int after = shapes_[std::size_t(s)].points - (index - start);
                shapes_[std::size_t(s)].points = index - start;
                shapes_.insert(shapes_.begin() + s + 1, PathShape{after + 1, false});
            }
        }
    } else {
        ++shapes_[std::size_t(index == 0 ? 0 : shapeOf(index - 1))].points;
    }
}

int Knob::shapeOf(int point) const {
    int start = 0;
    for (std::size_t s = 0; s < shapes_.size(); ++s) {
        start += shapes_[s].points;
        if (point < start) return static_cast<int>(s);
    }
    throw std::out_of_range("knob '" + name_ + "' has no point " + std::to_string(point));
}

int Knob::shapeStart(int shape) const {
    int start = 0;
    for (int s = 0; s < shape; ++s) start += shapes_.at(std::size_t(s)).points;
    return start;
}

void Knob::setShapes(std::vector<PathShape> shapes) {
    core::bumpEditEpoch();
    requirePath(*this);
    shapes.erase(std::remove_if(shapes.begin(), shapes.end(), [](const PathShape& s) { return s.points <= 0; }), shapes.end());
    int total = 0;
    for (const PathShape& s : shapes) total += s.points;
    if (total != pathPoints())
        throw std::invalid_argument("knob '" + name_ + "': the shapes hold " + std::to_string(total) + " points, the path has " +
                                    std::to_string(pathPoints()));
    shapes_ = std::move(shapes);
}

bool Knob::closed(int shape) const {
    return shape >= 0 && static_cast<std::size_t>(shape) < shapes_.size() && shapes_[std::size_t(shape)].closed;
}

void Knob::removePathPoint(int index) {
    core::bumpEditEpoch();
    requirePath(*this);
    if (index < 0 || index >= pathPoints()) throw std::out_of_range("knob '" + name_ + "' has no point " + std::to_string(index));
    const auto at = static_cast<std::ptrdiff_t>(index) * kPathComponents;
    constants_.erase(constants_.begin() + at, constants_.begin() + at + kPathComponents);
    curves_.erase(curves_.begin() + at, curves_.begin() + at + kPathComponents);
    exprText_.erase(exprText_.begin() + at, exprText_.begin() + at + kPathComponents);
    expr_.erase(expr_.begin() + at, expr_.begin() + at + kPathComponents);
    smooth_.erase(smooth_.begin() + index);
    const int s = shapeOf(index);
    if (--shapes_[std::size_t(s)].points == 0) shapes_.erase(shapes_.begin() + s);
}

void Knob::setClosed(bool closed) {
    core::bumpEditEpoch();
    requirePath(*this);
    for (PathShape& s : shapes_) s.closed = closed;
}

void Knob::setClosed(int shape, bool closed) {
    core::bumpEditEpoch();
    requirePath(*this);
    shapes_.at(static_cast<std::size_t>(shape)).closed = closed;
}

void Knob::setSmooth(int point, bool smooth) {
    core::bumpEditEpoch();
    requirePath(*this);
    smooth_.at(static_cast<std::size_t>(point)) = smooth;
}

std::vector<double> Knob::keyFrames() const {
    std::vector<double> frames;
    for (const Curve& c : curves_)
        for (const Key& k : c.keys()) frames.push_back(k.frame);
    std::sort(frames.begin(), frames.end());
    frames.erase(std::unique(frames.begin(), frames.end()), frames.end());
    return frames;
}

std::string Knob::setExpression(int i, const std::string& text) {
    core::bumpEditEpoch();
    const std::size_t k = static_cast<std::size_t>(i);
    if (k >= exprText_.size()) throw std::out_of_range("knob '" + name_ + "' has no component " + std::to_string(i));
    if (text.find_first_not_of(" \t\n") == std::string::npos) {
        exprText_[k].clear();
        expr_[k].reset();
        return {};
    }
    std::string error;
    auto e = KnobExpr::parse(text, error);
    if (!e) return error;
    exprText_[k] = text;
    expr_[k] = std::make_shared<const KnobExpr>(std::move(*e));
    return {};
}

namespace {
thread_local int exprDepth = 0;  // references followed (a cycle the checks missed ends here)
struct DepthScope {  // also when evaluating throws (a failed measurement)
    int before = exprDepth;
    explicit DepthScope(int depth) { exprDepth = depth; }
    ~DepthScope() { exprDepth = before; }
};
}

bool Knob::hasExpression() const {
    return !linkText_.empty() || std::any_of(expr_.begin(), expr_.end(), [](const auto& e) { return e != nullptr; });
}

std::string Knob::setTextLink(const std::string& text) {
    core::bumpEditEpoch();
    if (kind_ != KnobKind::Text) return "'" + name_ + "' isn't text: its expressions are per component";
    const auto b = text.find_first_not_of(" \t\n");
    if (b == std::string::npos) {
        linkText_.clear(), linkNode_.clear(), linkKnob_.clear();
        return {};
    }
    const std::string t = text.substr(b, text.find_last_not_of(" \t\n") - b + 1);
    auto ident = [](const std::string& s) {
        if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
        return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
    };
    const auto dot = t.find('.');
    const std::string node = dot == std::string::npos ? std::string() : t.substr(0, dot);
    const std::string knob = dot == std::string::npos ? t : t.substr(dot + 1);
    if ((dot != std::string::npos && !ident(node)) || !ident(knob))
        return "a text param links to another one by name: 'Node.param' (or 'param' on this node)";
    linkText_ = t, linkNode_ = node, linkKnob_ = knob;
    return {};
}

std::string Knob::textValue() const {
    if (linkText_.empty() || !owner_ || !owner_->graph() || exprDepth > 32) return text_;
    const Node* n = linkNode_.empty() ? owner_ : owner_->graph()->find(linkNode_);
    const Knob* k = n ? n->findKnob(linkKnob_) : nullptr;
    if (!k || k->kind() != KnobKind::Text || k == this) return text_;  // doesn't resolve: its own text
    ++exprDepth;
    std::string v = k->textValue();
    --exprDepth;
    return v.empty() ? k->defaultText() : v;  // empty: that param's default
}

bool Knob::renameNode(const std::string& from, const std::string& to) {
    core::bumpEditEpoch();
    bool changed = false;
    if (!linkNode_.empty() && linkNode_ == from) {
        setTextLink(to + "." + linkKnob_);
        changed = true;
    }
    for (std::size_t k = 0; k < exprText_.size(); ++k) {
        if (!expr_[k]) continue;
        const auto& refs = expr_[k]->refs();
        if (std::none_of(refs.begin(), refs.end(), [&](const KnobExpr::Ref& r) { return r.node == from; })) continue;
        setExpression(static_cast<int>(k), KnobExpr::renameNode(exprText_[k], from, to));
        changed = true;
    }
    return changed;
}


double Knob::raw(double frame, int i, const RenderContext* ctx, bool* unknown) const {
    const Curve& c = curves_[static_cast<std::size_t>(i)];
    const double v = c.empty() ? constants_[static_cast<std::size_t>(i)] : c.value(frame);
    const KnobExpr* e = expr_[static_cast<std::size_t>(i)].get();
    if (!e || !owner_ || !owner_->graph() || exprDepth > 32) return v;
    const DepthScope depth(exprDepth + 1);
    const auto r = e->evaluate(frame, i, [&](const KnobExpr::Ref& ref, int component, double f) { return refValue(ref, component, i, f, ctx, unknown); });
    return r ? *r : v;  // a reference that doesn't resolve: the knob's own value
}

namespace {
// The component of output `o` a reference in component `self`'s expression reads, -1 for none: a
// single value drives any component.
int outputComponent(const KnobExpr::Ref& ref, int self, const NodeOutput& o) {
    const int c = ref.component >= 0 ? ref.component : o.components == 1 ? 0 : self;
    return c < o.components ? c : -1;
}
}  // namespace

// What reference `ref` of component `self`'s expression reads for `component` at frame f.
std::optional<double> Knob::refValue(const KnobExpr::Ref& ref, int component, int self, double f, const RenderContext* ctx, bool* unknown) const {
    // A frame is chosen before anything renders, so never by a measured value.
    if (ref.choosesFrame) ctx = nullptr;
    const Node* n = ref.node.empty() ? owner_ : owner_->graph()->find(ref.node);  // a bare param: this node's
    if (!n) return std::nullopt;
    const int c = ref.component >= 0 ? ref.component : component;
    if (const Knob* k = n->findKnob(ref.knob)) {
        if (c < 0 || c >= k->components()) return std::nullopt;
        return k->read(k->raw(f, c, ctx, unknown));
    }
    const NodeOutput* o = findOutput(*n, ref.knob);
    const int oc = o ? outputComponent(ref, self, *o) : -1;
    if (oc < 0 || !ctx || !ctx->measures || !outputResolves(*owner_, *this, self, *n)) return std::nullopt;
    RenderContext at = *ctx;
    at.frame = f;
    const DepthScope fresh(0);  // measuring renders on this thread too: its knobs count from 0
    const auto values = ctx->measures->values(*n, at);
    if (!values) {
        if (unknown) *unknown = true;
        return std::nullopt;
    }
    return values->at(static_cast<std::size_t>(o->first + oc));
}

bool Knob::reachesOutput(int i) const {
    return expr_.at(static_cast<std::size_t>(i)) && owner_ && graph::reachesOutput(*owner_, *this, i);
}

void Knob::hashValue(core::Hasher& h, double frame, int i, const RenderContext& ctx) const {
    if (!reachesOutput(i) || exprDepth > 32) {
        h.add(value(frame, i));
        return;
    }
    const DepthScope depth(exprDepth + 1);
    h.add("measured").add(baseValue(frame, i)).add(std::string_view(exprText_[static_cast<std::size_t>(i)])).add(frame).add(i);
    const KnobExpr& e = *expr_[static_cast<std::size_t>(i)];
    const auto frames = e.refFrames(frame, i, [&](const KnobExpr::Ref& ref, int component, double f) { return refValue(ref, component, i, f, nullptr, nullptr); });
    for (std::size_t r = 0; r < e.refs().size(); ++r) {
        const KnobExpr::Ref& ref = e.refs()[r];
        if (!frames[r]) {  // no such frame: the reference gives nothing
            h.add("none");
            continue;
        }
        const Node* n = ref.node.empty() ? owner_ : owner_->graph() ? owner_->graph()->find(ref.node) : nullptr;
        const Knob* k = n ? n->findKnob(ref.knob) : nullptr;
        const int c = ref.component >= 0 ? ref.component : i;
        const NodeOutput* o = n && !k ? findOutput(*n, ref.knob) : nullptr;
        if (k && c >= 0 && c < k->components()) {
            if (ref.choosesFrame) h.add(k->value(*frames[r], c));
            else k->hashValue(h, *frames[r], c, ctx);
        } else if (const int oc = o ? outputComponent(ref, i, *o) : -1; oc >= 0 && ctx.measures && !ref.choosesFrame && outputResolves(*owner_, *this, i, *n)) {
            RenderContext at = ctx;
            at.frame = *frames[r];
            const DepthScope fresh(0);
            h.add("output").add(o->first + oc).add(ctx.measures->key(*n, at));
        } else {
            h.add("none");
        }
    }
}

void Knob::setValue(int i, double v) {
    core::bumpEditEpoch();
    constants_.at(static_cast<std::size_t>(i)) = v;
    curves_[static_cast<std::size_t>(i)].clear();
}

void Knob::setValues(std::span<const double> values) {
    if (values.size() != constants_.size())
        throw std::invalid_argument("knob '" + name_ + "' has " + std::to_string(constants_.size()) + " values, got " +
                                    std::to_string(values.size()));
    for (std::size_t i = 0; i < values.size(); ++i) setValue(static_cast<int>(i), values[i]);
}

void Knob::setKey(double frame, int i, double v, Interp interp) {
    core::bumpEditEpoch();
    if (!std::isfinite(frame)) throw std::invalid_argument("knob '" + name_ + "': a key needs a finite frame");
    curves_.at(static_cast<std::size_t>(i)).setKey(frame, v, interp);
}

void Knob::setKey(int i, const Key& key) {
    core::bumpEditEpoch();
    if (!std::isfinite(key.frame)) throw std::invalid_argument("knob '" + name_ + "': a key needs a finite frame");
    if (key.userSlope && !(std::isfinite(key.slopeIn) && std::isfinite(key.slopeOut)))
        throw std::invalid_argument("knob '" + name_ + "': slopes must be finite");
    curves_.at(static_cast<std::size_t>(i)).setKey(key);
}

bool Knob::setSlopes(double frame, int i, double in, double out, bool broken) {
    core::bumpEditEpoch();
    if (!std::isfinite(in) || (broken && !std::isfinite(out))) throw std::invalid_argument("knob '" + name_ + "': slopes must be finite");
    return curves_.at(static_cast<std::size_t>(i)).setSlopes(frame, in, out, broken);
}

bool Knob::setAutoSlopes(double frame, int i) {
    core::bumpEditEpoch();
    return curves_.at(static_cast<std::size_t>(i)).setAutoSlopes(frame); }

void Knob::setKeys(double frame, std::span<const double> values, Interp interp) {
    core::bumpEditEpoch();
    if (values.size() != constants_.size())
        throw std::invalid_argument("knob '" + name_ + "' has " + std::to_string(constants_.size()) + " values, got " +
                                    std::to_string(values.size()));
    for (std::size_t i = 0; i < values.size(); ++i) setKey(frame, static_cast<int>(i), values[i], interp);
}

bool Knob::removeKey(double frame, int i) {
    core::bumpEditEpoch();
    return curves_.at(static_cast<std::size_t>(i)).removeKey(frame); }

void Knob::reset() {
    core::bumpEditEpoch();
    text_ = defaultText_;
    linkText_.clear(), linkNode_.clear(), linkKnob_.clear();
    constants_ = defaults_;
    curves_.assign(defaults_.size(), Curve{});
    exprText_.assign(defaults_.size(), std::string{});
    expr_.assign(defaults_.size(), nullptr);
    if (kind_ == KnobKind::Path) {
        shapes_.clear();
        if (!defaults_.empty()) shapes_ = {{static_cast<int>(defaults_.size() / kPathComponents), false}};
        smooth_.assign(defaults_.size() / kPathComponents, true);
    }
}

bool Knob::animated() const {
    return std::any_of(curves_.begin(), curves_.end(), [](const Curve& c) { return !c.empty(); });
}

bool Knob::isDefault() const {
    return !animated() && !hasExpression() && constants_ == defaults_ && text_ == defaultText_ &&
           (shapes_.size() <= 1 && !closed(0));
}

double Knob::read(double v) const {
    if (kind_ == KnobKind::Real || kind_ == KnobKind::Path) return v;
    if (std::isnan(v)) return 0.0;
    double r = std::round(std::clamp(v, -2147483648.0, 2147483647.0));
    if (!hints_.choices.empty()) r = std::clamp(r, 0.0, static_cast<double>(hints_.choices.size() - 1));
    return kind_ == KnobKind::Bool ? (r != 0.0 ? 1.0 : 0.0) : r;
}

double Knob::value(double frame, int i, const RenderContext* ctx) const {
    (void)curves_.at(static_cast<std::size_t>(i));  // range check
    return read(raw(frame, i, ctx, nullptr));
}

std::optional<double> Knob::knownValue(double frame, int i, const RenderContext& ctx) const {
    (void)curves_.at(static_cast<std::size_t>(i));
    bool unknown = false;
    const double v = read(raw(frame, i, &ctx, &unknown));
    return unknown ? std::nullopt : std::optional<double>(v);
}

double Knob::baseValue(double frame, int i) const {
    const Curve& c = curves_.at(static_cast<std::size_t>(i));
    return read(c.empty() ? constants_[static_cast<std::size_t>(i)] : c.value(frame));
}

void Knob::values(double frame, std::span<double> out, const RenderContext* ctx) const {
    if (out.size() != constants_.size()) throw std::invalid_argument("Knob::values: wrong output size");
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = read(raw(frame, static_cast<int>(i), ctx, nullptr));
}

}  // namespace tc::graph
