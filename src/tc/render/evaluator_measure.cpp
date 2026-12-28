// Evaluator::measure: a node's measured values (graph/measure.h) over its whole image at full
// resolution, in pieces on the evaluator's threads, kept by measure key.
#include <algorithm>
#include <atomic>
#include <set>
#include <stdexcept>
#include <string>

#include "tc/graph/hash_memo.h"
#include "tc/graph/measure.h"
#include "tc/image/tile.h"
#include "tc/render/evaluator.h"
#include "tc/render/measure_table.h"
#include "tc/render/parallel.h"

namespace tc::render {

namespace {

graph::RenderContext atFrame(graph::RenderContext ctx, double frame) {
    ctx.frame = frame;
    return ctx;
}

// The error of a file missing at ctx.frame from what `node`'s image is made of, or empty. Also
// when the rest of the image is there: a total without that file would look like an answer.
std::string missingImage(const graph::Node& node, const graph::RenderContext& ctx, std::set<std::pair<const graph::Node*, double>>& seen) {
    if (!seen.emplace(&node, ctx.frame).second) return {};
    if (std::string e = node.readError(ctx); !e.empty()) return e;
    if (const auto id = node.isIdentity(ctx)) {  // a disabled node: only the input it passes
        const graph::Node* in = node.input(*id);
        return in ? missingImage(*in, ctx, seen) : std::string();
    }
    const auto frames = node.getFramesNeeded(ctx);
    for (int i = 0; i < node.inputCount(); ++i) {
        const graph::Node* in = node.input(i);
        if (!in) continue;
        const std::vector<double> at = frames ? (*frames)[static_cast<std::size_t>(i)] : std::vector<double>{ctx.frame};
        for (double f : at)
            if (std::string e = missingImage(*in, atFrame(ctx, f), seen); !e.empty()) return e;
    }
    return {};
}

// The same for what a measurement reads, its first input (the bounds) included.
std::string missingImage(const graph::Measurable& m, const graph::Node& node, const graph::RenderContext& ctx) {
    if (!m.measures(ctx)) return {};
    std::set<std::pair<const graph::Node*, double>> seen;
    if (const graph::Node* first = node.inputCount() > 0 ? node.input(0) : nullptr)
        if (std::string e = missingImage(*first, ctx, seen); !e.empty()) return e;
    const graph::FramesNeeded frames = m.measureFrames(ctx);
    for (std::size_t i = 0; i < frames.size(); ++i)
        if (const graph::Node* in = node.input(static_cast<int>(i)))
            for (double f : frames[i])
                if (std::string e = missingImage(*in, atFrame(ctx, f), seen); !e.empty()) return e;
    return {};
}

}  // namespace

struct Evaluator::Measuring {
    // A measurement in progress: threads that need it join it, as they join a tile's render.
    struct Flight {
        detail::OnceFlag once;
        MeasureTable::Values values;
    };
    struct Source final : graph::MeasureSource {
        Evaluator& ev;
        bool render;
        Source(Evaluator& e, bool r) : ev(e), render(r) {}
        core::Hash key(const graph::Node& node, const graph::RenderContext& ctx) const override { return ev.measureKey(node, ctx); }
        std::shared_ptr<const graph::MeasureValues> values(const graph::Node& node, const graph::RenderContext& ctx) const override {
            if (render) return ev.measure(node, ctx);
            const graph::Measurable* m = node.measurable();
            if (!m) return nullptr;
            if (auto zero = ev.zeroMeasure(*m, node, ctx)) return missingImage(*m, node, ctx).empty() ? zero : nullptr;
            return ev.measuring_->table.find(ev.measureKey(node, ctx));
        }
    };

    explicit Measuring(Evaluator& ev) : rendering(ev, true), known(ev, false) {}
    MeasureTable table;
    std::mutex mutex;
    std::unordered_map<core::Hash, std::shared_ptr<Flight>> flights;
    std::atomic<std::size_t> runs{0};
    Source rendering, known;
};

std::unique_ptr<Evaluator::Measuring, Evaluator::DeleteMeasuring> Evaluator::makeMeasuring(Evaluator& ev) {
    return std::unique_ptr<Measuring, DeleteMeasuring>(new Measuring(ev));
}
void Evaluator::DeleteMeasuring::operator()(Measuring* m) const { delete m; }

const graph::MeasureSource& Evaluator::knownMeasures() const { return measuring_->known; }
const graph::MeasureSource& Evaluator::renderingMeasures() const { return measuring_->rendering; }
std::size_t Evaluator::measuresRun() const { return measuring_->runs; }

core::Hash Evaluator::measureKey(const graph::Node& node, const graph::RenderContext& ctx) const {
    if (!ctx.hashes || !ctx.measures) {
        graph::HashMemo memo;
        graph::RenderContext c = ctx;
        if (!c.hashes) c.hashes = &memo;
        if (!c.measures) c.measures = &measuring_->rendering;
        return measureKey(node, c);
    }
    core::Hash key;
    if (ctx.hashes->findMeasure(&node, ctx.frame, key)) return key;
    core::Hasher h;
    h.add("measure").add(node.typeName());
    const graph::Measurable* m = node.measurable();
    if (m && m->measures(ctx)) {
        h.add(ctx.frame);
        m->hashMeasure(h, ctx);
        // The first input sets the bounds, whatever the measurement reads of it.
        const graph::Node* first = node.inputCount() > 0 ? node.input(0) : nullptr;
        h.add(first ? nodeHash(*first, ctx) : core::Hash{0});
        const graph::FramesNeeded frames = m->measureFrames(ctx);
        h.add(frames.size());
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const graph::Node* in = node.input(static_cast<int>(i));
            h.add(frames[i].size());
            for (double f : frames[i]) h.add(in ? nodeHash(*in, atFrame(ctx, f)) : core::Hash{0});
        }
    } else {
        h.add("zero").add(m ? m->outputs().size() : std::size_t(0));
    }
    ctx.hashes->insertMeasure(&node, ctx.frame, h.value());
    return h.value();
}

std::shared_ptr<const graph::MeasureValues> Evaluator::zeroMeasure(const graph::Measurable& m, const graph::Node& node,
                                                                   const graph::RenderContext& ctx) const {
    if (m.measures(ctx) && !node.getRegionOfDefinition(ctx).empty()) return nullptr;
    const auto& outs = m.outputs();
    return std::make_shared<const graph::MeasureValues>(
        outs.empty() ? std::size_t(0) : static_cast<std::size_t>(outs.back().first + outs.back().components), 0.0);
}

std::shared_ptr<const graph::MeasureValues> Evaluator::measure(const graph::Node& node, const graph::RenderContext& ctx0) {
    const graph::Measurable* m = node.measurable();
    if (!m) return nullptr;
    graph::HashMemo memo;
    graph::RenderContext ctx = ctx0;
    if (!ctx.hashes) ctx.hashes = &memo;
    // Measuring renders what it reads, also when a known-only source came with the context.
    ctx.measures = &measuring_->rendering;
    if (auto zero = zeroMeasure(*m, node, ctx)) {
        if (const std::string e = missingImage(*m, node, ctx); !e.empty()) throw std::runtime_error(e);
        return zero;
    }

    Measuring& s = *measuring_;
    const core::Hash key = measureKey(node, ctx);
    if (auto v = s.table.find(key)) return v;
    // Join the measurement of this key if one is running, else start it. The table is checked
    // again under the lock: a measurement stores its values before it leaves the map.
    std::shared_ptr<Measuring::Flight> flight;
    {
        const std::lock_guard lock(s.mutex);
        if (const auto it = s.flights.find(key); it != s.flights.end()) {
            flight = it->second;
        } else {
            if (auto v = s.table.find(key)) return v;
            flight = std::make_shared<Measuring::Flight>();
            s.flights.emplace(key, flight);
        }
    }
    arena_->execute([&] {
        detail::callOnce(flight->once, [&] {
            // Leaves the map also when it throws (threads that hold the entry then retry).
            struct Leave {
                Measuring& s;
                core::Hash key;
                const Measuring::Flight* f;
                ~Leave() {
                    const std::lock_guard lock(s.mutex);
                    if (const auto it = s.flights.find(key); it != s.flights.end() && it->second.get() == f) s.flights.erase(it);
                }
            } leave{s, key, flight.get()};
            ctx.throwIfCancelled();
            if (const std::string e = missingImage(*m, node, ctx); !e.empty()) throw std::runtime_error(e);
            ++s.runs;
            flight->values = std::make_shared<const graph::MeasureValues>(runMeasure(*m, node, ctx));
            s.table.insert(key, flight->values);
        });
    });
    return flight->values;
}

void Evaluator::measureOwn(const graph::Node& node, const graph::RenderContext& ctx) {
    if (const graph::Measurable* m = node.measurable(); m)
        for (double f : m->ownOutputFrames(ctx)) (void)measure(node, atFrame(ctx, f));
}

graph::MeasureValues Evaluator::runMeasure(const graph::Measurable& m, const graph::Node& node, const graph::RenderContext& ctx) {
    const core::Box2i rod = node.getRegionOfDefinition(ctx);
    const auto& outs = m.outputs();
    const std::size_t slots = static_cast<std::size_t>(outs.back().first + outs.back().components);

    std::vector<std::pair<int, double>> reads;  // (input, frame)
    const graph::FramesNeeded frames = m.measureFrames(ctx);
    for (std::size_t i = 0; i < frames.size(); ++i)
        for (double f : frames[i]) reads.emplace_back(static_cast<int>(i), f);
    const std::vector<image::ChannelSet> channels = m.measureChannels(ctx);

    // The pieces: strips of the tiles, the same for any thread count, so sums round the same.
    std::vector<core::Box2i> tiles;
    std::vector<std::size_t> firstPiece;
    std::size_t count = 0;
    image::forEachTile(rod, [&](image::TileCoord t) {
        const core::Box2i b = image::tileBox(t).intersect(rod);
        tiles.push_back(b);
        firstPiece.push_back(count);
        count += static_cast<std::size_t>((b.height() + kStripRows - 1) / kStripRows);
    });
    std::vector<std::vector<core::MeasureSlot>> pieces(count);
    detail::parallelFor(static_cast<int>(tiles.size()), [&](int t) {
        ctx.throwIfCancelled();
        const core::Box2i& box = tiles[static_cast<std::size_t>(t)];
        const std::vector<core::Box2i> rois = m.measureRegions(ctx, box);
        std::vector<TileView> views(reads.size());
        detail::parallelFor(static_cast<int>(reads.size()), [&](int k) {
            const auto [input, frame] = reads[static_cast<std::size_t>(k)];
            const std::size_t in = static_cast<std::size_t>(input);
            views[static_cast<std::size_t>(k)] = viewIn(node.input(input), atFrame(ctx, frame), rois[in], &channels[in]);
        });
        detail::parallelFor((box.height() + kStripRows - 1) / kStripRows, [&](int i) {
            ctx.throwIfCancelled();
            const int y1 = box.y1 + i * kStripRows;
            std::vector<core::MeasureSlot> s(slots);
            m.measurePiece(ctx, views, {box.x1, y1, box.x2, std::min(y1 + kStripRows, box.y2)}, s);
            pieces[firstPiece[static_cast<std::size_t>(t)] + static_cast<std::size_t>(i)] = std::move(s);
        });
    });
    return m.finishMeasure(pieces);
}

}  // namespace tc::render
