#pragma once

#include <algorithm>
#include <cstdint>

namespace tc::core {

// Half-open integer pixel box: [x1, x2) x [y1, y2).
struct Box2i {
    int x1 = 0, y1 = 0, x2 = 0, y2 = 0;

    constexpr int width() const { return x2 - x1; }
    constexpr int height() const { return y2 - y1; }
    constexpr bool empty() const { return x2 <= x1 || y2 <= y1; }
    constexpr std::int64_t area() const { return empty() ? 0 : std::int64_t(width()) * height(); }
    constexpr bool contains(int x, int y) const { return x >= x1 && x < x2 && y >= y1 && y < y2; }

    constexpr Box2i intersect(const Box2i& o) const {
        return {std::max(x1, o.x1), std::max(y1, o.y1), std::min(x2, o.x2), std::min(y2, o.y2)};
    }
    constexpr Box2i unite(const Box2i& o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        return {std::min(x1, o.x1), std::min(y1, o.y1), std::max(x2, o.x2), std::max(y2, o.y2)};
    }
    constexpr Box2i translated(int dx, int dy) const { return {x1 + dx, y1 + dy, x2 + dx, y2 + dy}; }
    constexpr Box2i padded(int m) const { return {x1 - m, y1 - m, x2 + m, y2 + m}; }

    friend constexpr bool operator==(const Box2i&, const Box2i&) = default;
};

}  // namespace tc::core
