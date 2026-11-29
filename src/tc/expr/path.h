#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

// Bezier paths for `param path p;` (2026-11-29): draw(), fill(), path_distance(), path_at(),
// path_tangent(), path_length(). A path is points of 6 numbers, x y inX inY outX outY (the
// handles as offsets from the point), open or closed, in image pixels (y up). The host builds a
// PathData per path per frame (flattened, with arc lengths and a grid of segments, cached);
// both backends call the functions below with it, so they agree by construction. All the
// arithmetic is double, in tc_expr (-ffp-contract=off).
namespace tc::expr {

struct KernelArgs;

struct PathData {
    struct Seg {
        double x0, y0, x1, y1;
        double s0, len;  // arc length at its start, its length
    };
    std::vector<Seg> segs;  // the flattened path (one zero-length segment for a single point)
    bool closed = false;
    double length = 0.0;
    double bx1 = 0, by1 = 0, bx2 = 0, by2 = 0;  // bounding box of the segments
    // A grid of `cell`-pixel squares over the box, each listing the segments that touch it
    // (cellStart[c] .. cellStart[c + 1] into cellSegs); rows: the segments of the filled outline
    // (the closing segment included, index segs.size()) that cross each row of cells.
    double cell = 16.0, gx = 0, gy = 0;
    int nx = 0, ny = 0;
    std::vector<std::uint32_t> cellStart, cellSegs, rowStart, rowSegs;
    Seg closing{};  // last point -> first (fill of an open path; a closed path's is in segs)
    bool hasClosing = false;
    // A bounding-volume tree over runs of consecutive segments (path_distance anywhere: nearest
    // first, boxes farther than the best so far skipped, so the result is the exact minimum).
    struct Node {
        double x1, y1, x2, y2;
        std::uint32_t begin, end;  // segments [begin, end)
        std::int32_t left = -1, right = -1;
    };
    std::vector<Node> tree;

    // Distance from (px, py) to the path (the parts in [s0, s1] of the arc length), at least
    // `reach` meaning "farther than reach": callers ask only as far as they need.
    double distance(double px, double py, double reach, double s0, double s1) const;
    // Nonzero winding of the filled outline around (px, py).
    int winding(double px, double py) const;
    double distanceUnbounded(double px, double py) const;
};

// Flattens and indexes a path: `points` holds 6 numbers per point. Cached by the exact values:
// the same path at the same frame is built once (shared between strips and threads).
std::shared_ptr<const PathData> pathData(std::span<const double> points, bool closed);
PathData buildPath(std::span<const double> points, bool closed);  // uncached (tests)

// The script functions, by site (KernelArgs::paths[site]: a PathData, or null = empty).
float pathDraw(const KernelArgs* a, std::int32_t site, float px, float py, float width, float softness, float t0, float t1);
float pathFill(const KernelArgs* a, std::int32_t site, float px, float py, float softness);
float pathDistance(const KernelArgs* a, std::int32_t site, float px, float py);
void pathAt(const KernelArgs* a, std::int32_t site, float t, float* out);       // out[2]
void pathTangent(const KernelArgs* a, std::int32_t site, float t, float* out);  // out[2]
float pathLength(const KernelArgs* a, std::int32_t site);

// The same on a PathData (null: empty), for the host and tests.
float drawCoverage(const PathData* p, double px, double py, double width, double softness, double t0, double t1);
float fillCoverage(const PathData* p, double px, double py, double softness);
float signedDistance(const PathData* p, double px, double py);
void pointAt(const PathData* p, double t, float* out);
void tangentAt(const PathData* p, double t, float* out);

}  // namespace tc::expr
