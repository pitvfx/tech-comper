#include "tc/render/evaluator.h"

#include "tc/core/edit_epoch.h"
#include "tc/graph/hash_memo.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <string_view>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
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

// A public call's context with a hash memo and a source of measured values (the caller's if it passed them).
struct WithMemo {
    graph::HashMemo memo;
    graph::RenderContext ctx;
    WithMemo(const graph::RenderContext& c, const graph::MeasureSource& measures) : ctx(c) {
        if (!ctx.hashes) ctx.hashes = &memo;
        if (!ctx.measures) ctx.measures = &measures;
    }
};

// The reads of a node: its inputs, then (Node::readsItself) itself at earlier frames.
int readCount(const graph::Node& node) { return node.inputCount() + (node.readsItself() ? 1 : 0); }
const graph::Node* readNode(const graph::Node& node, int i) { return i < node.inputCount() ? node.input(i) : &node; }

// Resolved getFramesNeeded(): frames(i) is the list for read i. Without an override (the common
// case) every input reads ctx.frame and nothing is allocated.
class InputFrames {
public:
    InputFrames(const graph::Node& node, const graph::RenderContext& ctx)
        : custom_(node.getFramesNeeded(ctx)), self_(ctx.frame) {
        assert(!custom_ || custom_->size() == static_cast<std::size_t>(readCount(node)));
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

// One channel of one tile: the cache's unit.
core::Hash planeKey(core::Hash nodeKey, image::TileCoord c, std::string_view channel) {
    return core::Hasher().add(nodeKey).add(c.tx).add(c.ty).add(channel).value();
}

// A tile of samples (step > 1: tile coordinates in sample units) of one channel.
core::Hash planeKey(core::Hash nodeKey, image::TileCoord c, std::string_view channel, int step) {
    if (step == 1) return planeKey(nodeKey, c, channel);
    return core::Hasher().add(nodeKey).add(c.tx).add(c.ty).add(channel).add(step).add(std::string_view("sampled")).value();
}

// The node's channels that `want` asks for, in the node's order (all of them without `want`).
image::ChannelSet channelsFor(const graph::Node& node, const graph::RenderContext& ctx, const image::ChannelSet* want) {
    image::ChannelSet all = node.getChannels(ctx);
    if (!want) return all;
    image::ChannelSet out;
    for (const std::string& c : all)
        if (want->contains(c)) out.insert(c);
    return out;
}

// Feedback nodes' tiles are pinned (TileCache::Pin): the state later frames render from.
std::optional<TileCache::Pin> pinOf(const graph::Node& node, const graph::RenderContext& ctx) {
    if (!node.readsItself()) return std::nullopt;
    return TileCache::Pin{reinterpret_cast<std::uintptr_t>(&node), ctx.frame, node.readsItselfDepth()};
}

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
    image::ChannelSet channels;  // what it renders
    // Per tile it covers (one, a row of tiles, or every tile of a whole image): one plane per channel.
    std::vector<std::pair<image::TileCoord, std::vector<TilePtr>>> tiles;
};

Evaluator::Evaluator(TileCache& cache, EvaluatorOptions options)
    : cache_(cache), arena_(std::make_unique<detail::Arena>(options.threads)), interleave_(options.interleave), measuring_(makeMeasuring(*this)) {
    if (const char* v = std::getenv("TC_INTERLEAVE"); v && std::string_view(v) == "off") interleave_ = false;  // A/B
    if (const char* v = std::getenv("TC_FEEDBACK_KEYS"); v && std::string_view(v) == "off") keepFeedbackKeys_ = false;  // A/B
}

Evaluator::~Evaluator() = default;

int Evaluator::threads() const { return arena_->concurrency(); }

void Evaluator::parallelFor(int n, const std::function<void(int)>& body) {
    arena_->execute([&] { detail::parallelFor(n, body); });
}

image::ImageBuffer Evaluator::readRegion(const graph::Node* node, const graph::RenderContext& ctx,
                                         const core::Box2i& roi) {
    image::ImageBuffer out;
    const WithMemo m(ctx, renderingMeasures());
    arena_->execute([&] { out = readRegionIn(node, m.ctx, roi, nullptr); });
    return out;
}

image::ImageBuffer Evaluator::readRegion(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi,
                                         const image::ChannelSet& channels) {
    image::ImageBuffer out;
    const WithMemo m(ctx, renderingMeasures());
    arena_->execute([&] { out = readRegionIn(node, m.ctx, roi, &channels); });
    return out;
}

TileView Evaluator::view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi) {
    TileView v;
    const WithMemo m(ctx, renderingMeasures());
    arena_->execute([&] { v = viewIn(node, m.ctx, roi, nullptr); });
    return v;
}

TileView Evaluator::view(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi,
                         const image::ChannelSet& channels) {
    TileView v;
    const WithMemo m(ctx, renderingMeasures());
    arena_->execute([&] { v = viewIn(node, m.ctx, roi, &channels); });
    return v;
}

float Evaluator::sample(const graph::Node& node, const graph::RenderContext& ctx0, int x, int y,
                        std::string_view channel) {
    const WithMemo m(ctx0, renderingMeasures());
    const graph::RenderContext& ctx = m.ctx;
    // Single-tile fast path: no buffer, no view, just the cached tile of that channel.
    const graph::Node* n = resolveIdentity(&node, ctx);
    if (!n || !n->getRegionOfDefinition(ctx).contains(x, y)) return 0.0f;
    if (!n->getChannels(ctx).contains(channel)) return 0.0f;
    const image::TileCoord t{image::floorDiv(x, image::kTileSize), image::floorDiv(y, image::kTileSize)};
    float v = 0.0f;
    arena_->execute([&] {
        TilePtr plane;
        getPlanes(*n, ctx, nodeHash(*n, ctx), t, image::ChannelSet{channel}, &plane);
        v = plane->at(0, x, y);
    });
    return v;
}

image::ImageBuffer Evaluator::readRegionIn(const graph::Node* node, const graph::RenderContext& ctx,
                                           const core::Box2i& roi, const image::ChannelSet* want) {
    node = resolveIdentity(node, ctx);
    if (!node) return image::ImageBuffer(roi, {});

    const image::ChannelSet channels = channelsFor(*node, ctx, want);
    image::ImageBuffer out(roi, channels);
    const core::Box2i live = roi.intersect(node->getRegionOfDefinition(ctx));
    if (live.empty() || channels.empty()) return out;

    const core::Hash key = nodeHash(*node, ctx);
    const std::vector<image::TileCoord> tiles = tilesOf(live);
    const std::size_t nch = channels.size();
    // Tiles are disjoint, so each task copies into its own part of `out`.
    detail::parallelFor(static_cast<int>(tiles.size()), [&](int i) {
        ctx.throwIfCancelled();
        std::vector<TilePtr> planes(nch);
        getPlanes(*node, ctx, key, tiles[static_cast<std::size_t>(i)], channels, planes.data());
        const core::Box2i r = live.intersect(planes[0]->bounds());
        for (std::size_t c = 0; c < nch; ++c)
            for (int y = r.y1; y < r.y2; ++y)
                std::copy_n(planes[c]->row(0, y) + (r.x1 - planes[c]->bounds().x1), r.width(), out.row(static_cast<int>(c), y) + (r.x1 - roi.x1));
    });
    return out;
}

TileView Evaluator::viewIn(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi,
                           const image::ChannelSet* want) {
    node = resolveIdentity(node, ctx);
    if (!node) return {};
    const core::Box2i bounds = roi.intersect(node->getRegionOfDefinition(ctx));
    image::ChannelSet channels = channelsFor(*node, ctx, want);
    if (bounds.empty() || channels.empty()) return TileView({}, std::move(channels), {});

    const core::Hash key = nodeHash(*node, ctx);
    const std::vector<image::TileCoord> coords = tilesOf(bounds);
    const std::size_t nch = channels.size();
    std::vector<TilePtr> planes(coords.size() * nch);  // [tile * nch + c], tiles row-major as TileView expects
    // Cached tiles first, on this thread: a view of cached tiles copies nothing, so handing the
    // lookups to other threads costs more than they take (waking workers: ~40 us per 2K view).
    std::vector<core::Hash> keys(planes.size());
    for (std::size_t k = 0; k < coords.size(); ++k)
        for (std::size_t c = 0; c < nch; ++c) keys[k * nch + c] = planeKey(key, coords[k], channels[c]);
    std::vector<std::size_t> missing;
    if (cache_.findAll(keys, planes.data(), ctx.background) != planes.size())  // one lock for all of them
        for (std::size_t k = 0; k < coords.size(); ++k)
            for (std::size_t c = 0; c < nch; ++c)
                if (!planes[k * nch + c]) {
                    missing.push_back(k);
                    break;
                }
    detail::parallelFor(static_cast<int>(missing.size()), [&](int i) {
        const std::size_t k = missing[static_cast<std::size_t>(i)];
        getPlanes(*node, ctx, key, coords[k], channels, planes.data() + k * nch);
    });
    return TileView(bounds, std::move(channels), std::move(planes));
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
    // Memoised per request (RenderContext::hashes): each upstream node is hashed once per frame
    // however many readers, levels and frames reach it.
    if (!ctx.hashes || !ctx.measures) {
        const WithMemo m(ctx, renderingMeasures());
        return nodeHash(node, m.ctx);
    }
    core::Hash memo;
    if (ctx.hashes->find(&node, ctx.frame, memo)) return memo;
    if (node.readsItself()) {
        // Frame N's key includes frame N - 1's, and so on back to the start: hashed from the
        // bottom up (a recursion as deep as the frames since the start would overflow the stack).
        // Keys of earlier requests are reused while nothing changed (feedbackKeys).
        FeedbackKeys* kept = feedbackKeys(node);
        auto keptKey = [&](double g, core::Hash& out) {
            if (!kept) return false;
            const std::lock_guard lock(feedbackKeysMutex_);
            const auto it = kept->keys.find(std::bit_cast<std::uint64_t>(g));
            if (it == kept->keys.end()) return false;
            out = it->second;
            return true;
        };
        std::vector<double> todo{ctx.frame};
        while (!todo.empty()) {
            const double g = todo.back();
            if (ctx.hashes->find(&node, g, memo)) {
                todo.pop_back();
                continue;
            }
            if (keptKey(g, memo)) {
                ctx.hashes->insert(&node, g, memo);
                todo.pop_back();
                continue;
            }
            const InputFrames frames(node, atFrame(ctx, g));
            bool ready = true;
            for (double f : frames(node.inputCount()))
                if (f < g && !ctx.hashes->find(&node, f, memo)) {
                    todo.push_back(f);
                    ready = false;
                }
            if (!ready) continue;
            todo.pop_back();
            const core::Hash key = hashOne(node, atFrame(ctx, g));
            if (kept) {
                const std::lock_guard lock(feedbackKeysMutex_);
                if (kept->keys.size() >= kMaxFeedbackKeys) kept->keys.clear();
                kept->keys.emplace(std::bit_cast<std::uint64_t>(g), key);
            }
        }
        ctx.hashes->find(&node, ctx.frame, memo);
        return memo;
    }
    return hashOne(node, ctx);
}

Evaluator::FeedbackKeys* Evaluator::feedbackKeys(const graph::Node& node) const {
    if (!keepFeedbackKeys_) return nullptr;
    const std::uint64_t epoch = core::editEpoch();
    const std::lock_guard lock(feedbackKeysMutex_);
    FeedbackKeys& k = feedbackKeys_[&node];
    if (k.epoch != epoch) {
        // Another epoch: something may have changed anywhere upstream. Entries of other nodes
        // from older epochs (removed nodes among them) go too.
        for (auto it = feedbackKeys_.begin(); it != feedbackKeys_.end();)
            it = it->second.epoch != epoch && it->first != &node ? feedbackKeys_.erase(it) : std::next(it);
        k.keys.clear();
        k.epoch = epoch;
        // Kept only when nothing upstream follows files (inputs of inputs, without frames).
        k.keep = true;
        std::vector<const graph::Node*> todo{&node};
        std::unordered_set<const graph::Node*> seen;
        while (!todo.empty() && k.keep) {
            const graph::Node* n = todo.back();
            todo.pop_back();
            if (!seen.insert(n).second) continue;
            if (n->hashFollowsFiles()) k.keep = false;
            for (int i = 0; i < n->inputCount(); ++i)
                if (const graph::Node* in = n->input(i)) todo.push_back(in);
        }
    }
    return k.keep ? &k : nullptr;
}

core::Hash Evaluator::hashOne(const graph::Node& node, const graph::RenderContext& ctx) const {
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
    if (node.readsItself()) {  // itself at earlier frames (memoised by nodeHash before this runs)
        const std::span<const double> fs = frames(node.inputCount());
        h.add(fs.size());
        for (double f : fs) h.add(f < ctx.frame ? nodeHash(node, atFrame(ctx, f)) : core::Hash{0});
    }
    ctx.hashes->insert(&node, ctx.frame, h.value());
    return h.value();
}

void Evaluator::getPlanes(const graph::Node& node, const graph::RenderContext& ctx, core::Hash nodeKey, image::TileCoord t,
                          const image::ChannelSet& channels, TilePtr* out, int step) {
    const std::size_t nch = channels.size();
    std::vector<core::Hash> keys(nch);
    for (std::size_t c = 0; c < nch; ++c) keys[c] = planeKey(nodeKey, t, channels[c], step);
    auto lookup = [&] {  // the channels still missing (one lock for all)
        image::ChannelSet missing;
        if (cache_.findAll(keys, out, ctx.background) == nch) return missing;
        for (std::size_t c = 0; c < nch; ++c)
            if (!out[c]) missing.insert(channels[c]);
        return missing;
    };
    image::ChannelSet missing = lookup();
    if (missing.empty()) return;
    {  // the node's own settings, not upstream's: an edit upstream changes every key below it
        core::Hasher own;
        own.add(node.typeName());
        own.add(ctx.frame);
        node.hashParams(own, ctx);
        noteKey(ownerKey(node, ctx), own.value());
    }

    // The unit a miss renders: the tile, its row of tiles across the RoD, or the whole RoD; and
    // the channels: what the node renders together with the missing ones (within its channels).
    // Sampled tiles (step > 1, nodes that render sampled): the tile of samples, in sample units.
    const bool whole = step == 1 && node.rendersWholeImage(), rows = step == 1 && !whole && node.rendersTileRows();
    const core::Box2i rod = step == 1 ? node.getRegionOfDefinition(ctx) : sampleBox(node.getRegionOfDefinition(ctx), step);
    const core::Box2i box = whole ? rod
                            : rows ? core::Box2i{rod.x1, t.ty * image::kTileSize, rod.x2, (t.ty + 1) * image::kTileSize}.intersect(rod)
                                   : image::tileBox(t).intersect(rod);
    // (Within getChannels(), by the contract; in any order: renders look channels up by name.)
    image::ChannelSet render = node.channelsToRender(ctx, missing);
    for (const std::string& c : missing) render.insert(c);  // no-op unless a node left one out

    // Join the render of this unit and channels if one is running, else start it. Under the lock
    // the cache is checked again: a render inserts its tiles before it leaves the map, so a tile is
    // always in one of the two (or evicted, and then rendering it again is right).
    core::Hasher fh;
    fh.add(nodeKey).add(int(whole ? 0 : rows ? 1 : 2)).add(whole ? 0 : t.ty).add(whole || rows ? 0 : t.tx).add(step);
    render.hash(fh);
    const core::Hash flightKey = fh.value();
    std::shared_ptr<InFlight> flight;
    {
        std::lock_guard lock(inFlightMutex_);
        if (auto it = inFlight_.find(flightKey); it != inFlight_.end()) {
            flight = it->second;
        } else {
            if (lookup().empty()) return;
            flight = std::make_shared<InFlight>();
            flight->channels = render;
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

        const std::shared_ptr<image::ImageBuffer> image =
            step == 1 ? this->render(node, ctx, box, render) : renderSampled(static_cast<const graph::ViewNode&>(node), ctx, box, step, render);
        const std::vector<image::TileCoord> coords = tilesOf(box);
        const std::size_t n = render.size();
        std::vector<std::vector<TilePtr>> cut(coords.size(), std::vector<TilePtr>(n));
        if (coords.size() == 1) {
            // One tile: its planes move into the cache as they are.
            for (std::size_t c = 0; c < n; ++c) cut[0][c] = std::make_shared<image::ImageBuffer>(image->takeChannel(static_cast<int>(c)));
        } else {
            // Cut in parallel: a whole 2K image is ~50 MB to allocate and copy.
            detail::parallelFor(static_cast<int>(coords.size() * n), [&](int i) {
                const std::size_t k = static_cast<std::size_t>(i) / n, c = static_cast<std::size_t>(i) % n;
                const core::Box2i b = image::tileBox(coords[k]).intersect(box);
                auto plane = std::make_shared<image::ImageBuffer>(b, image::ChannelSet{render[c]}, image::ImageBuffer::Uninitialized{});
                for (int y = b.y1; y < b.y2; ++y)
                    std::copy_n(image->row(static_cast<int>(c), y) + (b.x1 - box.x1), b.width(), plane->row(0, y));
                cut[k][c] = std::move(plane);
            });
        }
        std::vector<std::pair<core::Hash, TilePtr>> entries;
        entries.reserve(coords.size() * n);
        for (std::size_t k = 0; k < coords.size(); ++k)
            for (std::size_t c = 0; c < n; ++c) entries.emplace_back(planeKey(nodeKey, coords[k], render[c], step), cut[k][c]);
        const auto pin = step == 1 ? pinOf(node, ctx) : std::nullopt;
        cache_.insertAll(entries, ownerKey(node, ctx), nodeKey, ctx.background, pin ? &*pin : nullptr);  // one lock
        for (std::size_t k = 0; k < coords.size(); ++k) flight->tiles.emplace_back(coords[k], std::move(cut[k]));
    });

    for (const auto& [c, planes] : flight->tiles) {
        if (c != t) continue;
        for (std::size_t i = 0; i < nch; ++i)
            if (!out[i]) {
                const int k = flight->channels.indexOf(channels[i]);
                if (k >= 0) out[i] = planes[static_cast<std::size_t>(k)];
            }
    }
    // A joined render covers what this one would have rendered (same unit and channels). Anything
    // left (evicted between the lookup and the join): look again, or render it.
    for (std::size_t i = 0; i < nch; ++i)
        if (!out[i]) return getPlanes(node, ctx, nodeKey, t, channels, out, step);
}

namespace {

// A render's output, cleared (pixels a node doesn't write are 0) unless the node writes every
// pixel. A whole image or a row of tiles is cleared in parallel: at 2K, 5 channels, that's ~40 MB (~19 ms on one thread).
std::shared_ptr<image::ImageBuffer> outputBuffer(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                                 const image::ChannelSet& channels) {
    if (node.writesEveryPixel(ctx)) return std::make_shared<image::ImageBuffer>(box, channels, image::ImageBuffer::Uninitialized{});
    if (box.area() <= std::int64_t(image::kTileSize) * image::kTileSize) return std::make_shared<image::ImageBuffer>(box, channels);
    auto out = std::make_shared<image::ImageBuffer>(box, channels, image::ImageBuffer::Uninitialized{});
    constexpr int kRows = 64;
    const int bands = (box.height() + kRows - 1) / kRows;
    detail::parallelFor(bands * out->channelCount(), [&](int i) {
        const int c = i / bands, y1 = box.y1 + (i % bands) * kRows, y2 = std::min(y1 + kRows, box.y2);
        std::fill(out->row(c, y1), out->row(c, y1) + std::size_t(y2 - y1) * std::size_t(box.width()), 0.0f);
    });
    return out;
}

}  // namespace

std::vector<TileView> Evaluator::inputViews(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                            const image::ChannelSet& channels) {
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, box);
    const std::vector<image::ChannelSet> needed = node.getChannelsNeeded(ctx, channels);
    const InputFrames frames(node, ctx);
    std::vector<std::pair<int, double>> reads;  // (input, frame)
    for (int i = 0; i < readCount(node); ++i)
        for (double f : frames(i)) reads.emplace_back(i, f);
    std::vector<TileView> views(reads.size());
    static const image::ChannelSet kNone;
    detail::parallelFor(static_cast<int>(reads.size()), [&](int k) {
        const auto [input, frame] = reads[static_cast<std::size_t>(k)];
        const std::size_t in = static_cast<std::size_t>(input);
        const core::Box2i roi = in < rois.size() ? rois[in] : core::Box2i{};
        views[static_cast<std::size_t>(k)] = viewIn(readNode(node, input), atFrame(ctx, frame), roi, in < needed.size() ? &needed[in] : &kNone);
    });
    return views;
}

std::vector<Evaluator::Source> Evaluator::inputSources(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                                       const image::ChannelSet& channels, int depth) {
    measureOwn(node, ctx);
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, box);
    const std::vector<image::ChannelSet> needed = node.getChannelsNeeded(ctx, channels);
    const InputFrames frames(node, ctx);
    std::vector<std::pair<int, double>> reads;  // (input, frame)
    for (int i = 0; i < readCount(node); ++i)
        for (double f : frames(i)) reads.emplace_back(i, f);
    std::vector<Source> sources(reads.size());
    static const image::ChannelSet kNone;
    const auto* reader = node.inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(&node) : nullptr;
    const image::TileCoord tile{image::floorDiv(box.x1, image::kTileSize), image::floorDiv(box.y1, image::kTileSize)};
    const bool oneTile = !box.empty() && image::floorDiv(box.x2 - 1, image::kTileSize) == tile.tx &&
                         image::floorDiv(box.y2 - 1, image::kTileSize) == tile.ty;
    detail::parallelFor(static_cast<int>(reads.size()), [&](int k) {
        const auto [input, frame] = reads[static_cast<std::size_t>(k)];
        const std::size_t in = static_cast<std::size_t>(input);
        const graph::RenderContext fctx = atFrame(ctx, frame);
        const image::ChannelSet& want = in < needed.size() ? needed[in] : kNone;
        Source& s = sources[static_cast<std::size_t>(k)];
        const graph::Node* src = resolveIdentity(readNode(node, input), fctx);
        const auto* srcView = src && src->inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(src) : nullptr;
        // Interleaved: a node this one reads only at its own pixels, rendering by strips, whose
        // tile box is this one's (so its strips are this one's) and that isn't cached there.
        if (interleave_ && reader && oneTile && depth < kMaxInterleaved && srcView && !want.empty() && reader->readsAtSamples(ctx, input) &&
            !srcView->rendersWholeImage() && !srcView->rendersTileRows() &&
            image::tileBox(tile).intersect(src->getRegionOfDefinition(fctx)) == box && !cached(src, fctx, box, want)) {
            const image::ChannelSet missing = channelsFor(*src, fctx, &want);
            if (!missing.empty()) {
                image::ChannelSet render = srcView->channelsToRender(fctx, missing);
                for (const std::string& c : missing) render.insert(c);
                s.node = srcView;
                s.ctx = fctx;
                s.inputs = inputSources(*srcView, fctx, box, render, depth + 1);
                // Cheap and this node isn't being edited: fused (per strip, not cached). Else into
                // its tile, cached after (an edited node's next render reads it from the cache).
                if (srcView->fusable(fctx) && srcView->writesEveryPixel(fctx) && !recentlyEdited(ownerKey(node, ctx))) {
                    s.channels = std::move(render);
                    return;
                }
                s.key = nodeHash(*src, fctx);
                s.tile = tile;
                s.buffer = outputBuffer(*srcView, fctx, box, render);
                s.view = TileView(box, render, std::vector<TilePtr>(render.size(), s.buffer));
                return;
            }
        }
        const core::Box2i roi = in < rois.size() ? rois[in] : core::Box2i{};
        s.view = viewIn(readNode(node, input), fctx, roi, &want);
    });
    return sources;
}

void Evaluator::renderInterleaved(const std::vector<Source>& sources, const core::Box2i& strip) {
    for (const Source& s : sources) {
        if (!s.node) continue;
        if (!s.buffer) {
            renderInterleaved(s.inputs, strip);
            continue;
        }
        renderInterleavedSource(s, strip);
    }
}

void Evaluator::renderInterleavedSource(const Source& s, const core::Box2i& strip) {
    if (s.prepared) {
        renderInterleaved(s.inputs, strip);
        s.node->renderFused(s.ctx, s.prepared.get(), *s.buffer, strip, 1);
        return;
    }
    std::vector<TileView> inner;
    renderStrip(s.inputs, strip, inner);
    s.node->renderTileViews(s.ctx, inner, *s.buffer, strip);
}

void Evaluator::prepareInterleaved(std::vector<Source>& sources) {
    for (Source& s : sources) {
        if (!s.node) continue;
        prepareInterleaved(s.inputs);
        if (!s.buffer) continue;
        auto reads = std::make_shared<graph::ViewNode::FusedReads>();
        if (!fusedTree(s.inputs, *reads)) continue;
        s.prepared = s.node->prepareFused(s.ctx, *reads, s.buffer->channels(), 1);
        if (s.prepared) s.reads = std::move(reads);
    }
}

void Evaluator::renderStrip(const std::vector<Source>& sources, const core::Box2i& strip, std::vector<TileView>& views) {
    views.resize(sources.size());
    for (std::size_t k = 0; k < sources.size(); ++k) {
        const Source& s = sources[k];
        if (!s.node) {
            views[k] = s.view;
            continue;
        }
        if (s.buffer) {  // interleaved: the strip of its tile
            renderInterleavedSource(s, strip);
            views[k] = s.view;
            continue;
        }
        std::vector<TileView> inner;
        renderStrip(s.inputs, strip, inner);
        // Fused: the strip's pixels of every channel in one small buffer, every channel's plane
        // pointing into it.
        auto buf = std::make_shared<image::ImageBuffer>(strip, s.channels, image::ImageBuffer::Uninitialized{});
        s.node->renderTileViews(s.ctx, inner, *buf, strip);
        views[k] = TileView(strip, s.channels, std::vector<TilePtr>(s.channels.size(), buf));
    }
}

bool Evaluator::fusedTree(const std::vector<Source>& sources, graph::ViewNode::FusedReads& out) {
    out.views.resize(sources.size());
    out.nodes.assign(sources.size(), nullptr);
    out.ctxs.resize(sources.size());
    out.inputs.resize(sources.size());
    bool any = false;
    for (std::size_t k = 0; k < sources.size(); ++k) {
        const Source& s = sources[k];
        if (!s.node) {
            out.views[k] = s.view;
            continue;
        }
        if (s.buffer) {  // interleaved: its strip is rendered into its tile first (renderInterleaved)
            out.views[k] = s.view;
            continue;
        }
        out.nodes[k] = s.node;
        out.ctxs[k] = s.ctx;
        fusedTree(s.inputs, out.inputs[k]);
        any = true;
    }
    return any;
}

void Evaluator::noteKey(core::Hash owner, core::Hash key) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(keysMutex_);
    if (keys_.size() > 4096)  // forget nodes not edited lately
        for (auto it = keys_.begin(); it != keys_.end();)
            it = now - it->second.changed > std::chrono::duration<double>(kEditedSeconds) ? keys_.erase(it) : std::next(it);
    KeySeen& k = keys_[owner];
    if (k.key == key) return;
    if (k.key != 0) k.changed = now;
    k.key = key;
}

bool Evaluator::recentlyEdited(core::Hash owner) {
    std::lock_guard lock(keysMutex_);
    const auto it = keys_.find(owner);
    return it != keys_.end() && it->second.changed != std::chrono::steady_clock::time_point{} &&
           std::chrono::steady_clock::now() - it->second.changed < std::chrono::duration<double>(kEditedSeconds);
}

void Evaluator::cacheSources(std::vector<Source>& sources) {
    for (Source& s : sources) {
        if (!s.node) continue;
        s.prepared.reset();
        s.reads.reset();
        cacheSources(s.inputs);
        if (!s.buffer) continue;  // fused
        s.view = {};  // the buffer's last user: its planes move into the cache
        const image::ChannelSet channels = s.buffer->channels();
        std::vector<std::pair<core::Hash, TilePtr>> entries;
        for (int c = 0; c < static_cast<int>(channels.size()); ++c)
            entries.emplace_back(planeKey(s.key, s.tile, channels[static_cast<std::size_t>(c)]),
                                 std::make_shared<image::ImageBuffer>(s.buffer->takeChannel(c)));
        const auto pin = pinOf(*s.node, s.ctx);
        cache_.insertAll(entries, ownerKey(*s.node, s.ctx), s.key, s.ctx.background, pin ? &*pin : nullptr);
        s.buffer.reset();
    }
}

core::Box2i Evaluator::sampleBox(const core::Box2i& box, int step) {
    if (box.empty()) return {};
    auto ceilDiv = [&](int v) { return -image::floorDiv(-v, step); };
    return {ceilDiv(box.x1), ceilDiv(box.y1), ceilDiv(box.x2), ceilDiv(box.y2)};
}

bool Evaluator::cached(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, const image::ChannelSet& want) {
    node = resolveIdentity(node, ctx);
    if (!node) return true;
    const core::Box2i bounds = roi.intersect(node->getRegionOfDefinition(ctx));
    const image::ChannelSet channels = channelsFor(*node, ctx, &want);
    if (bounds.empty() || channels.empty()) return true;
    const core::Hash key = nodeHash(*node, ctx);
    const std::vector<image::TileCoord> coords = tilesOf(bounds);
    std::vector<core::Hash> keys;
    keys.reserve(coords.size() * channels.size());
    for (const image::TileCoord& t : coords)
        for (const std::string& c : channels) keys.push_back(planeKey(key, t, c));
    std::vector<TilePtr> found(keys.size());
    return cache_.findAll(keys, found.data(), ctx.background) == keys.size();
}

TileView Evaluator::stridedSamples(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& full, int step,
                                const image::ChannelSet& want) {
    // Per grid tile of the view, the samples inside it, rendered on their own (a small buffer from
    // the plane pool, warm: whole-image buffers are fresh memory, and faulting it in cost more than
    // the samples) and stored strided: sample row j of the tile at block row j, its sample i at
    // column i * step, so that slot (x1, y1, stride = columns) finds each sampled pixel where any
    // view would.
    const int tx1 = image::floorDiv(full.x1, image::kTileSize), ty1 = image::floorDiv(full.y1, image::kTileSize);
    const int tilesX = image::floorDiv(full.x2 - 1, image::kTileSize) - tx1 + 1, tilesY = image::floorDiv(full.y2 - 1, image::kTileSize) - ty1 + 1;
    const std::size_t n = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
    std::vector<TilePtr> blocks(n);
    std::vector<TileView::SlotDesc> slots(n);
    std::vector<image::ChannelSet> channels(n);
    auto firstOnGrid = [&](int lo, int origin) { return origin + std::max(0, -image::floorDiv(-(lo - origin), step)) * step; };
    detail::parallelFor(static_cast<int>(n), [&](int t) {
        ctx.throwIfCancelled();
        const core::Box2i tile = image::tileBox({tx1 + t % tilesX, ty1 + t / tilesX}).intersect(full);
        const int x1 = firstOnGrid(tile.x1, full.x1), y1 = firstOnGrid(tile.y1, full.y1);
        if (x1 >= tile.x2 || y1 >= tile.y2) return;  // no sample in this tile
        const core::Box2i box{x1, y1, tile.x2, tile.y2};
        const image::ImageBuffer samples = sampledIn(&node, ctx, box, step, &want);
        const core::Box2i& sb = samples.bounds();
        const int cols = sb.width(), rows = sb.height(), nch = samples.channelCount();
        auto block = std::make_shared<image::ImageBuffer>(core::Box2i{0, 0, cols * step, rows}, samples.channels(), image::ImageBuffer::Uninitialized{});
        for (int c = 0; c < nch; ++c)
            for (int j = 0; j < rows; ++j) {
                const float* from = samples.row(c, sb.y1 + j);
                float* to = block->row(c, j);
                for (int i = 0; i < cols; ++i) to[std::size_t(i) * std::size_t(step)] = from[i];
            }
        slots[static_cast<std::size_t>(t)] = {x1, y1, cols, 0, 0};
        channels[static_cast<std::size_t>(t)] = samples.channels();
        blocks[static_cast<std::size_t>(t)] = std::move(block);
    });
    image::ChannelSet chs;
    for (const image::ChannelSet& c : channels)
        if (!c.empty()) {
            chs = c;
            break;
        }
    return TileView::withSlots(full, std::move(chs), std::move(blocks), std::move(slots));
}

image::ImageBuffer Evaluator::sampled(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step) {
    image::ImageBuffer out;
    const WithMemo m(ctx, renderingMeasures());
    arena_->execute([&] { out = sampledIn(node, m.ctx, roi, step, nullptr); });
    return out;
}

image::ImageBuffer Evaluator::sampled(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step,
                                      const image::ChannelSet& channels) {
    image::ImageBuffer out;
    const WithMemo m(ctx, renderingMeasures());
    arena_->execute([&] { out = sampledIn(node, m.ctx, roi, step, &channels); });
    return out;
}

TileView Evaluator::sampledTiles(const graph::Node* node, const graph::RenderContext& ctx0, const core::Box2i& roi, int step,
                                 const image::ChannelSet& want) {
    if (step < 1) throw std::invalid_argument("Evaluator::sampledTiles: step must be >= 1");
    const WithMemo m(ctx0, renderingMeasures());
    const graph::RenderContext& ctx = m.ctx;
    if (step == 1) return view(node, ctx, roi, want);
    TileView v;
    arena_->execute([&] {
        node = resolveIdentity(node, ctx);
        if (!node) return;
        const core::Box2i sb = sampleBox(roi.intersect(node->getRegionOfDefinition(ctx)), step);
        image::ChannelSet channels = channelsFor(*node, ctx, &want);
        if (sb.empty() || channels.empty()) {
            v = TileView({}, std::move(channels), {});
            return;
        }
        const auto* viewNode = node->inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(node) : nullptr;
        if (viewNode && viewNode->rendersSampled(ctx)) {
            const core::Hash key = nodeHash(*node, ctx);
            const std::vector<image::TileCoord> coords = tilesOf(sb);
            const std::size_t nch = channels.size();
            std::vector<TilePtr> planes(coords.size() * nch);
            std::vector<core::Hash> keys(planes.size());
            for (std::size_t k = 0; k < coords.size(); ++k)
                for (std::size_t c = 0; c < nch; ++c) keys[k * nch + c] = planeKey(key, coords[k], channels[c], step);
            if (cache_.findAll(keys, planes.data(), ctx.background) != planes.size()) {
                std::vector<std::size_t> missing;
                for (std::size_t k = 0; k < coords.size(); ++k)
                    for (std::size_t c = 0; c < nch; ++c)
                        if (!planes[k * nch + c]) {
                            missing.push_back(k);
                            break;
                        }
                detail::parallelFor(static_cast<int>(missing.size()), [&](int i) {
                    ctx.throwIfCancelled();
                    const std::size_t k = missing[static_cast<std::size_t>(i)];
                    getPlanes(*node, ctx, key, coords[k], channels, planes.data() + k * nch, step);
                });
            }
            v = TileView(sb, std::move(channels), std::move(planes));
            return;
        }
        // Others: the subsampled buffer, as one block every tile slot points into.
        auto buf = std::make_shared<image::ImageBuffer>(sampledIn(node, ctx, roi, step, &want));
        const int tilesX = image::floorDiv(sb.x2 - 1, image::kTileSize) - image::floorDiv(sb.x1, image::kTileSize) + 1;
        const int tilesY = image::floorDiv(sb.y2 - 1, image::kTileSize) - image::floorDiv(sb.y1, image::kTileSize) + 1;
        const std::size_t n = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
        std::vector<TilePtr> blocks(n, buf);
        std::vector<TileView::SlotDesc> slots(n, TileView::SlotDesc{sb.x1, sb.y1, sb.width(), 0, 0});
        v = TileView::withSlots(sb, buf->channels(), std::move(blocks), std::move(slots));
    });
    return v;
}

image::ImageBuffer Evaluator::sampledIn(const graph::Node* node, const graph::RenderContext& ctx, const core::Box2i& roi, int step,
                                        const image::ChannelSet* want) {
    if (step < 1) throw std::invalid_argument("Evaluator::sampled: step must be >= 1");
    node = resolveIdentity(node, ctx);
    if (!node) return image::ImageBuffer(sampleBox(roi, step), {});
    const core::Box2i sb = sampleBox(roi.intersect(node->getRegionOfDefinition(ctx)), step);
    image::ChannelSet channels = channelsFor(*node, ctx, want);
    if (sb.empty() || channels.empty()) return image::ImageBuffer(sb, std::move(channels));
    // The full-resolution box the samples span.
    const core::Box2i full{sb.x1 * step, sb.y1 * step, (sb.x2 - 1) * step + 1, (sb.y2 - 1) * step + 1};
    const int strips = (sb.height() + kStripRows - 1) / kStripRows;
    auto strip = [&](int i) { return core::Box2i{sb.x1, sb.y1 + i * kStripRows, sb.x2, std::min(sb.y1 + (i + 1) * kStripRows, sb.y2)}; };
    const auto* viewNode = node->inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(node) : nullptr;
    if (viewNode && viewNode->rendersSampled(ctx) && step > 1) {
        // Through the cache: tiles of samples (256 x 256 samples, in sample units), rendered when
        // missing (renderSampled), like full-resolution tiles.
        const core::Hash key = nodeHash(*node, ctx);
        const std::vector<image::TileCoord> tiles = tilesOf(sb);
        const std::size_t nch = channels.size();
        // Cleared on this thread first: a large buffer is fresh memory, and faulting it in from the
        // parallel copy below (12 threads contending in the kernel) took ~10 ms at 960x540.
        image::ImageBuffer out(sb, channels);
        detail::parallelFor(static_cast<int>(tiles.size()), [&](int i) {
            ctx.throwIfCancelled();
            std::vector<TilePtr> planes(nch);
            getPlanes(*node, ctx, key, tiles[static_cast<std::size_t>(i)], channels, planes.data(), step);
            const core::Box2i r = sb.intersect(planes[0]->bounds());
            for (std::size_t c = 0; c < nch; ++c)
                for (int y = r.y1; y < r.y2; ++y)
                    std::copy_n(planes[c]->row(0, y) + (r.x1 - planes[c]->bounds().x1), r.width(), out.row(static_cast<int>(c), y) + (r.x1 - sb.x1));
        });
        return out;
    }
    // Render through the cache, then pick the samples.
    const TileView v = viewIn(node, ctx, full, &channels);
    image::ImageBuffer out(sb, std::move(channels));
    const int nch = out.channelCount();
    detail::parallelFor(strips, [&](int i) {
        const core::Box2i r = strip(i);
        for (int j = r.y1; j < r.y2; ++j)
            for (int c = 0; c < nch; ++c) {
                float* row = out.row(c, j) - sb.x1;
                for (int k = r.x1; k < r.x2; ++k) row[k] = v.at(c, k * step, j * step);
            }
    });
    return out;
}

std::vector<Evaluator::Source> Evaluator::sampledSources(const graph::ViewNode& node, const graph::RenderContext& ctx, const core::Box2i& full,
                                                         int step, const image::ChannelSet& channels, int depth) {
    measureOwn(node, ctx);
    const std::vector<core::Box2i> rois = node.getRegionsOfInterest(ctx, full);
    const std::vector<image::ChannelSet> needed = node.getChannelsNeeded(ctx, channels);
    const InputFrames frames(node, ctx);
    std::vector<std::pair<int, double>> reads;  // (input, frame)
    for (int i = 0; i < readCount(node); ++i)
        for (double f : frames(i)) reads.emplace_back(i, f);
    std::vector<Source> sources(reads.size());
    static const image::ChannelSet kNone;
    const bool edited = recentlyEdited(ownerKey(node, ctx));
    detail::parallelFor(static_cast<int>(reads.size()), [&](int k) {
        const auto [input, frame] = reads[static_cast<std::size_t>(k)];
        const std::size_t in = static_cast<std::size_t>(input);
        const graph::RenderContext fctx = atFrame(ctx, frame);
        const image::ChannelSet& want = in < needed.size() ? needed[in] : kNone;
        Source& s = sources[static_cast<std::size_t>(k)];
        const graph::Node* src = resolveIdentity(readNode(node, input), fctx);
        const auto* srcView = src && src->inputAccess() == graph::InputAccess::Views ? static_cast<const graph::ViewNode*>(src) : nullptr;
        // Read only at the samples, the samples all inside the input (the kernel's clamp to its
        // edge never moves a read off them), and not already cached at full resolution (then the
        // cached tiles are cheaper): render the input sampled too. Only for sources that render
        // sampled themselves: the others render full tiles into the cache anyway.
        if (step > 1 && srcView && srcView->rendersSampled(fctx) && node.readsAtSamples(ctx, input) &&
            full.intersect(src->getRegionOfDefinition(fctx)) == full && !cached(src, fctx, full, want)) {
            const image::ChannelSet missing = channelsFor(*src, fctx, &want);
            // Cheap and this node isn't being edited: fused, its samples rendered per strip.
            if (interleave_ && !missing.empty() && depth < kMaxInterleaved && !edited && srcView->fusable(fctx) &&
                srcView->writesEveryPixel(fctx)) {
                image::ChannelSet render = srcView->channelsToRender(fctx, missing);
                for (const std::string& c : missing) render.insert(c);
                s.node = srcView;
                s.ctx = fctx;
                s.inputs = sampledSources(*srcView, fctx, full, step, render, depth + 1);
                s.channels = std::move(render);
                return;
            }
            s.view = stridedSamples(*src, fctx, full, step, want);
            return;
        }
        const core::Box2i roi = in < rois.size() ? rois[in] : core::Box2i{};
        s.view = viewIn(readNode(node, input), fctx, roi, &want);
    });
    return sources;
}

void Evaluator::renderSampledStrip(const std::vector<Source>& sources, const core::Box2i& strip, int step, std::vector<TileView>& views) {
    views.resize(sources.size());
    for (std::size_t k = 0; k < sources.size(); ++k) {
        const Source& s = sources[k];
        if (!s.node) {
            views[k] = s.view;
            continue;
        }
        std::vector<TileView> inner;
        renderSampledStrip(s.inputs, strip, step, inner);
        image::ImageBuffer samples(strip, s.channels, image::ImageBuffer::Uninitialized{});
        s.node->renderSampledViews(s.ctx, inner, samples, strip, step);
        // Strided as stridedSamples lays them out: sample (i, j) of the strip at row j, column
        // i * step of one block, which one slot description finds from every grid tile.
        const int cols = strip.width(), rows = strip.height(), nch = samples.channelCount();
        auto block = std::make_shared<image::ImageBuffer>(core::Box2i{0, 0, cols * step, rows}, s.channels, image::ImageBuffer::Uninitialized{});
        for (int c = 0; c < nch; ++c)
            for (int j = 0; j < rows; ++j) {
                const float* from = samples.row(c, strip.y1 + j);
                float* to = block->row(c, j);
                for (int i = 0; i < cols; ++i) to[std::size_t(i) * std::size_t(step)] = from[i];
            }
        const core::Box2i full{strip.x1 * step, strip.y1 * step, (strip.x2 - 1) * step + 1, (strip.y2 - 1) * step + 1};
        const int tilesX = image::floorDiv(full.x2 - 1, image::kTileSize) - image::floorDiv(full.x1, image::kTileSize) + 1;
        const int tilesY = image::floorDiv(full.y2 - 1, image::kTileSize) - image::floorDiv(full.y1, image::kTileSize) + 1;
        const std::size_t n = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
        views[k] = TileView::withSlots(full, s.channels, std::vector<TilePtr>(n, block),
                                       std::vector<TileView::SlotDesc>(n, TileView::SlotDesc{full.x1, full.y1, cols, 0, 0}));
    }
}

std::shared_ptr<image::ImageBuffer> Evaluator::renderSampled(const graph::ViewNode& node, const graph::RenderContext& ctx, const core::Box2i& box,
                                                             int step, const image::ChannelSet& channels) {
    // The full-resolution box the samples span.
    const core::Box2i full{box.x1 * step, box.y1 * step, (box.x2 - 1) * step + 1, (box.y2 - 1) * step + 1};
    if (node.readsItself()) warmFeedback(node, ctx, full, channels);
    const std::vector<Source> sources = sampledSources(node, ctx, full, step, channels, 0);
    const bool fused = std::any_of(sources.begin(), sources.end(), [](const Source& s) { return s.node != nullptr; });
    std::vector<TileView> shared;
    if (!fused)
        for (const Source& s : sources) shared.push_back(s.view);
    graph::ViewNode::FusedReads fusedReads;
    const auto prepared = fused && fusedTree(sources, fusedReads) ? node.prepareFused(ctx, fusedReads, channels, step) : nullptr;
    auto out = node.writesEveryPixel(ctx) ? std::make_shared<image::ImageBuffer>(box, channels, image::ImageBuffer::Uninitialized{})
                                          : std::make_shared<image::ImageBuffer>(box, channels);
    const int strips = (box.height() + kStripRows - 1) / kStripRows;
    detail::parallelFor(strips, [&](int i) {
        ctx.throwIfCancelled();
        const int y1 = box.y1 + i * kStripRows;
        const core::Box2i strip{box.x1, y1, box.x2, std::min(y1 + kStripRows, box.y2)};
        if (!fused) return node.renderSampledViews(ctx, shared, *out, strip, step);
        if (prepared) return node.renderFused(ctx, prepared.get(), *out, strip, step);
        std::vector<TileView> views;
        renderSampledStrip(sources, strip, step, views);
        node.renderSampledViews(ctx, views, *out, strip, step);
    });
    return out;
}

void Evaluator::warmFeedback(const graph::Node& node, const graph::RenderContext& ctx, const core::Box2i& box,
                             const image::ChannelSet& channels) {
    // What this render reads of its earlier frames, frame by frame down to the newest one cached
    // (or the start); then rendered forward from there, each frame reading the one before from the
    // cache. Rendered from the top instead, frame N would render N - 1 inside its render, and so
    // on: a recursion as deep as the frames since the start.
    struct Need {
        double frame;
        core::Box2i roi;
        image::ChannelSet channels;
    };
    std::vector<Need> chain;
    const int self = node.inputCount();
    graph::RenderContext c = ctx;
    core::Box2i roi = box;
    image::ChannelSet ch = channels;
    for (;;) {
        ctx.throwIfCancelled();
        const InputFrames frames(node, c);
        const std::span<const double> fs = frames(self);
        if (fs.empty()) break;
        const double g = *std::max_element(fs.begin(), fs.end());
        if (!(g < c.frame)) break;
        const graph::RenderContext gctx = atFrame(ctx, g);
        const std::vector<core::Box2i> rois = node.getRegionsOfInterest(c, roi);
        const std::vector<image::ChannelSet> needed = node.getChannelsNeeded(c, ch);
        if (rois.size() <= static_cast<std::size_t>(self) || needed.size() <= static_cast<std::size_t>(self)) break;
        const core::Box2i r = rois[static_cast<std::size_t>(self)].intersect(node.getRegionOfDefinition(gctx));
        const image::ChannelSet n = channelsFor(node, gctx, &needed[static_cast<std::size_t>(self)]);
        if (r.empty() || n.empty() || cached(&node, gctx, r, n)) break;
        chain.push_back({g, r, n});
        c = gctx;
        roi = r;
        ch = n;
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        ctx.throwIfCancelled();
        (void)viewIn(&node, atFrame(ctx, it->frame), it->roi, &it->channels);
    }
}

std::size_t Evaluator::keptFeedbackKeys(const graph::Node* node) const {
    const std::lock_guard lock(feedbackKeysMutex_);
    const auto it = feedbackKeys_.find(node);
    return it == feedbackKeys_.end() || !it->second.keep || it->second.epoch != core::editEpoch() ? 0 : it->second.keys.size();
}

void Evaluator::releaseFeedback(const graph::Node* node) {
    cache_.unpin(reinterpret_cast<std::uintptr_t>(node));
    const std::lock_guard lock(feedbackKeysMutex_);
    feedbackKeys_.erase(node);
}

std::shared_ptr<image::ImageBuffer> Evaluator::render(const graph::Node& node, const graph::RenderContext& ctx,
                                                      const core::Box2i& box, const image::ChannelSet& channels) {
    if (node.readsItself()) warmFeedback(node, ctx, box, channels);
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
    for (int i = 0; i < readCount(node); ++i)
        for (double f : frames(i)) reads.push_back({i, f});
    const int n = static_cast<int>(reads.size());
    auto readAt = [&](int k) { return reads[static_cast<std::size_t>(k)]; };

    // Inputs first, then the output buffer: allocating in this order lets the allocator reuse the
    // previous tile's (already faulted-in) input memory; the reverse order made cold renders ~1.6x slower.
    std::shared_ptr<image::ImageBuffer> out;
    if (node.inputAccess() == graph::InputAccess::Views && !node.rendersWholeImage() && !node.rendersTileRows()) {
        // Strips of rows, in parallel, sharing the tile's views and output buffer: heavy kernels
        // (reprojection, warps) would leave threads idle with whole tiles (720p is 15 tiles for
        // 12 threads). Interleaved inputs render each strip just before this node's.
        std::vector<Source> sources = inputSources(node, ctx, box, channels, 0);
        prepareInterleaved(sources);
        out = outputBuffer(node, ctx, box, channels);
        const auto& viewNode = static_cast<const graph::ViewNode&>(node);
        const bool interleaved = std::any_of(sources.begin(), sources.end(), [](const Source& s) { return s.node != nullptr; });
        std::vector<TileView> shared;
        if (!interleaved)
            for (const Source& s : sources) shared.push_back(s.view);
        graph::ViewNode::FusedReads fusedReads;
        const auto prepared = interleaved && fusedTree(sources, fusedReads) ? viewNode.prepareFused(ctx, fusedReads, channels, 1) : nullptr;
        const int strips = (box.height() + kStripRows - 1) / kStripRows;
        detail::parallelFor(strips, [&](int i) {
            ctx.throwIfCancelled();
            const int y1 = box.y1 + i * kStripRows;
            const core::Box2i strip{box.x1, y1, box.x2, std::min(y1 + kStripRows, box.y2)};
            if (!interleaved) return viewNode.renderTileViews(ctx, shared, *out, strip);
            if (prepared) {
                renderInterleaved(sources, strip);
                return viewNode.renderFused(ctx, prepared.get(), *out, strip, 1);
            }
            std::vector<TileView> views;
            renderStrip(sources, strip, views);
            viewNode.renderTileViews(ctx, views, *out, strip);
        });
        if (interleaved) cacheSources(sources);
    } else if (node.inputAccess() == graph::InputAccess::Views) {
        const std::vector<TileView> views = inputViews(node, ctx, box, channels);
        out = outputBuffer(node, ctx, box, channels);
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
        const std::vector<image::ChannelSet> needed = node.getChannelsNeeded(ctx, channels);
        static const image::ChannelSet kNone;
        std::vector<image::ImageBuffer> inputs(reads.size());
        detail::parallelFor(n, [&](int k) {
            const std::size_t in = static_cast<std::size_t>(readAt(k).input);
            inputs[static_cast<std::size_t>(k)] = readRegionIn(readNode(node, readAt(k).input), atFrame(ctx, readAt(k).frame),
                                                               roiOf(readAt(k).input), in < needed.size() ? &needed[in] : &kNone);
        });
        out = outputBuffer(node, ctx, box, channels);
        ctx.throwIfCancelled();
        node.renderTile(ctx, inputs, *out);
    }
    return out;
}

}  // namespace tc::render
