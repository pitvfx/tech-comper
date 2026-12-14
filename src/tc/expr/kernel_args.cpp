#include "tc/expr/kernel_args.h"

#include "tc/expr/filters.h"
#include "tc/image/tile.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <string>

namespace tc::expr {

namespace {

template <class T>
void recordSplat(const KernelArgs* a, std::int32_t filter, T px, T py, const double* value, double weight, std::int32_t hasDepth,
                 double z, std::int32_t srcX, std::int32_t srcY) {
    SplatRecorder& rec = *static_cast<SplatRecorder*>(a->splatRecorder);
    const int n = a->numValues + a->numPass;
    const std::int64_t o = std::int64_t(srcY - a->passY1) * a->passStride + (srcX - a->passX1);
    // Compact when floats hold every value exactly (NaN compares unequal, so it never is); layout
    // 0 also needs float positions and no depth.
    bool compact = n <= 4 && double(float(weight)) == weight && (rec.layout == 1 || (std::is_same_v<T, float> && hasDepth == 0));
    for (int c = 0; c < a->numValues && compact; ++c) compact = double(float(value[c])) == value[c];
    std::int32_t fullIndex = -1;
    if (!compact) {
        SplatRecordFull f;
        f.px = static_cast<double>(px);
        f.py = static_cast<double>(py);
        f.weight = weight;
        f.z = z;
        f.filter = filter;
        f.hasDepth = static_cast<std::int8_t>(hasDepth != 0);
        f.isFloat = std::is_same_v<T, float> ? 1 : 0;
        f.values = static_cast<std::uint32_t>(rec.values.size());
        rec.values.insert(rec.values.end(), value, value + a->numValues);
        for (int k = 0; k < a->numPass; ++k) rec.values.push_back(double(a->passPlanes[k][o]));
        fullIndex = static_cast<std::int32_t>(rec.full.size());
        rec.full.push_back(f);
    }
    if (rec.sink.size == rec.sink.capacity) rec.grow();
    float* vals;
    if (rec.layout == 0) {
        SplatRecord& r = static_cast<SplatRecord*>(rec.sink.records)[rec.sink.size];
        r.filter = filter;
        r.full = fullIndex;
        r.px = float(px);
        r.py = float(py);
        r.weight = float(weight);
        vals = r.value;
    } else {
        SplatRecordD& r = static_cast<SplatRecordD*>(rec.sink.records)[rec.sink.size];
        r.filter = static_cast<std::int16_t>(filter);
        r.full = fullIndex;
        r.px = static_cast<double>(px);
        r.py = static_cast<double>(py);
        r.z = z;
        r.hasDepth = static_cast<std::int8_t>(hasDepth != 0);
        r.isFloat = std::is_same_v<T, float> ? 1 : 0;
        r.weight = float(weight);
        vals = r.value;
    }
    if (compact) {
        for (int c = 0; c < a->numValues; ++c) vals[c] = float(value[c]);
        for (int k = 0; k < a->numPass; ++k) vals[a->numValues + k] = a->passPlanes[k][o];  // floats already
    }
    // Bins the footprint may touch, conservatively (the replay clips taps exactly).
    SplatRecorder::Bins b{0, 0, -1, -1};
    const double dx = static_cast<double>(px), dy = static_cast<double>(py);
    if (std::fabs(dx) < 1e9 && std::fabs(dy) < 1e9) {
        const int reach = filterRadius(static_cast<Filter>(filter)) + 1;
        const int fx = static_cast<int>(std::floor(dx)), fy = static_cast<int>(std::floor(dy));
        const int x1 = std::max(fx - reach, rec.target.x1), y1 = std::max(fy - reach, rec.target.y1);
        const int x2 = std::min(fx + reach, rec.target.x2 - 1), y2 = std::min(fy + reach, rec.target.y2 - 1);
        if (x1 <= x2 && y1 <= y2) {
            b.bx1 = static_cast<std::int16_t>(image::floorDiv(x1, rec.binSize) - rec.gx1);
            b.by1 = static_cast<std::int16_t>(image::floorDiv(y1, rec.binSize) - rec.gy1);
            b.bx2 = static_cast<std::int16_t>(image::floorDiv(x2, rec.binSize) - rec.gx1);
            b.by2 = static_cast<std::int16_t>(image::floorDiv(y2, rec.binSize) - rec.gy1);
            for (int by = b.by1; by <= b.by2; ++by)
                for (int bx = b.bx1; bx <= b.bx2; ++bx) ++rec.binCounts[static_cast<std::size_t>(by * rec.binsX + bx)];
        }
    }
    rec.sink.bins[rec.sink.size] = b;
    ++rec.sink.size;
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
    a.colorProcs = ctx.colorProcs.empty() ? nullptr : ctx.colorProcs.data();
    a.colorApply = ctx.colorApply;
    a.colorMatrix = ctx.colorMatrix;
    a.colorApplyRows = ctx.colorApplyRows;
    a.paths = ctx.paths.empty() ? nullptr : ctx.paths.data();
    a.width = ctx.width;
    a.height = ctx.height;
    a.formatWidth = ctx.formatWidth > 0 ? ctx.formatWidth : ctx.width;
    a.formatHeight = ctx.formatHeight > 0 ? ctx.formatHeight : ctx.height;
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
        a.accum = splat->planes.data();
        a.weightAcc = splat->weight;
        a.numValues = splat->numValues;
        a.numPass = static_cast<std::int32_t>(splat->passPlanes.size());
        a.passPlanes = splat->passPlanes.data();
        a.passStride = splat->passStride;
        a.passX1 = splat->passBox.x1;
        a.passY1 = splat->passBox.y1;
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
                const std::string* name = &ch;
                if (!ch.empty() && ch[0] == '@')
                    for (const auto& [placeholder, picked] : ctx.channelParams)
                        if (placeholder == ch) name = &picked;
                channels_.push_back(v.channelIndex(*name));
            }
    }
    a.channelBase = channelBase_.data();
    a.channels = channels_.data();
    a.zeroPlane = kZeroPlane;
    a.sampleFilteredF = static_cast<decltype(a.sampleFilteredF)>(&sampleFiltered);
    a.sampleFilteredD = static_cast<decltype(a.sampleFilteredD)>(&sampleFiltered);
    allowSplit_ = out && !splat && step == 1;
    buildWindows(samples, ctx, box);

    // Row tables (2026-12-09: after the windows): only for sites that may read through the views.
    // An exact read with a window never does (the backends choose by its stride, per call), so its
    // tables stay null; a fused strip's view is new every strip, and building its tables for reads
    // that take the window cost ~0.5 us per call. Filtered reads fall back per pixel (NaN
    // positions) and a split call's edges read through the views: those keep theirs.
    // The JIT reads a site's tables at the first site with the same input and channels (its
    // canonical site), so a group's tables are built when any of its sites may need them.
    rowTables_.assign(channels_.size(), nullptr);
    auto viewReads = [&](std::size_t s) {
        const bool windowed = s < windowStride_.size() && windowStride_[s] != 0;
        return !windowed || samples[s].filter != Filter::None || !edges_.empty();
    };
    for (std::size_t s = 0; s < samples.size(); ++s) {
        const std::size_t in = static_cast<std::size_t>(samples[s].input);
        if (in >= numInputs) continue;
        bool canonical = true, needed = false;
        for (std::size_t o = 0; o < samples.size(); ++o) {
            if (samples[o].input != samples[s].input || samples[o].channels != samples[s].channels) continue;
            if (o < s) canonical = false;
            needed = needed || viewReads(o);
        }
        if (!canonical && !viewReads(s)) continue;  // its tables are only read at the canonical site
        if (!needed) continue;
        std::size_t i = static_cast<std::size_t>(channelBase_[s]);
        for (const image::TileView& v : ctx.inputs[in].views)
            for (std::size_t k = 0; k < samples[s].channels.size(); ++k, ++i) {
                const int c = channels_[i];
                rowTables_[i] = v.channels().empty() || v.bounds().empty() ? nullptr : v.rowTable(c >= 0 ? c : 0);
            }
    }
    a.rowTables = rowTables_.data();
}

namespace {
thread_local std::vector<std::unique_ptr<std::vector<float>>> tScratch;  // free buffers of this thread
}

float* KernelCall::Scratch::take(std::size_t floats) {
    if (!buf) {
        if (tScratch.empty()) {
            buf = new std::vector<float>();
        } else {
            buf = tScratch.back().release();
            tScratch.pop_back();
        }
    }
    if (buf->size() < floats) buf->resize(floats);
    return buf->data();
}

KernelCall::Scratch::~Scratch() {
    if (buf) tScratch.emplace_back(buf);
}

KernelArgs KernelCall::edgeArgs(const core::Box2i& edge) const {
    KernelArgs a = args_;
    a.x1 = edge.x1;
    a.y1 = edge.y1;
    a.x2 = edge.x2;
    a.y2 = edge.y2;
    a.windowStride = noWindows_.data();
    return a;
}

void KernelCall::buildWindows(std::span<const ir::SampleRef> samples, const ExecContext& ctx, core::Box2i box) {
    const std::size_t n = samples.size();
    windowPlanes_.assign(n * 4, 0);
    windowStride_.assign(n, 0);
    windowBox_.assign(n * 4, 0);
    args_.windowPlanes = windowPlanes_.data();
    args_.windowStride = windowStride_.data();
    args_.windowBox = windowBox_.data();
    if (box.empty()) return;
    const ir::BoundContext bc{ctx.frame, ctx.width, ctx.height, uniformPtrs_.data(), uniformLength_.data(), uniformPtrs_.size()};

    // Sites grouped by (input, view): one buffer each, over the union of their windows.
    struct Group {
        std::size_t input;
        int view;  // -1: the frame isn't loaded (reads 0)
        core::Box2i window;
        std::vector<int> channels;  // view channel indices to copy (-1: a zero plane)
        std::vector<std::size_t> sites;
        std::int64_t dxLo, dxHi, dyLo, dyHi;  // the union of the sites' offsets
    };
    std::vector<Group> groups;
    auto makeGroups = [&] {
        groups.clear();
        for (std::size_t s = 0; s < n; ++s) {
            const ir::SampleRef& r = samples[s];
            const std::size_t in = static_cast<std::size_t>(r.input);
            if (!r.bounded() || in >= ctx.inputs.size() || r.channels.size() > 4) continue;
            const auto dxLo = ir::evaluate(r.bounds, r.dxLo, bc), dxHi = ir::evaluate(r.bounds, r.dxHi, bc);
            const auto dyLo = ir::evaluate(r.bounds, r.dyLo, bc), dyHi = ir::evaluate(r.bounds, r.dyHi, bc);
            if (!dxLo || !dxHi || !dyLo || !dyHi || *dxLo > *dxHi || *dyLo > *dyHi) continue;
            const std::int64_t x1 = box.x1 + *dxLo, y1 = box.y1 + *dyLo, x2 = std::int64_t(box.x2) + *dxHi, y2 = std::int64_t(box.y2) + *dyHi;
            if (x1 < -(1 << 30) || y1 < -(1 << 30) || x2 > (1 << 30) || y2 > (1 << 30)) continue;
            const core::Box2i w{int(x1), int(y1), int(x2), int(y2)};
            const InputFrames& frames = ctx.inputs[in];
            const int frame = ctx.frame + r.frameOffset;
            int view = -1;
            for (std::size_t k = 0; k < frames.frames.size() && k < frames.views.size(); ++k)
                if (frames.frames[k] == frame) view = static_cast<int>(k);
            auto g = std::find_if(groups.begin(), groups.end(), [&](const Group& x) { return x.input == in && x.view == view; });
            if (g == groups.end()) {
                groups.push_back({in, view, w, {}, {}, *dxLo, *dxHi, *dyLo, *dyHi});
                g = groups.end() - 1;
            }
            g->window = g->window.unite(w);
            g->dxLo = std::min(g->dxLo, *dxLo), g->dxHi = std::max(g->dxHi, *dxHi);
            g->dyLo = std::min(g->dyLo, *dyLo), g->dyHi = std::max(g->dyHi, *dyHi);
            for (std::size_t i = 0; i < r.channels.size(); ++i) {
                const int c = view >= 0 ? channels_[static_cast<std::size_t>(channelBase_[s]) + static_cast<std::size_t>(view) * r.channels.size() + i] : -1;
                if (std::find(g->channels.begin(), g->channels.end(), c) == g->channels.end()) g->channels.push_back(c);
            }
            g->sites.push_back(s);
        }
    };
    makeGroups();

    // Whether a group that can't borrow its window gets a copy (else its reads take the views).
    auto copies = [&](const Group& g, const core::Box2i& callBox) {
        // Reads of one pixel per output pixel (`in`, s(x + 2, y)): the view path is as fast. A
        // sampled call (step > 1) copies every pixel of its box but runs only every step^2-th:
        // windows only for footprints of 8 step^2 pixels or more (1080p, 9x9 blur: step 2 with
        // windows 14 ms vs 23 without; 4K at step 4: 69 vs 57).
        const std::int64_t footprint = (g.dxHi - g.dxLo + 1) * (g.dyHi - g.dyLo + 1);
        const std::int64_t step = args_.step;
        if (footprint <= 1 || (step > 1 && footprint < 8 * step * step)) return false;
        // A window much larger than the call (offsets of hundreds of pixels): not worth the copy.
        if (g.window.area() > 4 * callBox.area() + 65536) return false;
        // Many threads and reads outside loops with few taps per pixel for the copy (warps by a
        // declared radius): the copy costs more memory traffic than the view path's row tables.
        // Skipped when the sites' taps per pixel are under 8 x (window pixels / call pixels)
        // (2026-11-29, 1080p warps by motion vectors with `max 16`, copy ratio ~3.4, 12 threads:
        // bilinear 37.1 -> 33.1 ms, cubic 41.5 -> 38.7, exact 32.6 -> 31.5; a sinc4 wobble with
        // `max 4`, 64 taps at a ratio of ~2.3, keeps its window: 47 vs 66 ms without; on 1 thread
        // windows always win: bilinear 82 vs 103).
        if (ctx.threads > 4 && std::none_of(g.sites.begin(), g.sites.end(), [&](std::size_t s) { return samples[s].inLoop; })) {
            std::int64_t taps = 0;
            for (std::size_t s : g.sites) {
                const int t = samples[s].filter == Filter::None ? 1 : filterTaps(samples[s].filter);
                taps += std::int64_t(t) * t;
            }
            if (taps * callBox.area() < 8 * g.window.area()) return false;
        }
        return true;
    };

    // Split (gathers at step 1, 2026-12-09): a group whose window can't be borrowed only because
    // it crosses the edges of the call's tile (neighbourhood reads near them) borrows it over the
    // interior box where the window stays inside; the rest runs as edge bands through the views.
    // The interior is common to every such group, and kept only when it is at least half the call.
    if (allowSplit_) {
        const int tx = image::floorDiv(box.x1, image::kTileSize) * image::kTileSize;
        const int ty = image::floorDiv(box.y1, image::kTileSize) * image::kTileSize;
        core::Box2i inner = box;
        bool split = false;
        if (box.x2 <= tx + image::kTileSize && box.y2 <= ty + image::kTileSize)
            for (const Group& g : groups) {
                // Only groups the call would read through the views: a copy beats the split.
                if (g.view < 0 || borrowWindow(samples, g.input, g.view, g.window, g.sites, ctx, false) || copies(g, box)) continue;
                const core::Box2i cand = box.intersect(core::Box2i{int(tx - g.dxLo), int(ty - g.dyLo), int(tx + image::kTileSize - g.dxHi),
                                                                   int(ty + image::kTileSize - g.dyHi)});
                if (cand.empty()) continue;
                const core::Box2i w{int(cand.x1 + g.dxLo), int(cand.y1 + g.dyLo), int(cand.x2 + g.dxHi), int(cand.y2 + g.dyHi)};
                if (!borrowWindow(samples, g.input, g.view, w, g.sites, ctx, false)) continue;
                inner = inner.intersect(cand);
                split = true;
            }
        if (split && !inner.empty() && 2 * inner.area() >= box.area() && inner != box) {
            if (inner.y1 > box.y1) edges_.push_back({box.x1, box.y1, box.x2, inner.y1});
            if (inner.y2 < box.y2) edges_.push_back({box.x1, inner.y2, box.x2, box.y2});
            if (inner.x1 > box.x1) edges_.push_back({box.x1, inner.y1, inner.x1, inner.y2});
            if (inner.x2 < box.x2) edges_.push_back({inner.x2, inner.y1, box.x2, inner.y2});
            noWindows_.assign(n, 0);
            box = inner;
            args_.x1 = box.x1;
            args_.y1 = box.y1;
            args_.x2 = box.x2;
            args_.y2 = box.y2;
            makeGroups();
        }
    }

    // One buffer for every group's planes: first the sizes, then the copies.
    std::vector<std::size_t> offset(groups.size(), 0);
    std::size_t total = 0;
    std::vector<bool> use(groups.size(), false);
    for (std::size_t gi = 0; gi < groups.size(); ++gi) {
        const Group& g = groups[gi];
        if (borrowWindow(samples, g.input, g.view, g.window, g.sites, ctx)) continue;
        if (!copies(g, box)) continue;
        use[gi] = true;
        offset[gi] = total;
        total += static_cast<std::size_t>(g.window.area()) * g.channels.size();
    }
    float* const scratch = total > 0 ? windows_.take(total) : nullptr;
    for (std::size_t gi = 0; gi < groups.size(); ++gi) {
        if (!use[gi]) continue;
        const Group& g = groups[gi];
        const core::Box2i& w = g.window;
        const std::size_t area = static_cast<std::size_t>(w.area());
        float* const buf = scratch + offset[gi];
        const image::TileView* v = g.view >= 0 ? &ctx.inputs[g.input].views[static_cast<std::size_t>(g.view)] : nullptr;
        const core::Box2i vb = v ? v->bounds() : core::Box2i{};
        const bool empty = !v || vb.empty() || v->channels().empty();
        for (std::size_t k = 0; k < g.channels.size(); ++k) {
            float* plane = buf + k * area;
            const int c = g.channels[k];
            if (empty || c < 0) {  // zeros
                std::fill(plane, plane + area, 0.0f);
                continue;
            }
            for (int y = w.y1; y < w.y2; ++y) {
                const int cy = std::clamp(y, vb.y1, vb.y2 - 1);
                float* row = plane + static_cast<std::size_t>(y - w.y1) * static_cast<std::size_t>(w.width()) - w.x1;
                const int ix1 = std::clamp(w.x1, vb.x1, vb.x2), ix2 = std::clamp(w.x2, vb.x1, vb.x2);
                const float left = v->at(c, vb.x1, cy), right = v->at(c, vb.x2 - 1, cy);
                for (int x = w.x1; x < ix1; ++x) row[x] = left;
                for (int x = ix2; x < w.x2; ++x) row[x] = right;
                for (int x = ix1; x < ix2;) {  // runs within one cached tile are contiguous
                    const int end = std::min(ix2, ((x >> image::kTileShift) + 1) << image::kTileShift);
                    const image::TileView::Pixel p = v->pixel(x, cy);
                    std::memcpy(row + x, p.planes[c] + p.offset, sizeof(float) * static_cast<std::size_t>(end - x));
                    x = end;
                }
            }
        }
        const std::int64_t stride = w.width();
        for (std::size_t s : g.sites) {
            const ir::SampleRef& r = samples[s];
            windowStride_[s] = stride;
            for (std::size_t i = 0; i < r.channels.size(); ++i) {
                const int c = g.view >= 0 ? channels_[static_cast<std::size_t>(channelBase_[s]) + static_cast<std::size_t>(g.view) * r.channels.size() + i] : -1;
                const std::size_t k = static_cast<std::size_t>(std::find(g.channels.begin(), g.channels.end(), c) - g.channels.begin());
                const auto base = reinterpret_cast<std::intptr_t>(buf + k * area);
                windowPlanes_[s * 4 + i] = base - static_cast<std::intptr_t>((std::int64_t(w.y1) * stride + w.x1) * std::int64_t(sizeof(float)));
            }
            windowBox_[s * 4] = w.x1;
            windowBox_[s * 4 + 1] = w.y1;
            windowBox_[s * 4 + 2] = w.x2;
            windowBox_[s * 4 + 3] = w.y2;
        }
    }
}

bool KernelCall::borrowWindow(std::span<const ir::SampleRef> samples, std::size_t input, int view, const core::Box2i& window,
                              std::span<const std::size_t> sites, const ExecContext& ctx, bool write) {
    if (view < 0) return false;
    const image::TileView& v = ctx.inputs[input].views[static_cast<std::size_t>(view)];
    if (v.channels().empty() || window.empty() || window.intersect(v.bounds()) != window) return false;
    const image::TileView::Desc d = v.desc();
    // Every tile the window touches must name the same block, at the same origin and stride.
    const int tx1 = window.x1 >> image::kTileShift, tx2 = (window.x2 - 1) >> image::kTileShift;
    const int ty1 = window.y1 >> image::kTileShift, ty2 = (window.y2 - 1) >> image::kTileShift;
    auto slotAt = [&](int tx, int ty) -> const image::TileView::SlotDesc& {
        return d.slots[static_cast<std::size_t>((ty - d.ty1) * d.tilesX + (tx - d.tx1))];
    };
    const image::TileView::SlotDesc& first = slotAt(tx1, ty1);
    const std::size_t nch = v.channels().size();
    for (int ty = ty1; ty <= ty2; ++ty)
        for (int tx = tx1; tx <= tx2; ++tx) {
            const image::TileView::SlotDesc& s = slotAt(tx, ty);
            if (s.x1 != first.x1 || s.y1 != first.y1 || s.stride != first.stride) return false;
            if (s.planes != first.planes)
                for (std::size_t c = 0; c < nch; ++c)
                    if (d.planes[static_cast<std::size_t>(s.planes) + c] != d.planes[static_cast<std::size_t>(first.planes) + c]) return false;
        }
    // Every channel read must be there (a missing one reads 0: the copy handles that).
    for (std::size_t s : sites)
        for (std::size_t i = 0; i < samples[s].channels.size(); ++i)
            if (channels_[static_cast<std::size_t>(channelBase_[s]) + static_cast<std::size_t>(view) * samples[s].channels.size() + i] < 0) return false;
    if (!write) return true;
    const std::int64_t stride = first.stride;
    for (std::size_t s : sites) {
        const ir::SampleRef& r = samples[s];
        windowStride_[s] = stride;
        for (std::size_t i = 0; i < r.channels.size(); ++i) {
            const int c = channels_[static_cast<std::size_t>(channelBase_[s]) + static_cast<std::size_t>(view) * r.channels.size() + i];
            // As TileView::rowTable: an integer address, the block's pixel (x, y) at base + 4 (y * stride + x).
            const auto plane = reinterpret_cast<std::intptr_t>(d.planes[static_cast<std::size_t>(first.planes) + static_cast<std::size_t>(c)]);
            windowPlanes_[s * 4 + i] = plane - static_cast<std::intptr_t>((std::int64_t(first.y1) * stride + first.x1) * std::int64_t(sizeof(float)));
        }
        windowBox_[s * 4] = window.x1;
        windowBox_[s * 4 + 1] = window.y1;
        windowBox_[s * 4 + 2] = window.x2;
        windowBox_[s * 4 + 3] = window.y2;
    }
    return true;
}

void SplatRecorder::begin(std::size_t capacity) {
    std::size_t have;
    if (layout == 0) {
        if (records.size() < capacity) records.resize(capacity);
        have = records.size();
        sink.records = records.data();
    } else {
        if (recordsD.size() < capacity) recordsD.resize(capacity);
        have = recordsD.size();
        sink.records = recordsD.data();
    }
    if (bins.size() < have) bins.resize(have);
    int shift = 0;
    while ((1 << shift) < binSize) ++shift;
    if ((1 << shift) != binSize) throw std::invalid_argument("SplatRecorder: the bin size must be a power of two");
    sink.bins = bins.data();
    sink.binCounts = binCounts.data();
    sink.size = 0;
    sink.capacity = static_cast<std::int64_t>(have);
    sink.layout = layout;
    sink.tx1 = target.x1;
    sink.ty1 = target.y1;
    sink.tx2 = target.x2;
    sink.ty2 = target.y2;
    sink.gx1 = gx1;
    sink.gy1 = gy1;
    sink.binsX = binsX;
    sink.binShift = shift;
}

void SplatRecorder::grow() {
    const std::size_t n = std::max<std::size_t>(64, static_cast<std::size_t>(sink.capacity) * 2);
    if (layout == 0) {
        records.resize(n);
        sink.records = records.data();
    } else {
        recordsD.resize(n);
        sink.records = recordsD.data();
    }
    bins.resize(n);
    sink.bins = bins.data();
    sink.capacity = static_cast<std::int64_t>(n);
}

void KernelCall::setRecorder(SplatRecorder* recorder) {
    args_.splatRecorder = recorder;
    args_.splatSink = recorder ? &recorder->sink : nullptr;
    args_.splatF = &recordSplat<float>;
    args_.splatD = &recordSplat<double>;
}

}  // namespace tc::expr
