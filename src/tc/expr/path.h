#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

// Bezier paths for `param path p;` (2026-11-29): draw(), fill(), path_distance(), path_at(),
// path_tangent(), path_length(). A path is points of kPathStride numbers, x y inX inY outX outY
// (the handles as offsets from the point), width (a factor on draw's width, default 1) and
// feather (pixels, default 0: fill's edge fades out over it, inward when negative), in shapes
// (runs of points, each open or closed; 2026-11-30), in image pixels (y up). Arc length runs
// through the shapes end to end (the gaps between them don't count). The host builds a PathData per path per frame (flattened, with
// arc lengths, widths, feathers, corners and a grid of segments, cached); both backends call the
// functions below with it, so they agree by construction. All the arithmetic is double, in
// tc_expr (-ffp-contract=off).
namespace tc::expr {

struct KernelArgs;

inline constexpr int kPathStride = 8;  // numbers per point (graph::kPathComponents)

// Stroke ends and corners (draw's keywords). Round: the stroke is a union of discs along the
// path; Butt: ends cut square at the end point; Square: cut square half a width beyond it.
// Miter: corners extended to a point (up to kMiterLimit half widths from the corner, else
// Bevel); Bevel: corners cut flat.
enum class StrokeCap : std::uint8_t { Round, Butt, Square };
enum class StrokeJoin : std::uint8_t { Round, Miter, Bevel };
inline constexpr double kMiterLimit = 4.0;  // miter length / half width, as SVG's default
// draw's style operand: cap | join << 4, | kStrokeTaper when the end width is given (else the
// start width is the width all along).
inline constexpr std::int32_t strokeStyle(StrokeCap c, StrokeJoin j) { return std::int32_t(c) | std::int32_t(j) << 4; }
inline constexpr std::int32_t kStrokeTaper = 0x100;

// One shape of a path: how many points, open or closed.
struct ShapeSpec {
    std::int32_t points = 0;
    bool closed = false;
};

struct PathData {
    struct Seg {
        double x0, y0, x1, y1;
        double s0, len;  // arc length at its start, its length
        double w0, w1;   // width factors at its ends (interpolated between the points)
        double f0, f1;   // feathers at its ends
        bool cornerStart = false, cornerEnd = false;  // its ends are corners (miter / bevel joins cut them flat)
        std::uint32_t shape = 0;
    };
    struct Shape {
        std::uint32_t segBegin = 0, segEnd = 0;  // its segments
        double s0 = 0.0, length = 0.0;           // arc length at its start, its length
        bool closed = false;
    };
    // A point where the path turns (its tangents in and out differ): miter and bevel joins.
    struct Corner {
        double x, y;
        double ux, uy, vx, vy;  // unit directions in and out
        double w, s;            // width factor, arc length
        std::uint32_t shape;
    };
    std::vector<Seg> segs;  // the flattened path (one zero-length segment for a single point)
    // segs' end points alone (x0 y0 x1 y1 per segment): the distance search reads only these.
    std::vector<double> ends;
    std::vector<Corner> corners;
    std::vector<Shape> shapes;
    bool closed = false;  // every shape closed
    double length = 0.0;
    double maxWidth = 0.0, maxFeather = 0.0;  // the largest width factor and |feather|
    double minWidth = 0.0;                    // the smallest width factor (equal to maxWidth: a uniform stroke)
    double bx1 = 0, by1 = 0, bx2 = 0, by2 = 0;  // bounding box of the segments
    // A grid of `cell`-pixel squares over the box, each listing the segments that touch it
    // (cellStart[c] .. cellStart[c + 1] into cellSegs); rows: the segments of the filled outline
    // (closing segments included, index segs.size() + k for closings[k]) that cross each row of cells.
    double cell = 16.0, gx = 0, gy = 0;
    int nx = 0, ny = 0;
    std::vector<std::uint32_t> cellStart, cellSegs, rowStart, rowSegs;
    std::vector<Seg> closings;  // per open shape of two points or more: last point -> first (fill)
    std::vector<double> outlineEnds;  // x0 y0 x1 y1 of segs, then of closings (winding reads only these)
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
    // The nearest point of the filled outline within reach: its distance and the feather there
    // (false if none).
    bool nearestOutline(double px, double py, double reach, double& d, double& feather) const;
    // Nonzero winding of the filled outline around (px, py).
    int winding(double px, double py) const;
    double distanceUnbounded(double px, double py) const;
};

// Flattens and indexes a path: `points` holds kPathStride numbers per point. Cached by the exact
// values: the same path at the same frame is built once (shared between strips and threads).
std::shared_ptr<const PathData> pathData(std::span<const double> points, std::span<const ShapeSpec> shapes);
PathData buildPath(std::span<const double> points, std::span<const ShapeSpec> shapes);  // uncached (tests)
// One shape of every point.
std::shared_ptr<const PathData> pathData(std::span<const double> points, bool closed);
PathData buildPath(std::span<const double> points, bool closed);

// How draw() strokes: the width from w0 at the start of the path to w1 at its end (taper; times
// each point's width factor), the edge's softness, the part [t0, t1] of the length, cap and join.
struct StrokeStyle {
    double w0 = 1.0, w1 = 1.0;
    double softness = 1.0;
    double t0 = 0.0, t1 = 1.0;
    StrokeCap cap = StrokeCap::Round;
    StrokeJoin join = StrokeJoin::Round;
};

// The script functions, by site (KernelArgs::paths[site]: a PathData, or null = empty).
float pathDraw(const KernelArgs* a, std::int32_t site, float px, float py, float w0, float w1, float softness, float t0, float t1,
               std::int32_t style);
// rule: bit 0 the fill rule (0 nonzero winding, 1 even-odd), bits 1-2 the feather's falloff
// (FeatherFalloff).
float pathFill(const KernelArgs* a, std::int32_t site, float px, float py, float softness, std::int32_t rule);
float pathDistance(const KernelArgs* a, std::int32_t site, float px, float py);
// shape < 0: the shapes end to end (wrapped when every one is closed); else that shape (clamped
// to the ones there are; wrapped when closed).
void pathAt(const KernelArgs* a, std::int32_t site, float t, std::int32_t shape, float* out);       // out[2]
void pathTangent(const KernelArgs* a, std::int32_t site, float t, std::int32_t shape, float* out);  // out[2]
float pathLength(const KernelArgs* a, std::int32_t site, std::int32_t shape);
std::int32_t pathShapes(const KernelArgs* a, std::int32_t site);

// The same on a PathData (null: empty), for the host and tests.
float drawCoverage(const PathData* p, double px, double py, const StrokeStyle& style);
float drawCoverage(const PathData* p, double px, double py, double width, double softness, double t0, double t1);  // round
// A feather's falloff from the edge (2026-12-08): fill(p, ..., linear | smooth | smoother).
enum class FeatherFalloff : std::int32_t { Smooth = 0, Linear = 1, Smoother = 2 };
float fillCoverage(const PathData* p, double px, double py, double softness, bool evenOdd = false,
                   FeatherFalloff falloff = FeatherFalloff::Smooth);
float signedDistance(const PathData* p, double px, double py);  // signed when every shape is closed
void pointAt(const PathData* p, double t, float* out, int shape = -1);
void tangentAt(const PathData* p, double t, float* out, int shape = -1);

}  // namespace tc::expr
