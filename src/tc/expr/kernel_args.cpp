#include "tc/expr/kernel_args.h"

#include "tc/expr/filters.h"
#include "tc/image/tile.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <string>

namespace tc::expr {

namespace {

template <class T>
void recordSplat(const KernelArgs* a, std::int32_t filter, T px, T py, const double* value, double weight, std::int32_t hasDepth,
                 double z) {
    SplatRecord r;
    r.px = static_cast<double>(px);
    r.py = static_cast<double>(py);
    for (int c = 0; c < 4; ++c) r.value[c] = value[c];
    r.weight = weight;
    r.z = z;
    r.filter = filter;
    r.hasDepth = static_cast<std::int8_t>(hasDepth != 0);
    r.isFloat = std::is_same_v<T, float> ? 1 : 0;
    SplatRecorder& rec = *static_cast<SplatRecorder*>(a->splatRecorder);
    // Bins the footprint may touch, conservatively (the replay clips taps exactly).
    if (std::fabs(r.px) < 1e9 && std::fabs(r.py) < 1e9) {
        const int reach = filterRadius(static_cast<Filter>(filter)) + 1;
        const int fx = static_cast<int>(std::floor(r.px)), fy = static_cast<int>(std::floor(r.py));
        const int x1 = std::max(fx - reach, rec.target.x1), y1 = std::max(fy - reach, rec.target.y1);
        const int x2 = std::min(fx + reach, rec.target.x2 - 1), y2 = std::min(fy + reach, rec.target.y2 - 1);
        if (x1 <= x2 && y1 <= y2) {
            r.bx1 = static_cast<std::int16_t>(image::floorDiv(x1, rec.binSize) - rec.gx1);
            r.by1 = static_cast<std::int16_t>(image::floorDiv(y1, rec.binSize) - rec.gy1);
            r.bx2 = static_cast<std::int16_t>(image::floorDiv(x2, rec.binSize) - rec.gx1);
            r.by2 = static_cast<std::int16_t>(image::floorDiv(y2, rec.binSize) - rec.gy1);
            for (int by = r.by1; by <= r.by2; ++by)
                for (int bx = r.bx1; bx <= r.bx2; ++bx) ++rec.binCounts[static_cast<std::size_t>(by * rec.binsX + bx)];
        }
    }
    rec.records.push_back(r);
}

const float kZeroPlane[image::kTileSize * image::kTileSize] = {};
}  // namespace

KernelCall::KernelCall(std::span<const ir::SampleRef> samples, std::span<const UniformDecl> uniforms,
                       const ExecContext& ctx, const core::Box2i& box, std::span<const std::string> outputs,
                       image::ImageBuffer* out, const SplatTarget* splat, int step) {
    KernelArgs& a = args_;
    if (step < 1 || (step > 1 && (splat || box.x1 % step != 0 || box.y1 % step != 0)))
        throw std::invalid_argument("KernelCall: invalid pixel step");
    a.step = step;
    a.x1 = box.x1;
    a.y1 = box.y1;
    a.x2 = box.x2;
    a.y2 = box.y2;
    a.frame = ctx.frame;
    a.width = ctx.width;
    a.height = ctx.height;
    if (out) {
        const core::Box2i& ob = out->bounds();
        outPlanes_.assign(outputs.size(), nullptr);
        for (std::size_t k = 0; k < outputs.size(); ++k) {
            const int c = out->channels().indexOf(outputs[k]);
            if (c < 0) throw std::invalid_argument("kernel output '" + outputs[k] + "' isn't a channel of the output buffer");
            outPlanes_[k] = out->row(c, ob.y1);
        }
        a.out = outPlanes_.data();
        a.numOut = static_cast<std::int32_t>(outPlanes_.size());
        a.outStride = ob.width();
        a.outX1 = ob.x1 * step;  // out is in sample units
        a.outY1 = ob.y1 * step;
    }
    if (splat) {
        for (int c = 0; c < 5; ++c) a.accum[c] = splat->planes[c];
        a.accStride = splat->stride;
        a.accX1 = splat->box.x1;
        a.accY1 = splat->box.y1;
        a.accX2 = splat->box.x2;
        a.accY2 = splat->box.y2;
        a.zNear = splat->zNear;
        a.depthTolerance = splat->depthTolerance;
    }
    a.splatF = static_cast<decltype(a.splatF)>(&splatInto);
    a.splatD = static_cast<decltype(a.splatD)>(&splatInto);

    // Inputs: frame -> view tables and view descriptors.
    const std::size_t numInputs = ctx.inputs.size();
    inputs_.resize(numInputs);
    frameToView_.resize(numInputs);
    views_.resize(numInputs);
    for (std::size_t i = 0; i < numInputs; ++i) {
        const InputFrames& in = ctx.inputs[i];
        for (const image::TileView& v : in.views) views_[i].push_back(v.desc());
        KernelInput& k = inputs_[i];
        k.views = views_[i].data();
        if (in.frames.empty()) continue;
        const auto [lo, hi] = std::minmax_element(in.frames.begin(), in.frames.end());
        k.frameBase = *lo;
        k.frameCount = *hi - *lo + 1;
        frameToView_[i].assign(static_cast<std::size_t>(k.frameCount), -1);
        for (std::size_t v = 0; v < in.frames.size() && v < in.views.size(); ++v)
            frameToView_[i][static_cast<std::size_t>(in.frames[v] - *lo)] = static_cast<std::int32_t>(v);
        k.frameToView = frameToView_[i].data();
    }
    a.inputs = inputs_.data();
    a.numInputs = static_cast<std::int32_t>(numInputs);

    // Uniforms, converted once to their component type. Missing or short values: length 0.
    uniformStorage_.resize(uniforms.size());
    uniformPtrs_.resize(uniforms.size(), nullptr);
    uniformLength_.resize(uniforms.size(), 0);
    for (std::size_t u = 0; u < uniforms.size(); ++u) {
        const std::size_t comps = static_cast<std::size_t>(uniforms[u].type.components());
        if (!ctx.uniforms || u >= ctx.uniforms->size()) continue;
        const std::vector<double>& src = (*ctx.uniforms)[u];
        const std::size_t len = std::min(src.size() / comps, static_cast<std::size_t>(std::max(uniforms[u].arrayLength, 1)));
        if (len == 0) continue;
        const std::size_t n = len * comps;
        std::vector<double>& dst = uniformStorage_[u];
        dst.assign(n, 0.0);
        switch (uniforms[u].type.scalar) {
        case Scalar::Bool:
        case Scalar::Int: {
            auto* p = reinterpret_cast<std::int32_t*>(dst.data());
            for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<std::int32_t>(src[i]);
            break;
        }
        case Scalar::Float: {
            auto* p = reinterpret_cast<float*>(dst.data());
            for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<float>(src[i]);
            break;
        }
        default: std::memcpy(dst.data(), src.data(), n * sizeof(double)); break;
        }
        uniformPtrs_[u] = dst.data();
        uniformLength_[u] = static_cast<std::int32_t>(len);
    }
    a.uniforms = uniformPtrs_.data();
    a.uniformLength = uniformLength_.data();

    // Channel indices per sample site and view of its input.
    channelBase_.resize(samples.size());
    for (std::size_t s = 0; s < samples.size(); ++s) {
        channelBase_[s] = static_cast<std::int64_t>(channels_.size());
        const std::size_t in = static_cast<std::size_t>(samples[s].input);
        if (in >= numInputs) continue;
        for (const image::TileView& v : ctx.inputs[in].views)
            for (const std::string& ch : samples[s].channels) {
                const int c = v.channelIndex(ch);
                channels_.push_back(c);
                rowTables_.push_back(v.channels().empty() || v.bounds().empty() ? nullptr : v.rowTable(c >= 0 ? c : 0));
            }
    }
    a.channelBase = channelBase_.data();
    a.channels = channels_.data();
    a.rowTables = rowTables_.data();
    a.zeroPlane = kZeroPlane;
    a.sampleFilteredF = static_cast<decltype(a.sampleFilteredF)>(&sampleFiltered);
    a.sampleFilteredD = static_cast<decltype(a.sampleFilteredD)>(&sampleFiltered);
}

void KernelCall::setRecorder(SplatRecorder* recorder) {
    args_.splatRecorder = recorder;
    args_.splatF = &recordSplat<float>;
    args_.splatD = &recordSplat<double>;
}

}  // namespace tc::expr
