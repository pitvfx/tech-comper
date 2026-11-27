#include "tc/graph/curve.h"

#include <algorithm>
#include <cmath>

namespace tc::graph {

void Curve::setKey(double frame, double value, Interp interp) {
    auto it = std::lower_bound(keys_.begin(), keys_.end(), frame, [](const Key& k, double f) { return k.frame < f; });
    if (it != keys_.end() && it->frame == frame) {
        it->value = value;
        it->interp = interp;
    } else {
        Key k;
        k.frame = frame;
        k.value = value;
        k.interp = interp;
        keys_.insert(it, k);
    }
}

void Curve::setKey(const Key& key) {
    auto it = std::lower_bound(keys_.begin(), keys_.end(), key.frame, [](const Key& k, double f) { return k.frame < f; });
    if (it != keys_.end() && it->frame == key.frame) *it = key;
    else keys_.insert(it, key);
}

bool Curve::setSlopes(double frame, double in, double out, bool broken) {
    for (Key& k : keys_)
        if (k.frame == frame) {
            k.userSlope = true;
            k.broken = broken;
            k.slopeIn = in;
            k.slopeOut = broken ? out : in;
            return true;
        }
    return false;
}

bool Curve::setAutoSlopes(double frame) {
    for (Key& k : keys_)
        if (k.frame == frame) {
            k.userSlope = k.broken = false;
            k.slopeIn = k.slopeOut = 0.0;
            return true;
        }
    return false;
}

double Curve::slopeIn(std::size_t i) const { return keys_[i].userSlope ? keys_[i].slopeIn : tangent(i); }
double Curve::slopeOut(std::size_t i) const { return keys_[i].userSlope ? keys_[i].slopeOut : tangent(i); }

bool Curve::removeKey(double frame) {
    auto it = std::find_if(keys_.begin(), keys_.end(), [&](const Key& k) { return k.frame == frame; });
    if (it == keys_.end()) return false;
    keys_.erase(it);
    return true;
}

double Curve::tangent(std::size_t i) const {
    if (i == 0 || i + 1 >= keys_.size()) return 0.0;
    const Key& a = keys_[i - 1];
    const Key& k = keys_[i];
    const Key& b = keys_[i + 1];
    const double left = (k.value - a.value) / (k.frame - a.frame);
    const double right = (b.value - k.value) / (b.frame - k.frame);
    if (!(left * right > 0.0)) return 0.0;  // an extremum or a flat side (NaN too)
    const double m = (b.value - a.value) / (b.frame - a.frame);
    const double limit = 3.0 * std::min(std::abs(left), std::abs(right));
    return std::copysign(std::min(std::abs(m), limit), m);
}

double Curve::value(double frame) const {
    if (keys_.empty()) return 0.0;
    if (!(frame > keys_.front().frame)) return keys_.front().value;  // also NaN frames
    if (frame >= keys_.back().frame) return keys_.back().value;
    // The segment [keys_[i], keys_[i + 1]) holding frame.
    const auto it = std::upper_bound(keys_.begin(), keys_.end(), frame, [](double f, const Key& k) { return f < k.frame; });
    const std::size_t i = static_cast<std::size_t>(it - keys_.begin()) - 1;
    const Key& k0 = keys_[i];
    const Key& k1 = keys_[i + 1];
    const double h = k1.frame - k0.frame;
    const double t = (frame - k0.frame) / h;
    switch (k0.interp) {
    case Interp::Constant: return k0.value;
    case Interp::Linear: return k0.value + (k1.value - k0.value) * t;
    case Interp::Smooth: break;
    }
    const double t2 = t * t, t3 = t2 * t;
    const double h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
    const double h10 = t3 - 2.0 * t2 + t;
    const double h01 = -2.0 * t3 + 3.0 * t2;
    const double h11 = t3 - t2;
    return h00 * k0.value + h10 * h * slopeOut(i) + h01 * k1.value + h11 * h * slopeIn(i + 1);
}

}  // namespace tc::graph
