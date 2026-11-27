#include "tc/graph/knob.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace tc::graph {

Knob::Knob(std::string name, KnobKind kind, std::vector<double> defaults)
    : name_(std::move(name)), kind_(kind), defaults_(std::move(defaults)), constants_(defaults_), curves_(defaults_.size()) {}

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
    for (Curve& c : curves_) c.clear();
}

bool Knob::animated() const {
    return std::any_of(curves_.begin(), curves_.end(), [](const Curve& c) { return !c.empty(); });
}

bool Knob::isDefault() const { return !animated() && constants_ == defaults_ && text_ == defaultText_; }

double Knob::read(double v) const {
    if (kind_ == KnobKind::Real) return v;
    if (std::isnan(v)) return 0.0;
    const double r = std::round(std::clamp(v, -2147483648.0, 2147483647.0));
    return kind_ == KnobKind::Bool ? (r != 0.0 ? 1.0 : 0.0) : r;
}

double Knob::value(double frame, int i) const {
    const Curve& c = curves_.at(static_cast<std::size_t>(i));
    return read(c.empty() ? constants_[static_cast<std::size_t>(i)] : c.value(frame));
}

void Knob::values(double frame, std::span<double> out) const {
    if (out.size() != constants_.size()) throw std::invalid_argument("Knob::values: wrong output size");
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = read(curves_[i].empty() ? constants_[i] : curves_[i].value(frame));
}

}  // namespace tc::graph
