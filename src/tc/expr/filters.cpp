#include "tc/expr/filters.h"

#include "tc/expr/kernel_args.h"

namespace tc::expr {

std::optional<Filter> parseFilter(std::string_view name) {
    for (std::size_t i = 1; i < std::size(kFilterNames); ++i)
        if (kFilterNames[i] == name) return static_cast<Filter>(i);
    return std::nullopt;
}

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

}  // namespace

void sampleFiltered(const KernelArgs* a, std::int32_t site, std::int32_t input, std::int32_t n, float px, float py,
                    std::int32_t frame, std::int32_t filter, float* dst) {
    sampleFilteredT(*a, site, input, n, px, py, frame, static_cast<Filter>(filter), dst);
}

void sampleFiltered(const KernelArgs* a, std::int32_t site, std::int32_t input, std::int32_t n, double px, double py,
                    std::int32_t frame, std::int32_t filter, double* dst) {
    sampleFilteredT(*a, site, input, n, px, py, frame, static_cast<Filter>(filter), dst);
}

}  // namespace tc::expr
