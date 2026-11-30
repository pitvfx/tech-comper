#pragma once

#include <string>
#include <string_view>
#include <vector>

// Shapes for path params (2026-11-30): rectangles, ellipses, polygons, stars and SVG path data as
// points of kPathComponents numbers (x y inX inY outX outY width feather; the handles as offsets),
// for Python's tc.path and anything else that builds paths. Image coordinates (y up); every
// generator goes counter-clockwise (so reverse() of one inside another is a hole for nonzero fill).
namespace tc::graph {

struct ShapePoints {
    std::vector<double> points;  // kPathComponents numbers per point
    bool closed = true;
    int count() const;
};

// A rectangle from its lower-left corner; radius > 0 rounds its corners (clamped to half the
// shorter side).
ShapePoints rectShape(double x, double y, double width, double height, double radius = 0.0);
// An ellipse around (cx, cy), rotated by `rotation` degrees: four smooth points.
ShapePoints ellipseShape(double cx, double cy, double rx, double ry, double rotation = 0.0);
// Corner points through (x, y) pairs.
ShapePoints polygonShape(const std::vector<double>& xy, bool closed = true);
// A star of `tips` points (>= 2): radii outer and inner, the first tip up (+y), turned by `rotation` degrees.
ShapePoints starShape(double cx, double cy, double outer, double inner, int tips = 5, double rotation = 0.0);
// The same shape the other way round (handles swapped).
ShapePoints reversedShape(const ShapePoints& s);
// Scaled by (sx, sy) and rotated by `rotation` degrees about (cx, cy), then moved by (tx, ty);
// handles follow.
ShapePoints transformedShape(const ShapePoints& s, double tx, double ty, double sx, double sy, double rotation, double cx, double cy);

// SVG path data ("M 10 10 L 90 10 C ... Z"): M L H V C S Q T Z, absolute and relative; arcs (A)
// aren't supported. Each subpath is a shape (closed by Z; a closing point equal to the first
// merges into it). With flipHeight > 0, y becomes flipHeight - y (SVG is y-down). Errors: a
// message, nothing returned.
std::vector<ShapePoints> svgShapes(std::string_view d, double flipHeight, std::string& error);

}  // namespace tc::graph
