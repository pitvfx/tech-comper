#include "tc/graph/knob.h"

#include "tc/graph/graph.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace tc::graph {

Knob::Knob(std::string name, KnobKind kind, std::vector<double> defaults)
    : name_(std::move(name)), kind_(kind), defaults_(std::move(defaults)), constants_(defaults_), curves_(defaults_.size()),
      exprText_(defaults_.size()), expr_(defaults_.size()) {
    if (kind_ == KnobKind::Path) {
        if (defaults_.size() % kPathComponents != 0) throw std::invalid_argument("knob '" + name_ + "': a path has " + std::to_string(kPathComponents) + " numbers per point");
        smooth_.assign(defaults_.size() / kPathComponents, true);
    }
}

namespace {
void requirePath(const Knob& k) {
    if (k.kind() != KnobKind::Path) throw std::logic_error("knob '" + k.name() + "' isn't a path");
}
}  // namespace

void Knob::insertPathPoint(int index, std::span<const double> point) {
    requirePath(*this);
    if (point.size() != static_cast<std::size_t>(kPathComponents)) throw std::invalid_argument("knob '" + name_ + "': a point has " + std::to_string(kPathComponents) + " numbers");
    if (index < 0 || index > pathPoints()) throw std::out_of_range("knob '" + name_ + "' has no point " + std::to_string(index));
    const auto at = static_cast<std::ptrdiff_t>(index) * kPathComponents;
    constants_.insert(constants_.begin() + at, point.begin(), point.end());
    curves_.insert(curves_.begin() + at, kPathComponents, Curve{});
    exprText_.insert(exprText_.begin() + at, kPathComponents, std::string{});
    expr_.insert(expr_.begin() + at, kPathComponents, nullptr);
    smooth_.insert(smooth_.begin() + index, true);
}

void Knob::removePathPoint(int index) {
    requirePath(*this);
    if (index < 0 || index >= pathPoints()) throw std::out_of_range("knob '" + name_ + "' has no point " + std::to_string(index));
    const auto at = static_cast<std::ptrdiff_t>(index) * kPathComponents;
    constants_.erase(constants_.begin() + at, constants_.begin() + at + kPathComponents);
    curves_.erase(curves_.begin() + at, curves_.begin() + at + kPathComponents);
    exprText_.erase(exprText_.begin() + at, exprText_.begin() + at + kPathComponents);
    expr_.erase(expr_.begin() + at, expr_.begin() + at + kPathComponents);
    smooth_.erase(smooth_.begin() + index);
}

void Knob::setClosed(bool closed) {
    requirePath(*this);
    closed_ = closed;
}

void Knob::setSmooth(int point, bool smooth) {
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

bool Knob::hasExpression() const {
    return std::any_of(expr_.begin(), expr_.end(), [](const auto& e) { return e != nullptr; });
}

bool Knob::renameNode(const std::string& from, const std::string& to) {
    bool changed = false;
    for (std::size_t k = 0; k < exprText_.size(); ++k) {
        if (!expr_[k]) continue;
        const auto& refs = expr_[k]->refs();
        if (std::none_of(refs.begin(), refs.end(), [&](const KnobExpr::Ref& r) { return r.node == from; })) continue;
        setExpression(static_cast<int>(k), KnobExpr::renameNode(exprText_[k], from, to));
        changed = true;
    }
    return changed;
}

namespace {
thread_local int exprDepth = 0;  // references followed (a cycle the checks missed ends here)
}

double Knob::raw(double frame, int i) const {
    const Curve& c = curves_[static_cast<std::size_t>(i)];
    const double v = c.empty() ? constants_[static_cast<std::size_t>(i)] : c.value(frame);
    const KnobExpr* e = expr_[static_cast<std::size_t>(i)].get();
    if (!e || !owner_ || !owner_->graph() || exprDepth > 32) return v;
    const Graph& g = *owner_->graph();
    ++exprDepth;
    const auto r = e->evaluate(frame, i, [&g](const KnobExpr::Ref& ref, int component, double f) -> std::optional<double> {
        const Node* n = g.find(ref.node);
        const Knob* k = n ? n->findKnob(ref.knob) : nullptr;
        const int c = ref.component >= 0 ? ref.component : component;
        if (!k || c < 0 || c >= k->components()) return std::nullopt;
        return k->value(f, c);
    });
    --exprDepth;
    return r ? *r : v;  // a reference that doesn't resolve: the knob's own value
}

void Knob::setValue(int i, double v) {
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
    if (!std::isfinite(frame)) throw std::invalid_argument("knob '" + name_ + "': a key needs a finite frame");
    curves_.at(static_cast<std::size_t>(i)).setKey(frame, v, interp);
}

void Knob::setKey(int i, const Key& key) {
    if (!std::isfinite(key.frame)) throw std::invalid_argument("knob '" + name_ + "': a key needs a finite frame");
    if (key.userSlope && !(std::isfinite(key.slopeIn) && std::isfinite(key.slopeOut)))
        throw std::invalid_argument("knob '" + name_ + "': slopes must be finite");
    curves_.at(static_cast<std::size_t>(i)).setKey(key);
}

bool Knob::setSlopes(double frame, int i, double in, double out, bool broken) {
    if (!std::isfinite(in) || (broken && !std::isfinite(out))) throw std::invalid_argument("knob '" + name_ + "': slopes must be finite");
    return curves_.at(static_cast<std::size_t>(i)).setSlopes(frame, in, out, broken);
}

bool Knob::setAutoSlopes(double frame, int i) { return curves_.at(static_cast<std::size_t>(i)).setAutoSlopes(frame); }

void Knob::setKeys(double frame, std::span<const double> values, Interp interp) {
    if (values.size() != constants_.size())
        throw std::invalid_argument("knob '" + name_ + "' has " + std::to_string(constants_.size()) + " values, got " +
                                    std::to_string(values.size()));
    for (std::size_t i = 0; i < values.size(); ++i) setKey(frame, static_cast<int>(i), values[i], interp);
}

bool Knob::removeKey(double frame, int i) { return curves_.at(static_cast<std::size_t>(i)).removeKey(frame); }

void Knob::reset() {
    text_ = defaultText_;
    constants_ = defaults_;
    curves_.assign(defaults_.size(), Curve{});
    exprText_.assign(defaults_.size(), std::string{});
    expr_.assign(defaults_.size(), nullptr);
    if (kind_ == KnobKind::Path) {
        closed_ = false;
        smooth_.assign(defaults_.size() / kPathComponents, true);
    }
}

bool Knob::animated() const {
    return std::any_of(curves_.begin(), curves_.end(), [](const Curve& c) { return !c.empty(); });
}

bool Knob::isDefault() const {
    return !animated() && !hasExpression() && constants_ == defaults_ && text_ == defaultText_ && !closed_;
}

double Knob::read(double v) const {
    if (kind_ == KnobKind::Real || kind_ == KnobKind::Path) return v;
    if (std::isnan(v)) return 0.0;
    const double r = std::round(std::clamp(v, -2147483648.0, 2147483647.0));
    return kind_ == KnobKind::Bool ? (r != 0.0 ? 1.0 : 0.0) : r;
}

double Knob::value(double frame, int i) const {
    (void)curves_.at(static_cast<std::size_t>(i));  // range check
    return read(raw(frame, i));
}

double Knob::baseValue(double frame, int i) const {
    const Curve& c = curves_.at(static_cast<std::size_t>(i));
    return read(c.empty() ? constants_[static_cast<std::size_t>(i)] : c.value(frame));
}

void Knob::values(double frame, std::span<double> out) const {
    if (out.size() != constants_.size()) throw std::invalid_argument("Knob::values: wrong output size");
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = read(raw(frame, static_cast<int>(i)));
}

}  // namespace tc::graph
