#include "tc/render/evaluator.h"

#include <algorithm>
#include <cassert>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "tc/render/parallel.h"

namespace tc::render {

namespace {

graph::RenderContext atFrame(const graph::RenderContext& ctx, double frame) {
    graph::RenderContext c = ctx;
    c.frame = frame;
    return c;
}

// Resolved getFramesNeeded(): frames(i) is the list for input i. Without an override (the common
// case) every input reads ctx.frame and nothing is allocated.
class InputFrames {
public:
    InputFrames(const graph::Node& node, const graph::RenderContext& ctx)
        : custom_(node.getFramesNeeded(ctx)), self_(ctx.frame) {
        assert(!custom_ || custom_->size() == static_cast<std::size_t>(node.inputCount()));
    }
    bool custom() const { return custom_.has_value(); }
    std::span<const double> operator()(int i) const {
        if (custom_ && static_cast<std::size_t>(i) < custom_->size()) return (*custom_)[static_cast<std::size_t>(i)];
        return {&self_, 1};
    }

private:
    std::optional<graph::FramesNeeded> custom_;
    double self_;
};

std::vector<image::TileCoord> tilesOf(const core::Box2i& box) {
    std::vector<image::TileCoord> tiles;
    image::forEachTile(box, [&](image::TileCoord t) { tiles.push_back(t); });
    return tiles;
}

core::Hash tileKey(core::Hash nodeKey, image::TileCoord c) { return core::Hasher().add(nodeKey).add(c.tx).add(c.ty).value(); }

// The cache's owner of a node's tiles at a frame: a new key for it (a knob edit) supersedes the
// old tiles (TileCache versions). By address: the node's identity while it lives.
core::Hash ownerKey(const graph::Node& node, const graph::RenderContext& ctx) {
    return core::Hasher().add(reinterpret_cast<std::uintptr_t>(&node)).add(ctx.frame).value();
}

}  // namespace

// A render in progress. Threads that need it wait on (and help with) `once`; the result stays
// here for them after the entry leaves the map.
struct Evaluator::InFlight {
    detail::OnceFlag once;
    std::vector<std::pair<image::TileCoord, TilePtr>> tiles;  // one, or every tile of a whole-image render
};

Evaluator::Evaluator(TileCache& cache, EvaluatorOptions options)
    : cache_(cache), arena_(std::make_unique<detail::Arena>(options.threads)) {}

Evaluator::~Evaluator() = default;

int Evaluator::threads() const { return arena_->concurrency(); }

void Evaluator::parallelFor(int n, const std::function<void(int)>& body) {
    arena_->execute([&] { detail::parallelFor(n, body); });
}

image::ImageBuffer Evaluator::readRegion(const graph::Node* node, const graph::RenderContext& ctx,
                                         const core::Box2i& roi) {
    image::ImageBuffer out;
    arena_->execute([&] { out = readRegionIn(node, ctx, roi); });
    return out;
}

TileView Evaluator::view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi) {
    TileView v;
    arena_->execute([&] { v = viewIn(node, ctx, roi); });
    return v;
}

float Evaluator::sample(const graph::Node& node, const graph::RenderContext& ctx, int x, int y,
                        std::string_view channel) {
    // Single-tile fast path: no buffer, no view, just the cached tile.
    const graph::Node* n = resolveIdentity(&node, ctx);
    if (!n || !n->getRegionOfDefinition(ctx).contains(x, y)) return 0.0f;
    const int c = n->getChannels(ctx).indexOf(channel);
    if (c < 0) return 0.0f;
    const image::TileCoord t{image::floorDiv(x, image::kTileSize), image::floorDiv(y, image::kTileSize)};
    float v = 0.0f;
    arena_->execute([&] { v = getTile(*n, ctx, nodeHash(*n, ctx), t)->at(c, x, y); });
    return v;
}

image::ImageBuffer Evaluator::readRegionIn(const graph::Node* node, const graph::RenderContext& ctx,
                                           const core::Box2i& roi) {
    node = resolveIdentity(node, ctx);
    if (!node) return image::ImageBuffer(roi, {});

    image::ImageBuffer out(roi, node->getChannels(ctx));
    const core::Box2i live = roi.intersect(node->getRegionOfDefinition(ctx));
    if (live.empty()) return out;

    const core::Hash key = nodeHash(*node, ctx);
    const std::vector<image::TileCoord> tiles = tilesOf(live);
    // Tiles are disjoint, so each task copies into its own part of `out`.
    detail::parallelFor(static_cast<int>(tiles.size()), [&](int i) {
        ctx.throwIfCancelled();
        const TilePtr tile = getTile(*node, ctx, key, tiles[static_cast<std::size_t>(i)]);
        out.copyFrom(*tile, live);
    });
    return out;
}

TileView Evaluator::viewIn(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi) {
    node = resolveIdentity(node, ctx);
    if (!node) return {};
    const core::Box2i bounds = roi.intersect(node->getRegionOfDefinition(ctx));
    image::ChannelSet channels = node->getChannels(ctx);
    if (bounds.empty()) return TileView({}, std::move(channels), {});

    const core::Hash key = nodeHash(*node, ctx);
    const std::vector<image::TileCoord> coords = tilesOf(bounds);
    std::vector<TilePtr> tiles(coords.size());  // row-major, as TileView expects
    // Cached tiles first, on this thread: a view of cached tiles copies nothing, so handing the
    // lookups to other threads costs more than they take (waking workers: ~40 us per 2K view).
    std::vector<std::size_t> missing;
    for (std::size_t k = 0; k < coords.size(); ++k)
        if (!(tiles[k] = cache_.find(tileKey(key, coords[k])))) missing.push_back(k);
    detail::parallelFor(static_cast<int>(missing.size()), [&](int i) {
        const std::size_t k = missing[static_cast<std::size_t>(i)];
        tiles[k] = getTile(*node, ctx, key, coords[k]);
    });
    return TileView(bounds, std::move(channels), std::move(tiles));
}

const graph::Node* Evaluator::resolveIdentity(const graph::Node* node, const graph::RenderContext& ctx) {
    while (node) {
        const auto id = node->isIdentity(ctx);
        if (!id) break;
        assert(*id >= 0 && *id < node->inputCount());
        node = node->input(*id);
    }
    return node;
}

core::Hash Evaluator::nodeHash(const graph::Node& node, const graph::RenderContext& ctx) const {
    // TODO: memoise per request; diamond-shaped graphs and multi-frame nodes rehash shared upstream
    // nodes (a node reading 21 frames hashes its upstream chain 21 times).
    core::Hasher h;
    h.add(node.typeName());
    h.add(ctx.frame);
    node.hashParams(h, ctx);
    const InputFrames frames(node, ctx);
    h.add(node.inputCount());
    for (int i = 0; i < node.inputCount(); ++i) {
        const graph::Node* in = node.input(i);
        const std::span<const double> fs = frames(i);
        if (frames.custom()) h.add(fs.size());  // default: one frame per input, nothing to delimit
        // Upstream at every frame read: a change at frame-1 must change this key. The upstream
        // hash already includes its frame, so the frame value itself isn't hashed again.
        for (double f : fs) h.add(in ? nodeHash(*in, atFrame(ctx, f)) : core::Hash{0});
    }
    return h.value();
}

TilePtr Evaluator::getTile(const graph::Node& node, const graph::RenderContext& ctx, core::Hash nodeKey,
                           image::TileCoord t) {
    const core::Hash key = tileKey(nodeKey, t);
    if (TilePtr hit = cache_.find(key)) return hit;

    // Join the render of this tile if one is running, else start it. A whole-image node renders
    // all its tiles at once, so its renders are keyed by the node. Under the lock, the cache is
    // checked again: a render inserts its tiles before it leaves the map, so a tile is always in
    // one of the two (or evicted, and then rendering it again is right).
    const bool whole = node.rendersWholeImage();
    const core::Hash flightKey = whole ? nodeKey : key;
    std::shared_ptr<InFlight> flight;
    {
        std::lock_guard lock(inFlightMutex_);
        if (auto it = inFlight_.find(flightKey); it != inFlight_.end()) {
            flight = it->second;
        } else {
            if (TilePtr hit = cache_.find(key)) return hit;
            flight = std::make_shared<InFlight>();
            inFlight_.emplace(flightKey, flight);
        }
    }

    detail::callOnce(flight->once, [&] {
        ctx.throwIfCancelled();
        // Leaves the map when done, and also when the render throws (callers that already hold
        // the entry then retry the render themselves).
        struct Leave {
            Evaluator& ev;
            core::Hash k;
            const InFlight* f;
            ~Leave() {
                std::lock_guard lock(ev.inFlightMutex_);
                if (auto it = ev.inFlight_.find(k); it != ev.inFlight_.end() && it->second.get() == f) ev.inFlight_.erase(it);
            }
        } leave{*this, flightKey, flight.get()};

        const core::Box2i rod = node.getRegionOfDefinition(ctx);
        if (whole) {
            // One render of the whole RoD, cut into tiles; all of them go into the cache.
            const std::shared_ptr<image::ImageBuffer> image = render(node, ctx, rod);
            // Cut in parallel: at 2K that's ~50 MB to allocate and copy.
            const std::vector<image::TileCoord> coords = tilesOf(rod);
            std::vector<TilePtr> cut(coords.size());
            detail::parallelFor(static_cast<int>(coords.size()), [&](int i) {
                const core::Box2i box = image::tileBox(coords[static_cast<std::size_t>(i)]).intersect(rod);
                auto tile = std::make_shared<image::ImageBuffer>(box, image->channels());
                tile->copyFrom(*image, box);
                cut[static_cast<std::size_t>(i)] = std::move(tile);
            });
            for (std::size_t i = 0; i < coords.size(); ++i) {
                cache_.insert(tileKey(nodeKey, coords[i]), cut[i], ownerKey(node, ctx), nodeKey);
                flight->tiles.emplace_back(coords[i], std::move(cut[i]));
            }
        } else {
            TilePtr tile = render(node, ctx, image::tileBox(t).intersect(rod));
            cache_.insert(key, tile, ownerKey(node, ctx), nodeKey);
            flight->tiles.emplace_back(t, std::move(tile));
        }
    });

    for (const auto& [c, tile] : flight->tiles)
        if (c == t) return tile;
    assert(false && "a render produced every tile it was asked for");
    return nullptr;
}

namespace {

// A render's output, cleared (pixels a node doesn't write are 0) unless the node writes every
// pixel. A whole image is cleared in parallel: at 2K, 5 channels, that's ~40 MB (~19 ms on one thread).
std::shared_ptr<image::ImageBuffer> outputBuffer(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box) {
    if (node.writesEveryPixel(ctx))
        return std::make_shared<image::ImageBuffer>(box, node.getChannels(ctx), image::ImageBuffer::Uninitialized{});
    if (!node.rendersWholeImage()) return std::make_shared<image::ImageBuffer>(box, node.getChannels(ctx));
    auto out = std::make_shared<image::ImageBuffer>(box, node.getChannels(ctx), image::ImageBuffer::Uninitialized{});
    constexpr int kRows = 64;
    const int bands = (box.height() + kRows - 1) / kRows;
    detail::parallelFor(bands * out->channelCount(), [&](int i) {
        const int c = i / bands, y1 = box.y1 + (i % bands) * kRows, y2 = std::min(y1 + kRows, box.y2);
        std::fill(out->row(c, y1), out->row(c, y1) + std::size_t(y2 - y1) * std::size_t(box.width()), 0.0f);
    });
    return out;
}

}  // namespace

std::vector<TileView> Evaluator::inputViews(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box) {
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, box);
    const InputFrames frames(node, ctx);
    std::vector<std::pair<int, double>> reads;  // (input, frame)
    for (int i = 0; i < node.inputCount(); ++i)
        for (double f : frames(i)) reads.emplace_back(i, f);
    std::vector<TileView> views(reads.size());
    detail::parallelFor(static_cast<int>(reads.size()), [&](int k) {
        const auto [input, frame] = reads[static_cast<std::size_t>(k)];
        const core::Box2i roi = static_cast<std::size_t>(input) < rois.size() ? rois[static_cast<std::size_t>(input)] : core::Box2i{};
        views[static_cast<std::size_t>(k)] = viewIn(node.input(input), atFrame(ctx, frame), roi);
    });
    return views;
}

core::Box2i Evaluator::sampleBox(const core::Box2i& box, int step) {
    if (box.empty()) return {};
    auto ceilDiv = [&](int v) { return -image::floorDiv(-v, step); };
    return {ceilDiv(box.x1), ceilDiv(box.y1), ceilDiv(box.x2), ceilDiv(box.y2)};
}

image::ImageBuffer Evaluator::sampled(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step) {
    if (step < 1) throw std::invalid_argument("Evaluator::sampled: step must be >= 1");
    image::ImageBuffer out;
    arena_->execute([&] {
        node = resolveIdentity(node, ctx);
        if (!node) {
            out = image::ImageBuffer(sampleBox(roi, step), {});
            return;
        }
        const core::Box2i sb = sampleBox(roi.intersect(node->getRegionOfDefinition(ctx)), step);
        out = image::ImageBuffer(sb, node->getChannels(ctx));
        if (sb.empty()) return;
        // The full-resolution box the samples span.
        const core::Box2i full{sb.x1 * step, sb.y1 * step, (sb.x2 - 1) * step + 1, (sb.y2 - 1) * step + 1};
        const int strips = (sb.height() + kStripRows - 1) / kStripRows;
        auto strip = [&](int i) { return core::Box2i{sb.x1, sb.y1 + i * kStripRows, sb.x2, std::min(sb.y1 + (i + 1) * kStripRows, sb.y2)}; };
        const auto* viewNode = node->inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(node) : nullptr;
        if (viewNode && viewNode->rendersSampled(ctx)) {
            const std::vector<TileView> views = inputViews(*node, ctx, full);
            detail::parallelFor(strips, [&](int i) {
                ctx.throwIfCancelled();
                viewNode->renderSampledViews(ctx, views, out, strip(i), step);
            });
            return;
        }
        // Render through the cache, then pick the samples.
        const TileView v = viewIn(node, ctx, full);
        const int channels = out.channelCount();
        detail::parallelFor(strips, [&](int i) {
            const core::Box2i r = strip(i);
            for (int j = r.y1; j < r.y2; ++j)
                for (int c = 0; c < channels; ++c) {
                    float* row = out.row(c, j) - sb.x1;
                    for (int k = r.x1; k < r.x2; ++k) row[k] = v.at(c, k * step, j * step);
                }
        });
    });
    return out;
}

std::shared_ptr<image::ImageBuffer> Evaluator::render(const graph::Node& node, const graph::RenderContext& ctx,
                                                      const core::Box2i& box) {
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, box);
    const InputFrames frames(node, ctx);
    auto roiOf = [&](int i) { return static_cast<std::size_t>(i) < rois.size() ? rois[static_cast<std::size_t>(i)] : core::Box2i{}; };

    // Every (input, frame) this render reads, flattened in getFramesNeeded() order. They are
    // fetched in parallel, and each fetch is parallel over its tiles: a reprojection's 21 frames
    // of 15 tiles are 315 tasks, not 21 rounds of 15.
    struct Read {
        int input;
        double frame;
    };
    std::vector<Read> reads;
    for (int i = 0; i < node.inputCount(); ++i)
        for (double f : frames(i)) reads.push_back({i, f});
    const int n = static_cast<int>(reads.size());
    auto readAt = [&](int k) { return reads[static_cast<std::size_t>(k)]; };

    // Inputs first, then the output buffer: allocating in this order lets the allocator reuse the
    // previous tile's (already faulted-in) input memory; the reverse order made cold renders ~1.6x slower.
    std::shared_ptr<image::ImageBuffer> out;
    if (node.inputAccess() == graph::InputAccess::Views) {
        const std::vector<TileView> views = inputViews(node, ctx, box);
        out = outputBuffer(node, ctx, box);
        const auto& viewNode = static_cast<const graph::ViewNode&>(node);
        if (node.rendersWholeImage()) {
            ctx.throwIfCancelled();
            viewNode.renderTileViews(ctx, views, *out, box);
        } else {
            // Strips of rows, in parallel, sharing the tile's views and output buffer: heavy
            // kernels (reprojection, warps) would leave threads idle with whole tiles (720p is
            // 15 tiles for 12 threads).
            const int strips = (box.height() + kStripRows - 1) / kStripRows;
            detail::parallelFor(strips, [&](int i) {
                ctx.throwIfCancelled();
                const int y1 = box.y1 + i * kStripRows;
                viewNode.renderTileViews(ctx, views, *out, core::Box2i{box.x1, y1, box.x2, std::min(y1 + kStripRows, box.y2)});
            });
        }
    } else {
        std::vector<image::ImageBuffer> inputs(reads.size());
        detail::parallelFor(n, [&](int k) {
            inputs[static_cast<std::size_t>(k)] =
                readRegionIn(node.input(readAt(k).input), atFrame(ctx, readAt(k).frame), roiOf(readAt(k).input));
        });
        out = outputBuffer(node, ctx, box);
        ctx.throwIfCancelled();
        node.renderTile(ctx, inputs, *out);
    }
    return out;
}

}  // namespace tc::render
