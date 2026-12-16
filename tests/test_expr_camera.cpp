#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "tc/expr/camera.h"
#include "tc/expr/compile.h"
#include "tc/graph/graph.h"

namespace {
constexpr double kPi = 3.14159265358979323846;  // M_PI is POSIX, not standard C++
}
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

#include "fixtures/constant.h"

using namespace tc::expr;
using tc::core::Box2i;
using tc::graph::Interp;
using tc::graph::RenderContext;

namespace {

std::string firstError(const std::string& src) {
    const CompileResult r = compile(src, {}, {.jit = false});
    for (const Diagnostic& d : r.diagnostics.items())
        if (d.severity == Diagnostic::Severity::Error) return d.message;
    return {};
}

using M3 = std::array<double, 9>;
M3 mul(const M3& a, const M3& b) {
    M3 d{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            for (int k = 0; k < 3; ++k) d[r * 3 + c] += a[r * 3 + k] * b[k * 3 + c];
    return d;
}
M3 axis(char a, double deg) {
    const double c = std::cos(deg * kPi / 180.0), s = std::sin(deg * kPi / 180.0);
    if (a == 'x') return {1, 0, 0, 0, c, -s, 0, s, c};
    if (a == 'y') return {c, 0, s, 0, 1, 0, -s, 0, c};
    return {c, -s, 0, s, c, 0, 0, 0, 1};
}

// A generator node over a small format, on the chosen backend.
struct Gen {
    tc::graph::Graph g;
    tc::nodes::Expression& e = g.create<tc::nodes::Expression>();
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    explicit Gen(const std::string& src, Box2i format = {0, 0, 64, 32}) {
        e.setFormat(format);
        e.setClampAlpha(false);  // alpha carries data here
        const auto& d = e.setSource(src);
        INFO(formatDiagnostics(src, d));
        REQUIRE_FALSE(d.hasErrors());
        if (kJitAvailable) e.setBackend(GENERATE(Backend::Interpreter, Backend::Jit));
    }
    float at(int x, int y, const char* ch = "rgba.red", double frame = 1.0) { return ev.sample(e, RenderContext{frame}, x, y, ch); }
};

}  // namespace

TEST_CASE("Rotation orders: rotationMatrix is the product of the axis rotations in order", "[expr][camera]") {
    const double deg[3] = {10.0, -25.0, 40.0};
    for (int o = 0; o < 6; ++o) {
        const std::string_view n = kRotOrderNames[o];
        // Order "abc" rotates about a first: R = Rc * Rb * Ra.
        const M3 want = mul(mul(axis(n[2], deg[n[2] - 'x']), axis(n[1], deg[n[1] - 'x'])), axis(n[0], deg[n[0] - 'x']));
        const M3 got = rotationMatrix(deg, static_cast<RotOrder>(o));
        for (int i = 0; i < 9; ++i) CHECK(got[std::size_t(i)] == Catch::Approx(want[std::size_t(i)]).margin(1e-15));
    }
    // ZXY (Nuke's default) = Ry * Rx * Rz; a quarter turn about Y takes +x to -z.
    const double y90[3] = {0, 90, 0};
    const M3 r = rotationMatrix(y90, RotOrder::ZXY);
    CHECK(r[0] == Catch::Approx(0.0).margin(1e-15));
    CHECK(r[6] == Catch::Approx(-1.0));
    CHECK(rotOrderOf(4.2) == RotOrder::ZXY);
    CHECK(rotOrderOf(-3) == RotOrder::XYZ);
    CHECK(rotOrderOf(9) == RotOrder::ZYX);
    CHECK(rotOrderOf(std::nan("")) == RotOrder::XYZ);
}

TEST_CASE("rotation() in a script is bit-identical to the camera's host-computed matrix", "[expr][camera]") {
    // |cam.rotation - rotation(angles, order)| summed over the elements, per order (pixel x).
    Gen g(R"(
param camera cam;
param dvec3 angles;
dmat3 a = cam.rotation;
dmat3 b = rotation(angles, xyz);
if (x == 1) b = rotation(angles, xzy);
if (x == 2) b = rotation(angles, yxz);
if (x == 3) b = rotation(angles, yzx);
if (x == 4) b = rotation(angles);  // zxy
if (x == 5) b = rotation(angles, zyx);
double s = 0.0;
for (int i = 0; i < 3; ++i) {
    dvec3 e = dvec3(0.0);
    if (i == 0) e = dvec3(1.0, 0.0, 0.0);
    if (i == 1) e = dvec3(0.0, 1.0, 0.0);
    if (i == 2) e = dvec3(0.0, 0.0, 1.0);
    dvec3 d = a * e - b * e;
    s += abs(d.x) + abs(d.y) + abs(d.z);
}
dmat3 f = rotation(vec3(angles)) * 1.0;  // float angles give a mat3, widened here
out = vec4(float(s), 0.0, 0.0, 1.0);
)");
    const std::vector<double> angles = {33.0, -71.5, 12.25};
    g.e.setParam("angles", angles);
    for (int o = 0; o < 6; ++o) {
        std::vector<double> cam(kCameraDefaults.begin(), kCameraDefaults.end());
        cam[kCamRx] = angles[0], cam[kCamRy] = angles[1], cam[kCamRz] = angles[2], cam[kCamOrder] = o;
        g.e.setParam("cam", cam);
        INFO("order " << kRotOrderNames[o]);
        CHECK(g.at(o, 0) == 0.0f);
    }
}

TEST_CASE("project and unproject: Nuke's camera, horizontal fit, pixel centres at i + 0.5", "[expr][camera]") {
    // Camera at (0, 0, 10), no rotation, focal 50, haperture 25: k = 50 * 64 / 25 = 128 px.
    Gen g(R"(
param camera cam;
dvec3 p = project(cam, dvec3(1.0, -0.5, 0.0));
dvec3 back = unproject(cam, p.x, p.y, p.z);
dvec3 w = unproject(cam, double(x) + 0.5, double(y) + 0.5, 4.0);
dvec3 q = project(cam, w);
out.r = float(p.x);
out.g = float(p.y);
out.b = float(p.z);
out.a = float(length(back - dvec3(1.0, -0.5, 0.0)));
out.depth.Z = float(abs(q.x - (double(x) + 0.5)) + abs(q.y - (double(y) + 0.5)) + abs(q.z - 4.0));
)");
    g.e.setParam("cam", {0, 0, 10, 0, 0, 0, 50, 25, 4});
    CHECK(g.at(0, 0, "rgba.red") == Catch::Approx(1.0 * 128 / 10 + 32));
    CHECK(g.at(0, 0, "rgba.green") == Catch::Approx(-0.5 * 128 / 10 + 16));
    CHECK(g.at(0, 0, "rgba.blue") == Catch::Approx(10.0));
    CHECK(g.at(0, 0, "rgba.alpha") == Catch::Approx(0.0).margin(1e-12));
    for (int y : {0, 17, 31})
        for (int x : {0, 40, 63}) CHECK(g.at(x, y, "depth.Z") == Catch::Approx(0.0).margin(1e-9));
    // Rotated: a camera turned 90 degrees about Y (looking down -x) sees (-10, 0, 0) at the centre.
    g.e.setParam("cam", {0, 0, 0, 0, 90, 0, 50, 25, 4});
    Gen h(R"(
param camera cam;
dvec3 p = project(cam, dvec3(-10.0, 0.0, 0.0));
out = vec4(float(p.x), float(p.y), float(p.z), float(cam.focal + cam.haperture));
)");
    h.e.setParam("cam", {0, 0, 0, 0, 90, 0, 50, 25, 4});
    CHECK(h.at(0, 0, "rgba.red") == Catch::Approx(32.0));
    CHECK(h.at(0, 0, "rgba.green") == Catch::Approx(16.0));
    CHECK(h.at(0, 0, "rgba.blue") == Catch::Approx(10.0));
    CHECK(h.at(0, 0, "rgba.alpha") == 75.0f);
}

TEST_CASE("cam@(f): the camera at other frames; keys there change the cache key", "[expr][camera][params]") {
    Gen g(R"(
param camera cam;
dvec3 p = project(cam@(frame - 1), dvec3(0.0, 0.0, -10.0));
out = vec4(float(p.x), float(cam@(frame + 1).position.x), float(cam.position.x), float(cam@(frame).focal));
)");
    // tx keyed 0 at frame 1, 10 at frame 11 (linear: 1 per frame); focal 40 throughout.
    tc::graph::Knob& k = *g.e.knob("cam");
    k.setKey(1, kCamTx, 0.0, Interp::Linear);
    k.setKey(11, kCamTx, 10.0, Interp::Linear);
    k.setValue(kCamFocal, 40.0);
    g.e.notifyChanged();
    // At frame 5 the camera of frame 4 is at x = 3: the point is 3 left of its axis.
    // k = 40 * 64 / 24.576.
    const double kpx = 40.0 * 64 / 24.576;
    CHECK(g.at(0, 0, "rgba.red", 5) == Catch::Approx(-3.0 * kpx / 10 + 32));
    CHECK(g.at(0, 0, "rgba.green", 5) == Catch::Approx(5.0));
    CHECK(g.at(0, 0, "rgba.blue", 5) == Catch::Approx(4.0));
    CHECK(g.at(0, 0, "rgba.alpha", 5) == 40.0f);
    const RenderContext ctx{5.0};
    const auto key = g.ev.nodeHash(g.e, ctx);
    k.setKey(20, kCamRy, 5.0, Interp::Constant);  // ry: 0 up to frame 20, so frames 4-6 are unchanged
    k.setKey(30, kCamRy, 5.0, Interp::Constant);
    k.removeKey(20, kCamRy);
    k.removeKey(30, kCamRy);
    CHECK(g.ev.nodeHash(g.e, ctx) == key);
    k.setKey(6, kCamTz, 1.0, Interp::Linear);  // a frame the script reads
    CHECK(g.ev.nodeHash(g.e, ctx) != key);
}

TEST_CASE("Camera params: knob, defaults, recompiles and messages", "[expr][camera]") {
    const CompileResult r = compile("param camera cam \"Shot camera\"; out = vec4(float(cam.focal));", {}, {.jit = false});
    REQUIRE(r.ok());
    REQUIRE(r.program->params.size() == 1);
    const ParamInfo& p = r.program->params[0];
    CHECK(p.camera);
    CHECK(p.label == "Shot camera");
    CHECK(p.defaults == std::vector<double>(kCameraDefaults.begin(), kCameraDefaults.end()));
    CHECK(r.program->host.uniforms[std::size_t(p.uniform)].name == "cam.rotation");
    CHECK(r.program->host.uniforms[std::size_t(p.uniform) + 3].name == "cam.haperture");

    tc::graph::Graph g;
    auto& e = g.create<tc::nodes::Expression>();
    REQUIRE_FALSE(e.setSource("param camera cam; param float k = 2.0; out = vec4(float(cam.focal) * k);").hasErrors());
    REQUIRE(e.knob("cam"));
    CHECK(e.knob("cam")->components() == kCameraComponents);
    CHECK(e.knob("cam")->hints().typeName == "camera");
    e.setParam("cam", {1, 2, 3, 4, 5, 6, 35, 36, 1});
    // Recompiling keeps the camera; a dmat3 of the same name (9 numbers too) doesn't take its values.
    REQUIRE_FALSE(e.setSource("param camera cam; out = vec4(float(cam.position.y));").hasErrors());
    CHECK(e.knob("cam")->value(1, kCamFocal) == 35.0);
    REQUIRE_FALSE(e.setSource("param dmat3 cam; out = vec4(0.0);").hasErrors());
    CHECK(e.knob("cam")->value(1, 0) == 0.0);

    CHECK(firstError("param camera cam; out = vec4(float(length(cam)));").find("'cam' is a camera, not a value") == 0);
    CHECK(firstError("param camera cam; out = vec4(float(cam.fov));").find("a camera has no '.fov'") == 0);
    CHECK(firstError("param camera cam; dvec3 p = cam@(frame);").find("'cam@(...)' is a camera") == 0);
    CHECK(firstError("dvec3 p = project(dvec3(0.0), dvec3(1.0));").find("'project' needs a camera param first") == 0);
    CHECK(firstError("param camera cam; dvec3 p = project(cam, 1.0, 2.0);").find("'project' takes 2 arguments") == 0);
    CHECK(firstError("param camera cam; dvec3 p = unproject(cam, 1.0, 2.0);").find("'unproject' takes 4 arguments") == 0);
    CHECK(firstError("param camera cam; dvec3 p = project(cam, vec2(1.0));") ==
          "the point of 'project' needs a dvec3, found a vec2");
    CHECK(firstError("param camera cam = 1.0;").find("a camera param has no default") == 0);
    CHECK(firstError("param camera cam [0, 1];").find("a camera param has no array length or range") == 0);
    CHECK(firstError("param camera cam; float cam = 1.0;") == "'cam' is a param; pick another name");
    CHECK(firstError("mat3 r = rotation(vec3(0.0), zyz);").find("unknown rotation order 'zyz'; did you mean") == 0);
    CHECK(firstError("mat3 r = rotation(vec2(0.0));") == "'rotation' needs a vec3 or dvec3 of angles in degrees, found a vec2");
    CHECK(firstError("float xyz = 1.0;") == "'xyz' is a rotation order; pick another name");
    CHECK(firstError("float a = float(zxy);") == "'zxy' is a rotation order; use it as rotation(angles, zxy)");
    CHECK(firstError("param float camera;") == "'camera' is a type; pick another name");
    // .xyz swizzles still work: orders are names, not members.
    CHECK(firstError("vec4 v = vec4(1.0); vec3 w = v.xyz; out = v;").empty());
}

TEST_CASE("Cameras project onto the format, not the RoD: overscan and tight data windows", "[expr][camera]") {
    // A plate whose data window overscans its 64x32 format by 8 / 4 pixels, then one cropped to a
    // tight box inside it: the camera's centre stays at the format's (32, 16) and k = 50 * 64 / 25.
    tc::graph::Graph g;
    auto& plate = g.create<tc::fixtures::Constant>(Box2i{-8, -4, 72, 36}, std::array<float, 4>{0.f, 0.f, 0.f, 1.f});
    plate.setDisplay(Box2i{0, 0, 64, 32});
    auto& e = g.create<tc::nodes::Expression>();
    e.setClampAlpha(false);
    const auto& d = e.setSource("input plate;\nparam camera cam;\ndvec3 p = project(cam, dvec3(1.0, -0.5, 0.0));\n"
                                "out = vec4(float(p.x), float(p.y), float(format_width), float(width));");
    REQUIRE_FALSE(d.hasErrors());
    if (kJitAvailable) e.setBackend(GENERATE(Backend::Interpreter, Backend::Jit));
    g.connect(e, 0, &plate);
    e.setParam("cam", {0, 0, 10, 0, 0, 0, 50, 25, 4});
    tc::render::TileCache cache{64ull << 20};
    tc::render::Evaluator ev{cache};
    auto at = [&](const char* ch) { return ev.sample(e, RenderContext{1.0}, 3, 3, ch); };
    CHECK(at("rgba.red") == Catch::Approx(1.0 * 128 / 10 + 32));
    CHECK(at("rgba.green") == Catch::Approx(-0.5 * 128 / 10 + 16));
    CHECK(at("rgba.blue") == 64.0f);   // format_width
    CHECK(at("rgba.alpha") == 80.0f);  // width: the RoD's
    // Another format is another image (the format is hashed when the script reads it).
    plate.setDisplay(Box2i{0, 0, 128, 32});
    CHECK(at("rgba.red") == Catch::Approx(1.0 * 256 / 10 + 64));
    CHECK(at("rgba.blue") == 128.0f);
}
