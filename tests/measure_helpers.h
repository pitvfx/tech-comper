#pragma once

// Shared by the output param tests (test_measure*.cpp).
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/graph/measure.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"

namespace tc::measure_tests {

using core::Box2i;
using graph::RenderContext;
using nodes::Script;

// An rgba image given by a function of the pixel.
class Pixels final : public tc::graph::Node {
public:
    using Fn = std::function<void(int x, int y, double frame, float* rgba)>;
    Pixels(Box2i rod, Fn fn) : Node(0), rod_(rod), fn_(std::move(fn)) {}
    std::string_view typeName() const override { return "test.Pixels"; }
    Box2i getRegionOfDefinition(const RenderContext&) const override { return rod_; }
    tc::image::ChannelSet getChannels(const RenderContext&) const override { return tc::image::rgbaChannels(); }
    void hashParams(tc::core::Hasher& h, const RenderContext&) const override { h.add(rod_); }
    void renderTile(const RenderContext& ctx, std::span<const tc::image::ImageBuffer>, tc::image::ImageBuffer& out) const override {
        const Box2i& b = out.bounds();
        for (int y = b.y1; y < b.y2; ++y)
            for (int x = b.x1; x < b.x2; ++x) {
                float v[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                fn_(x, y, ctx.frame, v);
                for (int c = 0; c < 4; ++c) out.at(c, x, y) = v[c];
            }
    }

private:
    Box2i rod_;
    Fn fn_;
};

inline float hashValue(int x, int y, int salt = 0) {
    std::uint32_t h = std::uint32_t(x) * 73856093u ^ std::uint32_t(y) * 19349663u ^ std::uint32_t(salt) * 83492791u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xffff) / 40000.0f;  // [0, 1.64)
}
inline void hashed(int x, int y, double, float* v) {
    for (int c = 0; c < 3; ++c) v[c] = hashValue(x, y, c) - 0.3f;
}
template <class F>
void eachPixel(Box2i b, F f) {
    for (int y = b.y1; y < b.y2; ++y)
        for (int x = b.x1; x < b.x2; ++x) f(x, y);
}

inline Script& script(graph::Graph& g, const std::string& source, tc::graph::Node* input = nullptr) {
    Script& s = g.create<Script>();
    s.setSource(source);
    INFO(expr::formatDiagnostics(source, s.diagnostics()));
    REQUIRE(s.ok());
    if (input) g.connect(s, 0, input);
    return s;
}

struct Eval {
    tc::render::TileCache cache{512ull << 20};
    tc::render::Evaluator ev;
    explicit Eval(int threads = 0) : ev(cache, {.threads = threads}) {}
    std::vector<double> operator()(const tc::graph::Node& n, double frame = 1.0) { return *ev.measure(n, RenderContext{frame}); }
};

inline void ramp(int x, int y, double, float* v) {
    v[0] = float(x) * 0.01f;
    v[1] = float(y) * 0.007f;
    v[2] = 0.5f;
}

inline int differing(const tc::image::ImageBuffer& a, const tc::image::ImageBuffer& b, const Box2i& box, int step = 1) {
    int n = 0;  // a in sample units
    for (int c = 0; c < 4; ++c)
        for (int y = box.y1; y < box.y2; ++y)
            for (int x = box.x1; x < box.x2; ++x)
                n += std::bit_cast<std::uint32_t>(a.at(c, x, y)) != std::bit_cast<std::uint32_t>(b.at(c, x * step, y * step));
    return n;
}

}  // namespace tc::measure_tests
