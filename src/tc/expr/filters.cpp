#include "tc/expr/filters.h"

#include <cmath>
#include <limits>

#include "tc/expr/kernel_args.h"

namespace tc::expr {

std::optional<Filter> parseFilter(std::string_view name) {
    for (std::size_t i = 1; i < std::size(kFilterNames); ++i)
        if (kFilterNames[i] == name) return static_cast<Filter>(i);
    return std::nullopt;
}

template <class T>
std::int32_t filterWeights(Filter f, T u, T* w) {
    if (f == Filter::Impulse) {
        w[0] = T(1);
        return tapIndex(std::floor(u));
    }
    const T t = u - T(0.5);
    const T base = std::floor(t);
    const T frac = t - base;
    const int r = filterRadius(f);
    const std::int32_t first = tapIndex(base) - r + 1;
    if (f == Filter::Bilinear) {
        w[0] = T(1) - frac;
        w[1] = frac;
        return first;
    }
    if (isCubic(f)) {
        const CubicCoefficients k = cubicCoefficients(f);
        auto poly = [&](const double* a, T x) {
            return ((T(a[0]) * x + T(a[1])) * x + T(a[2])) * x + T(a[3]);
        };
        // Distances |d_k| for k = 0..3: 1 + f, f, 1 - f, 2 - f (outer, inner, inner, outer).
        w[0] = poly(k.outer, T(1) + frac);
        w[1] = poly(k.inner, frac);
        w[2] = poly(k.inner, T(1) - frac);
        w[3] = poly(k.outer, T(2) - frac);
        return first;
    }
    // Windowed sinc: sinc(x) * sinc(x / a), sinc(x) = sin(pi x) / (pi x), weight 1 at x = 0;
    // normalised so the weights sum to 1. |d_k| = (r - 1 - k) + f for k < r, (k - r + 1) - f above.
    const T a = T(sincLobes(f));
    T sum = T(0);
    for (int k = 0; k < 2 * r; ++k) {
        const T x = k < r ? T(r - 1 - k) + frac : T(k - r + 1) - frac;
        const T px = T(kPi) * x;
        const T pxa = px / a;
        const T v = x == T(0) ? T(1) : (std::sin(px) / px) * (std::sin(pxa) / pxa);
        w[k] = v;
        sum = k == 0 ? v : sum + v;
    }
    for (int k = 0; k < 2 * r; ++k) w[k] = w[k] / sum;
    return first;
}

template std::int32_t filterWeights<float>(Filter, float, float*);
template std::int32_t filterWeights<double>(Filter, double, double*);

namespace {

template <class T>
void sampleFilteredT(const KernelArgs& a, std::int32_t site, std::int32_t input, std::int32_t n, T px, T py,
                     std::int32_t frame, Filter filter, T* dst) {
    for (std::int32_t i = 0; i < n; ++i) dst[i] = T(0);
    if (input >= a.numInputs) return;
    const KernelInput& in = a.inputs[input];
    const std::int64_t rel = std::int64_t(frame) - in.frameBase;
    if (rel < 0 || rel >= in.frameCount) return;
    const std::int32_t k = in.frameToView[rel];
    if (k < 0) return;
    const image::TileView::Desc& d = in.views[k];
    if (d.bounds.x2 <= d.bounds.x1 || d.bounds.y2 <= d.bounds.y1) return;

    T wx[kMaxFilterTaps], wy[kMaxFilterTaps];
    const std::int32_t ix0 = filterWeights(filter, px, wx);
    const std::int32_t iy0 = filterWeights(filter, py, wy);
    const int taps = filterTaps(filter);
    const std::int32_t* ch = a.channels + a.channelBase[site] + std::int64_t(k) * n;
    auto clampTo = [](std::int32_t v, std::int32_t lo, std::int32_t hi) { return v < lo ? lo : (v > hi - 1 ? hi - 1 : v); };
    for (std::int32_t c = 0; c < n; ++c) {
        if (ch[c] < 0) continue;  // missing channel: 0
        T acc = T(0);
        for (int j = 0; j < taps; ++j) {
            const std::int32_t y = clampTo(iy0 + j, d.bounds.y1, d.bounds.y2);
            T row = T(0);
            for (int i = 0; i < taps; ++i) {
                const std::int32_t x = clampTo(ix0 + i, d.bounds.x1, d.bounds.x2);
                const image::TileView::SlotDesc& slot =
                    d.slots[((y >> image::kTileShift) - d.ty1) * d.tilesX + ((x >> image::kTileShift) - d.tx1)];
                const T p = T(d.planes[slot.planes + ch[c]][std::int64_t(y - slot.y1) * slot.stride + (x - slot.x1)]);
                row = i == 0 ? wx[0] * p : row + wx[i] * p;
            }
            acc = j == 0 ? wy[0] * row : acc + wy[j] * row;
        }
        dst[c] = acc;
    }
}

template <class T>
void splatIntoT(const KernelArgs& a, Filter filter, T px, T py, const double* value, double weight, bool hasDepth,
                double z) {
    if (!(std::fabs(px) < std::numeric_limits<T>::infinity()) || !(std::fabs(py) < std::numeric_limits<T>::infinity()))
        return;  // NaN or infinite position: dropped
    if (hasDepth && !(std::fabs(z) < std::numeric_limits<double>::infinity())) return;  // NaN or infinite depth
    if (a.splatPass == 0 && !hasDepth) return;  // the depth pass only sees depth-tested splats
    T wx[kMaxFilterTaps], wy[kMaxFilterTaps];
    const std::int32_t ix0 = filterWeights(filter, px, wx);
    const std::int32_t iy0 = filterWeights(filter, py, wy);
    const int taps = filterTaps(filter);
    for (int j = 0; j < taps; ++j) {
        const std::int32_t y = iy0 + j;
        if (y < a.accY1 || y >= a.accY2) continue;
        for (int i = 0; i < taps; ++i) {
            const std::int32_t x = ix0 + i;
            if (x < a.accX1 || x >= a.accX2) continue;
            const T w = wx[i] * wy[j];
            const std::int64_t off = std::int64_t(y - a.accY1) * a.accStride + (x - a.accX1);
            if (hasDepth) {
                if (a.splatPass == 0) {
                    if (w > T(0) && z < a.zNear[off]) a.zNear[off] = z;
                    continue;
                }
                const double zn = a.zNear[off];
                if (!(z <= zn + a.depthTolerance * std::fabs(zn))) continue;  // hidden behind a nearer surface
            }
            const double wd = double(w) * weight;
            for (int c = 0; c < 4; ++c) a.accum[c][off] += wd * value[c];
            a.accum[4][off] += wd;
        }
    }
}

}  // namespace

void splatInto(const KernelArgs* a, std::int32_t filter, float px, float py, const double* value, double weight,
               std::int32_t hasDepth, double z) {
    splatIntoT(*a, static_cast<Filter>(filter), px, py, value, weight, hasDepth != 0, z);
}
void splatInto(const KernelArgs* a, std::int32_t filter, double px, double py, const double* value, double weight,
               std::int32_t hasDepth, double z) {
    splatIntoT(*a, static_cast<Filter>(filter), px, py, value, weight, hasDepth != 0, z);
}

void replaySplat(const KernelArgs* a, const SplatRecord& r) {
    if (r.isFloat)
        splatIntoT(*a, static_cast<Filter>(r.filter), static_cast<float>(r.px), static_cast<float>(r.py), r.value, r.weight,
                   r.hasDepth != 0, r.z);
    else
        splatIntoT(*a, static_cast<Filter>(r.filter), r.px, r.py, r.value, r.weight, r.hasDepth != 0, r.z);
}

void sampleFiltered(const KernelArgs* a, std::int32_t site, std::int32_t input, std::int32_t n, float px, float py,
                    std::int32_t frame, std::int32_t filter, float* dst) {
    sampleFilteredT(*a, site, input, n, px, py, frame, static_cast<Filter>(filter), dst);
}

void sampleFiltered(const KernelArgs* a, std::int32_t site, std::int32_t input, std::int32_t n, double px, double py,
                    std::int32_t frame, std::int32_t filter, double* dst) {
    sampleFilteredT(*a, site, input, n, px, py, frame, static_cast<Filter>(filter), dst);
}

}  // namespace tc::expr
