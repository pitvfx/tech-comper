#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <string>

#include "tc/expr/parser.h"
#include "tc/expr/sema.h"

using namespace tc::expr;

namespace {

HostInterface host() {
    HostInterface h;
    h.inputs = {"A", "B"};
    h.uniforms = {{"offset", Type::intType(), 0},
                  {"gain", Type::floatType(), 0},
                  {"camR", Type::mat3(Scalar::Double), 5},
                  {"camPos", Type::vec(Scalar::Double, 3), 5}};
    return h;
}

struct Checked {
    std::string src;
    Ast ast;
    Diagnostics diags;
};

Checked run(std::string src) {
    Checked c;
    c.src = std::move(src);
    c.ast = parse(c.src, c.diags);
    check(c.ast, host(), c.diags);
    return c;
}

// Typed dump of statement i of a program that must check cleanly. The program gets a final
// `return vec4(0.0);` so it always returns.
std::string typed(const std::string& body, std::size_t i) {
    Checked c = run(body + "\nreturn vec4(0.0);");
    INFO(formatDiagnostics(c.src, c.diags));
    REQUIRE_FALSE(c.diags.hasErrors());
    return dump(*c.ast.root->body.at(i), true);
}

// Typed dump of `e`, checked as the initialiser of `let v = <e>;` after some declarations.
std::string typedExpr(const std::string& e) {
    const std::string decls = "int i = 1; float f = 1.0; double d = 1.0; vec3 v3 = vec3(0.0); dvec3 dv = dvec3(0.0);";
    const std::string s = typed(decls + " let v = " + e + ";", 5);
    return s.substr(7, s.size() - 8);  // strip "(let v " and ")"
}

// First error message for a program (with the final return added).
std::string firstError(const std::string& body) {
    Checked c = run(body + "\nreturn vec4(0.0);");
    for (const Diagnostic& d : c.diags)
        if (d.severity == Diagnostic::Severity::Error) return d.message;
    return "<no error>";
}

}  // namespace

TEST_CASE("Sema: real literals take the type of the other operand", "[expr][sema]") {
    CHECK(typedExpr("d > 0.0") == "(>:bool d:double 0.0:double)");
    CHECK(typedExpr("f > 0.0") == "(>:bool f:float 0.0:float)");
    CHECK(typedExpr("0.5") == "0.5:float");                     // alone: float
    CHECK(typedExpr("-0.5 * 2.0 + d") == "(+:double (*:double (-:double 0.5:double) 2.0:double) d:double)");
    CHECK(typedExpr("i + 0.5") == "(+:float (conv:float i:int) 0.5:float)");  // int + real -> float
    CHECK(typedExpr("double(i) + 0.5") == "(+:double (conv:double i:int) 0.5:double)");
    CHECK(typedExpr("d < 1e30") == "(<:bool d:double 1e+30:double)");
}

TEST_CASE("Sema: implicit widening, explicit narrowing", "[expr][sema]") {
    CHECK(typedExpr("i * d") == "(*:double (conv:double i:int) d:double)");
    CHECK(typedExpr("f + d") == "(+:double (conv:double f:float) d:double)");
    CHECK(typedExpr("v3 + dv") == "(+:dvec3 (conv:dvec3 v3:vec3) dv:dvec3)");
    CHECK(typedExpr("dv / d") == "(/:dvec3 dv:dvec3 (conv:dvec3 d:double))");          // scalar splat
    CHECK(typedExpr("d * v3") == "(*:dvec3 (conv:dvec3 d:double) (conv:dvec3 v3:vec3))");
    CHECK(typedExpr("float(d)") == "(conv:float d:double)");
    CHECK(typedExpr("int(floor(d + 0.5))") ==
          "(conv:int (call floor:double (+:double d:double 0.5:double)))");
    CHECK(typed("int k = 1; double x2 = 1; float y2 = k;", 2) == "(decl float y2 (conv:float k:int))");
    CHECK(firstError("float a = 1.0; float b = 2.0; a = d;").find("unknown name 'd'") == 0);  // d isn't declared here
    CHECK(firstError("double d = 1.0; float a = d;") ==
          "the initial value of 'a' needs a float, found a double; convert it with float(...)");
    CHECK(firstError("double d = 1.0; int k = 0; k = d;") ==
          "assigning to 'k' needs an int, found a double; convert it with int(...)");
    CHECK(firstError("int k = 0.5;") == "the initial value of 'k' needs an int, found a float; convert it with int(...)");
    CHECK(firstError("vec3 a = 1.0;") == "the initial value of 'a' needs a vec3, found a float");
}

TEST_CASE("Sema: compound assignment and ++ keep C evaluation order", "[expr][sema]") {
    CHECK(typed("dvec3 s = dvec3(0.0); double w = 0.5; s += w * vec3(1.0) + w * vec3(2.0);", 2) ==
          "(= s:dvec3 (+:dvec3 s:dvec3 (+:dvec3 (*:dvec3 (conv:dvec3 w:double) (conv:dvec3 (conv:vec3 1.0:float))) "
          "(*:dvec3 (conv:dvec3 w:double) (conv:dvec3 (conv:vec3 2.0:float))))))");
    CHECK(typed("int n = 0; n++;", 1) == "(= n:int (+:int n:int 1:int))");
    CHECK(typed("float a = 1.0; a--;", 1) == "(= a:float (-:float a:float (conv:float 1:int)))");
    CHECK(typed("vec3 p = vec3(0.0); p.y += 2.0;", 1) == "(= (.:float p:vec3 y) (+:float (.:float p:vec3 y) 2.0:float))");
    CHECK(firstError("int n = 0; n += 0.5;") == "assigning to 'n' needs an int, found a float; convert it with int(...)");
    CHECK(firstError("vec3 p = vec3(0.0); p++;") == "'++' needs a number, found vec3");
}

TEST_CASE("Sema: constructors, swizzles, matrices", "[expr][sema]") {
    CHECK(typedExpr("vec4(v3, d)") == "(make:vec4 v3:vec3 (conv:float d:double))");
    CHECK(typedExpr("vec4(dv / d, 1.0)") ==
          "(make:vec4 (conv:vec3 (/:dvec3 dv:dvec3 (conv:dvec3 d:double))) 1.0:float)");
    CHECK(typedExpr("dvec3(f)") == "(conv:dvec3 (conv:double f:float))");
    CHECK(typedExpr("vec2(1, 2)") == "(make:vec2 (conv:float 1:int) (conv:float 2:int))");
    CHECK(typedExpr("v3.zx") == "(.:vec2 v3:vec3 zx)");
    CHECK(typedExpr("dv.b") == "(.:double dv:dvec3 b)");
    CHECK(typedExpr("camR[i] * dv + camPos[i]") ==
          "(+:dvec3 (*:dvec3 (index:dmat3 camR:dmat3 i:int) dv:dvec3) (index:dvec3 camPos:dvec3 i:int))");
    CHECK(typedExpr("transpose(camR[0]) * v3") ==
          "(*:dvec3 (call transpose:dmat3 (index:dmat3 camR:dmat3 0:int)) (conv:dvec3 v3:vec3))");
    CHECK(typedExpr("dv * camR[1]") == "(*:dvec3 dv:dvec3 (index:dmat3 camR:dmat3 1:int))");
    CHECK(typedExpr("camR[0] * 2.0") == "(*:dmat3 (index:dmat3 camR:dmat3 0:int) (conv:dmat3 2.0:double))");
    CHECK(typedExpr("mat3(v3, v3, v3)") == "(make:mat3 v3:vec3 v3:vec3 v3:vec3)");

    CHECK(firstError("vec3 a = vec3(1.0, 2.0);") == "vec3 needs 3 components, got 2");
    CHECK(firstError("float a = float(1.0, 2.0);") == "float(...) takes one value, got 2");
    CHECK(firstError("vec3 a = vec3(0.0); float b = a.q;") == "vec3 has no component '.q' (use x, y, z or r, g, b)");
    CHECK(firstError("vec3 a = vec3(0.0); vec2 b = a.xg;") == "vec3 has no component '.xg' (use x, y, z or r, g, b)");
    CHECK(firstError("float a = 1.0; float b = a.x;") == "'.x' needs a vector, found float");
    CHECK(firstError("mat3 m = mat3(1.0);") == "mat3 needs 9 numbers or 3 rows (vec3)");
    CHECK(firstError("vec3 a = vec3(0.0); vec3 b = a * vec2(1.0);") == "can't use '*' on vec3 and vec2");
}

TEST_CASE("Sema: built-in functions", "[expr][sema]") {
    CHECK(typedExpr("sin(i)") == "(call sin:float (conv:float i:int))");
    CHECK(typedExpr("abs(i)") == "(call abs:int i:int)");
    CHECK(typedExpr("min(i + 1, 3)") == "(call min:int (+:int i:int 1:int) 3:int)");
    CHECK(typedExpr("max(d, 0.0)") == "(call max:double d:double 0.0:double)");
    CHECK(typedExpr("clamp(v3, 0.0, 1.0)") ==
          "(call clamp:vec3 v3:vec3 (conv:vec3 0.0:float) (conv:vec3 1.0:float))");
    CHECK(typedExpr("dot(dv, v3)") == "(call dot:double dv:dvec3 (conv:dvec3 v3:vec3))");
    CHECK(typedExpr("length(v3)") == "(call length:float v3:vec3)");
    CHECK(typedExpr("cross(v3, v3)") == "(call cross:vec3 v3:vec3 v3:vec3)");
    CHECK(firstError("float a = sni(1.0);") == "unknown function 'sni'; did you mean 'sin'?");
    CHECK(firstError("float a = atan2(1.0);") == "'atan2' takes 2 arguments, got 1");
    CHECK(firstError("float a = dot(1.0, 2.0);") == "'dot' needs a vector, found float");
    CHECK(firstError("vec3 a = vec3(0.0); vec3 b = cross(a, vec2(1.0));") == "'cross' needs two vec3");
}

TEST_CASE("Sema: lerp, mix, smoothstep, step, fract, sign, mod", "[expr][sema]") {
    CHECK(typedExpr("lerp(v3, v3, f)") == "(call lerp:vec3 v3:vec3 v3:vec3 (conv:vec3 f:float))");
    CHECK(typedExpr("mix(f, d, 0.5)") == "(call mix:double (conv:double f:float) d:double 0.5:double)");
    CHECK(typedExpr("lerp(i, 2, i)") == "(call lerp:float (conv:float i:int) (conv:float 2:int) (conv:float i:int))");
    CHECK(typedExpr("smoothstep(0.0, 1.0, v3)") ==
          "(call smoothstep:vec3 (conv:vec3 0.0:float) (conv:vec3 1.0:float) v3:vec3)");
    CHECK(typedExpr("step(0.5, f)") == "(call step:float 0.5:float f:float)");
    CHECK(typedExpr("step(i, i)") == "(call step:float (conv:float i:int) (conv:float i:int))");
    CHECK(typedExpr("fract(i)") == "(call fract:float (conv:float i:int))");
    CHECK(typedExpr("sign(i)") == "(call sign:int i:int)");
    CHECK(typedExpr("sign(dv)") == "(call sign:dvec3 dv:dvec3)");
    CHECK(typedExpr("mod(i, 3)") == "(call mod:int i:int 3:int)");
    CHECK(typedExpr("mod(v3, 2.0)") == "(call mod:vec3 v3:vec3 (conv:vec3 2.0:float))");
    CHECK(firstError("float a = lerp(1.0, 2.0);") == "'lerp' takes 3 arguments (a, b, t) or 5 (a, b, c, d, t), got 2");
    CHECK(firstError("vec3 a = vec3(0.0); vec3 b = mix(a, vec2(1.0), 0.5);") == "'mix' got vectors of different sizes");
    CHECK(firstError("float a = step(true, 1.0);") == "'step' needs numbers, found bool");
    CHECK(firstError("float step = 1.0;") != "<no error>");  // the names are reserved
}

TEST_CASE("Sema: lerp with five arguments, fit", "[expr][sema]") {
    CHECK(typedExpr("lerp(0.0, v3, 5.0, v3, f)") ==
          "(call lerp:vec3 (conv:vec3 0.0:float) v3:vec3 (conv:vec3 5.0:float) v3:vec3 (conv:vec3 f:float))");
    CHECK(typedExpr("fit(d, 0.0, 1.0, 2.0, 3.0)") == "(call fit:double d:double 0.0:double 1.0:double 2.0:double 3.0:double)");
    CHECK(typedExpr("fit(i, 0, 1, 2, 3)").find("call fit:float") != std::string::npos);
    CHECK(firstError("float a = lerp(1.0, 2.0, 3.0, 4.0);") == "'lerp' takes 3 arguments (a, b, t) or 5 (a, b, c, d, t), got 4");
    CHECK(firstError("float a = fit(1.0, 2.0, 3.0);") == "'fit' takes 5 arguments, got 3");
    CHECK(firstError("float fit = 1.0;") != "<no error>");  // reserved
}

TEST_CASE("Sema: hypot", "[expr][sema]") {
    CHECK(typedExpr("hypot(v3)") == "(call hypot:float v3:vec3)");  // length under its own name
    CHECK(firstError("float a = hypot(vec2(3.0, 4.0));") == "<no error>");
    CHECK(firstError("double a = hypot(dvec3(1.0, 2.0, 2.0));") == "<no error>");
    CHECK(firstError("float a = hypot(vec4(1.0));") == "'hypot' needs a vec2 or a vec3, found vec4");
    CHECK(firstError("float a = hypot(1.0);") == "'hypot' needs a vector, found float");
    CHECK(firstError("float hypot = 1.0;") != "<no error>");  // reserved
}

TEST_CASE("Sema: user functions", "[expr][sema][functions]") {
    CHECK(firstError("float sq(float v) { return v * v; }\nfloat a = sq(2.0);") == "<no error>");
    CHECK(firstError("float sq(float v) { return v * v; }\nfloat a = sq(2);") == "<no error>");  // int widens to float
    CHECK(firstError("float a = sq(2.0);\nfloat sq(float v) { return v * v; }") ==
          "'sq' is defined further down (line 2); define a function before the code that calls it");
    CHECK(firstError("float f(float v) { return f(v); }") == "'f' can't call itself: recursion isn't supported");
    CHECK(firstError("float f(float v) { if (v > 0.0) return v; }") == "'f' must return a float on every path");
    CHECK(firstError("float f(float v) { if (v > 0.0) return v; else return -v; }") == "<no error>");
    CHECK(firstError("float f(float v) { return; }") == "'f' must return a float");
    CHECK(firstError("void f(float v) { return v; }") == "'f' is void: it returns no value; use 'return;'");
    CHECK(firstError("float sq(float v) { return v * v; }\nfloat a = sq(1.0, 2.0);") == "'sq' takes 1 argument, got 2");
    CHECK(firstError("float sq(float v) { return v * v; }\ndouble d = 1.0;\nfloat a = sq(d);") ==
          "argument 1 of 'sq' (v) needs a float, found a double; convert it with float(...)");
    CHECK(firstError("vec3 f(vec3 c) { return c; }\nvec3 a = f(1.0);") == "argument 1 of 'f' (c) needs a vec3, found a float");
    CHECK(firstError("void nop() { return; }\nfloat a = 1.0;\nnop();") == "<no error>");
    CHECK(firstError("void nop() { return; }\nfloat a = nop();") ==
          "'nop' is void: it returns no value, so it can only be called on its own line");
    CHECK(firstError("float one() { return 1.0; }\none();") == "the value 'one' returns isn't used; assign it to a variable");
    // out / inout parameters: variables of exactly their type.
    CHECK(firstError("void two(out float a, inout int b) { a = 1.0; b += 1; }\nfloat p = 0.0; int q = 0;\ntwo(p, q);") == "<no error>");
    CHECK(firstError("void two(out float a) { a = 1.0; }\ntwo(1.0);") ==
          "argument 1 of 'two' (a) is an out parameter: pass a variable (or one component of one, or out channels)");
    CHECK(firstError("void two(out float a) { a = 1.0; }\nint i = 0;\ntwo(i);") ==
          "argument 1 of 'two' (a) is an out parameter of type float, found an int; out and inout arguments need exactly the parameter's type");
    CHECK(firstError("void two(inout float a) { a = 1.0; }\ntwo(gain);").find("is an inout parameter: pass a variable") != std::string::npos);
    CHECK(firstError("float f(out float a) { a = 1.0; return 2.0; }\nfloat b = 0.0;\nf(b);") == "<no error>");  // results through out
    // Array parameters: a uniform array of the same type and length, read-only.
    CHECK(firstError("float s(float v[4]) { return v[0]; }\nfloat a = s(gain);").find("takes an array") != std::string::npos);
    CHECK(firstError("float s(float v[4]) { return v[0]; }\nfloat a = s(camPos);").find("pass an array of that type and length") != std::string::npos);
    CHECK(firstError("float s(float v[5]) { return v[0]; }\nfloat a = s(camR);").find("pass an array of that type and length") != std::string::npos);
    CHECK(firstError("float s(float v[4]) { return v[0]; }\nfloat a = s(camR);").find("pass an array of that type and length") != std::string::npos);
    CHECK(firstError("float s(float v[4]) { return v; }\nfloat a = s(camR);").find("pick an element") != std::string::npos);
    CHECK(firstError("float s(float v[4]) { v[0] = 1.0; return 0.0; }\nfloat a = s(camR);").find("read-only") != std::string::npos);
    CHECK(firstError("float s(out float v[4]) { return 0.0; }").find("can't be out or inout") != std::string::npos);
    CHECK(firstError("float s(float v[4], float w[4]) { return v[0] + w[1]; }\nfloat a = s(camPos, camPos);").find("pass an array") != std::string::npos);
    CHECK(firstError("float s(float v[4]) { return v[0]; }\nfloat t(float w[4]) { return s(w); }\nfloat a = t(gain);").find("takes an array") != std::string::npos);
    // mat4 / dmat4 and inverse.
    CHECK(firstError("mat4 m = mat4(1.0);") == "mat4 needs 16 numbers or 4 rows (vec4)");
    CHECK(firstError("mat4 m = mat4(vec3(1.0), vec3(1.0), vec3(1.0));") == "mat4 needs 16 numbers or 4 rows (vec4)");
    CHECK(firstError("mat4 m = mat4(vec4(1.0), vec4(0.0), vec4(0.0), vec4(1.0));\nvec3 v = m * vec3(1.0);").find("'*'") != std::string::npos);
    CHECK(firstError("mat3 a = mat3(vec3(1.0), vec3(1.0), vec3(1.0));\nmat4 b = mat4(vec4(1.0), vec4(1.0), vec4(1.0), vec4(1.0));\nmat4 c = b * a;")
              .find("'*'") != std::string::npos);
    CHECK(firstError("vec3 v = inverse(vec3(1.0));") == "'inverse' needs a matrix (mat3, mat4, dmat3, dmat4), found vec3");
    CHECK(firstError("dmat4 d = inverse(dmat4(dvec4(1.0), dvec4(1.0), dvec4(1.0), dvec4(1.0)));") == "<no error>");
    // A function sees its parameters, not the script's variables, and can't use out.
    CHECK(firstError("float k = 2.0;\nfloat f(float v) { return v * k; }") == "unknown name 'k'");
    CHECK(firstError("float f(float v) { out = vec4(v); return v; }") ==
          "a function can't use 'out': return the value, and set 'out' in the script");
    CHECK(firstError("float f(float v) { break; return v; }") == "'break' is only allowed inside a loop");
    // It does see built-ins, uniforms (params) and inputs.
    CHECK(firstError("float f(float v) { return v * gain + float(x + offset) + A(x, y).r; }") == "<no error>");
    // Names.
    CHECK(firstError("float sin(float v) { return v; }") == "'sin' is a built-in function; pick another name");
    CHECK(firstError("float A(float v) { return v; }") == "'A' is an input; pick another name");
    CHECK(firstError("float gain(float v) { return v; }") == "'gain' is a uniform; pick another name");
    CHECK(firstError("float f(float x) { return x; }") == "'x' is a built-in value; pick another name");
    CHECK(firstError("float f(float a, float a) { return a; }") == "'a' is already a parameter");
    CHECK(firstError("float f(float v) { return v; }\nfloat f(float v) { return v; }") == "'f' is already a function (line 1)");
    CHECK(firstError("float f(float v) { return v; }\nfloat f = 1.0;") == "'f' is a function; pick another name");
    // The call's type is the function's.
    CHECK(typedExpr("i + 1") == "(+:int i:int 1:int)");
}

TEST_CASE("Sema: ** types as pow", "[expr][sema]") {
    CHECK(typedExpr("f ** 2.0") == typedExpr("pow(f, 2.0)").replace(6, 3, "**"));
    CHECK(typedExpr("i ** 2") == typedExpr("pow(i, 2)").replace(6, 3, "**"));
    CHECK(typedExpr("d ** f") == typedExpr("pow(d, f)").replace(6, 3, "**"));
    CHECK(typedExpr("v3 ** 2.0") == typedExpr("pow(v3, 2.0)").replace(6, 3, "**"));
    CHECK(firstError("float a = true ** 2.0;") == "'**' needs numbers, found bool");
}

TEST_CASE("Sema: input samples resolve channels", "[expr][sema]") {
    CHECK(typedExpr("A(x, y).depth.Z") == "(sample A depth.Z:float x:int y:int)");
    CHECK(typedExpr("A(x + 1, y, frame - 1).rgb") ==
          "(sample A rgba.red,rgba.green,rgba.blue:vec3 (+:int x:int 1:int) y:int (-:int frame:int 1:int))");
    CHECK(typedExpr("B(i, i).a") == "(sample B rgba.alpha:float i:int i:int)");
    CHECK(typedExpr("A(x, y).bgr") == "(sample A rgba.blue,rgba.green,rgba.red:vec3 x:int y:int)");
    CHECK(typedExpr("A(x, y).rgba.w") == "(.:float (sample A rgba.red,rgba.green,rgba.blue,rgba.alpha:vec4 x:int y:int) w)");
    CHECK(typedExpr("A(x, y).motion.u * 2.0") == "(*:float (sample A motion.u:float x:int y:int) 2.0:float)");

    CHECK(typedExpr("A(x, y)") == "(sample A rgba.red,rgba.green,rgba.blue,rgba.alpha:vec4 x:int y:int)");  // bare: rgba
    CHECK(firstError("float a = A(x, y);") == "the initial value of 'a' needs a float, found a vec4");
    CHECK(firstError("float a = A(x, y).depth;") == "'.depth' isn't a channel; use r, g, b, a (e.g. .rgb), or layer and channel like .depth.Z");
    CHECK(firstError("float a = A(x).r;") ==
          "'A' takes a position, optionally a frame and a filter: A(x, y), A(x, y, frame) or A(px, py, frame, cubic)");
    CHECK(firstError("float a = C(x, y).r;") == "unknown function 'C'");
    CHECK(firstError("float a = A;") == "input 'A' is read with a position and channel, e.g. A(x, y).rgb");
}

TEST_CASE("Sema: real positions are filtered reads", "[expr][sema]") {
    CHECK(typedExpr("A(float(x) + 0.5, float(y) + 0.5).r") ==
          "(sample A rgba.red bilinear:float (+:float (conv:float x:int) 0.5:float) (+:float (conv:float y:int) 0.5:float))");
    CHECK(typedExpr("A(d, 1.5, frame - 1, mitchell).rgb") ==
          "(sample A rgba.red,rgba.green,rgba.blue mitchell:dvec3 d:double 1.5:double (-:int frame:int 1:int))");
    CHECK(typedExpr("A(x, f, sinc4).g") == "(sample A rgba.green sinc4:float (conv:float x:int) f:float)");
    CHECK(typedExpr("A(f, d).depth.Z") == "(sample A depth.Z bilinear:double (conv:double f:float) d:double)");
    CHECK(typedExpr("A(x, y).r") == "(sample A rgba.red:float x:int y:int)");  // ints: exact
    CHECK(firstError("float a = A(x, y, cubic).r;") == "a filter needs real positions, e.g. A(float(x) + 0.5, float(y) + 0.5, cubic)");
    CHECK(firstError("float f = 1.0; float a = A(f, f, cubci).r;") == "unknown filter 'cubci'; did you mean 'cubic'?");
    CHECK(firstError("float f = 1.0; float a = A(f, f, 1.5).r;") == "the frame must be an int, found float; use int(...)");
    CHECK(firstError("float f = 1.0; float a = A(f, f, frame, cubic, 2).r;") ==
          "'A' takes a position, optionally a frame and a filter: A(x, y), A(x, y, frame) or A(px, py, frame, cubic)");
    CHECK(firstError("float a = A(vec2(1.0), 2.0).r;") == "a pixel position must be a number, found vec2");
    CHECK(firstError("float cubic = 1.0;") == "'cubic' is a filter; pick another name");
}

TEST_CASE("Sema: names, uniforms and scopes", "[expr][sema]") {
    CHECK(typedExpr("offset * 2") == "(*:int offset:int 2:int)");
    CHECK(typedExpr("gain * d") == "(*:double (conv:double gain:float) d:double)");
    CHECK(typed("for (int f = frame - offset; f <= frame + offset; f++) { int k = f; }", 0) ==
          "(for (decl int f (-:int frame:int offset:int)) (<=:bool f:int (+:int frame:int offset:int)) "
          "(= f:int (+:int f:int 1:int)) (block (decl int k f:int)))");
    CHECK(firstError("int n = ofset;") == "unknown name 'ofset'; did you mean 'offset'?");
    CHECK(firstError("dmat3 m = camR;") == "'camR' is an array; pick an element like camR[i]");
    CHECK(firstError("double g = gain[0];") == "only uniform arrays can be indexed with [...]");
    CHECK(firstError("dvec3 p = camPos[0.5];") == "an array index must be an int, found float; use int(...)");
    CHECK(firstError("x = 1;") == "can't assign to 'x': it's a built-in value");
    CHECK(firstError("offset = 1;") == "can't assign to 'offset': it's a uniform (read-only)");
    CHECK(firstError("float frame = 1.0;") == "'frame' is a built-in value; pick another name");
    CHECK(firstError("float sin = 1.0;") == "'sin' is a function; pick another name");
    CHECK(firstError("float a = 1.0; float a = 2.0;") == "'a' is already declared here");
    CHECK(firstError("if (true) { float t = 1.0; } t = 2.0;") == "unknown name 't'");
    CHECK(firstError("for (int f = 0; f < 3; f++) {} f = 1;") == "unknown name 'f'");
    CHECK(firstError("float a = vec3;") == "'vec3' is a type; make a value with vec3(...)");
    CHECK(firstError("vec3 a = vec3(0.0); a.xy = vec2(1.0);") == "assign one component at a time, e.g. 'v.x = ...;'");
    // Shadowing in an inner scope is allowed.
    CHECK(firstError("float a = 1.0; { float a = 2.0; }") == "<no error>");
}

TEST_CASE("Sema: conditions, operators and statements", "[expr][sema]") {
    CHECK(firstError("float d = 1.0; if (d) d = 2.0;") ==
          "the 'if' condition must be true/false, found float; compare it, e.g. 'v > 0.0'");
    CHECK(firstError("int n = 1; while (n) n = 0;") ==
          "the 'while' condition must be true/false, found int; compare it, e.g. 'v > 0.0'");
    CHECK(firstError("bool b = !1.0;") == "'!' needs true/false, found float");
    CHECK(firstError("bool b = 1 && true;") == "can't use '&&' on int and bool");
    CHECK(firstError("float a = 5.0 % 2.0;") == "'%' needs two ints, found float and float");
    CHECK(firstError("vec3 a = vec3(0.0); bool b = a == a;") ==
          "'==' compares single numbers, not vec3 and vec3; compare components, e.g. 'a.x == b.x'");
    CHECK(firstError("float a = true ? 1.0 : vec3(0.0).x; vec3 b = true ? vec3(0.0) : 1.0;") ==
          "the two sides of '?:' have different types: vec3 and float");
    CHECK(firstError("float a = 1.0; a + 1.0;") == "this expression does nothing; assign it to a variable or return it");
    CHECK(firstError("break;") == "'break' is only allowed inside a loop");
    CHECK(firstError("if (true) continue;") == "'continue' is only allowed inside a loop");
    CHECK(typedExpr("true ? d : 1.0") == "(?:double true:bool d:double 1.0:double)");
    CHECK(typedExpr("d > 0.0 && d < 1e30 || i == 3") ==
          "(||:bool (&&:bool (>:bool d:double 0.0:double) (<:bool d:double 1e+30:double)) "
          "(==:bool i:int 3:int))");
}

TEST_CASE("Sema: return checks", "[expr][sema]") {
    auto errorsOf = [](const std::string& src) {
        Checked c = run(src);
        std::string out;
        for (const Diagnostic& d : c.diags) out += d.message + "\n";
        return out;
    };
    CHECK(errorsOf("return vec4(1.0);").empty());
    CHECK(errorsOf("if (x > 2) return vec4(1.0); else return vec4(0.0);").empty());
    // Falling off the end, or a plain `return;`, outputs `out` as it is (input A where unwritten).
    CHECK(errorsOf("float a = 1.0;").empty());
    CHECK(errorsOf("if (x > 2) return vec4(1.0);").empty());
    CHECK(errorsOf("return;").empty());
    CHECK(errorsOf("return 1.0;").empty());  // one number for all four
    CHECK(errorsOf("return vec3(1.0);") == "return needs a vec4 (r, g, b, a) or one number, found vec3\n");
    CHECK(errorsOf("return dvec4(1.0);") == "'return' needs a vec4, found a dvec4; convert it with vec4(...)\n");
    CHECK(errorsOf("return 1.0lf;").find("invalid number") != std::string::npos);
    CHECK(errorsOf("return vec4(1.0); float a = 2.0;") == "this code is never reached\n");  // a warning
}

TEST_CASE("Sema: one mistake gives one error, not a cascade", "[expr][sema]") {
    Checked c = run("float a = ofset * 2.0;\nfloat b = a + 1.0;\nvec3 v = vec3(a, b, a);\nreturn vec4(v, a);");
    REQUIRE(c.diags.size() == 1);
    CHECK(c.diags[0].line == 1);
    CHECK(c.diags[0].column == 11);
    CHECK(formatDiagnostics(c.src, c.diags) ==
          "1:11: error: unknown name 'ofset'; did you mean 'offset'?\n"
          "    float a = ofset * 2.0;\n"
          "              ^\n");
}

TEST_CASE("Sema: the reprojection kernel checks cleanly", "[expr][sema]") {
    std::ifstream in(TC_TEST_DATA_DIR "/reproject.tcx");
    REQUIRE(in);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string src = ss.str();
    HostInterface h{.inputs = {"A"}, .uniforms = {}};
    const Type dbl = Type::doubleType();
    h.uniforms = {{"offset", Type::intType(), 0},          {"camFocal", dbl, 21},
                  {"camSensorW", dbl, 21},                 {"camSensorH", dbl, 21},
                  {"camPos", Type::vec(Scalar::Double, 3), 21}, {"camR", Type::mat3(Scalar::Double), 21}};
    Diagnostics d;
    Ast ast = parse(src, d);
    check(ast, h, d);
    INFO(formatDiagnostics(src, d));
    CHECK(d.empty());
}

namespace {

Checked runSplat(std::string src) {
    Checked c;
    c.src = std::move(src);
    c.ast = parse(c.src, c.diags);
    HostInterface h = host();
    h.kind = KernelKind::Splat;
    check(c.ast, h, c.diags);
    return c;
}

std::string splatErrors(const std::string& src) {
    Checked c = runSplat(src);
    std::string out;
    for (const Diagnostic& d : c.diags)
        if (d.severity == Diagnostic::Severity::Error) out += d.message + "\n";
    return out;
}

}  // namespace

TEST_CASE("Sema: splat kernels", "[expr][sema][splat]") {
    Checked c = runSplat("float u = float(x) + 0.5;\nwrite(u, double(y) + 0.5, A(x, y).rgba);\nwrite(u, 3.5, vec4(1.0), 0.5, parzen);");
    INFO(formatDiagnostics(c.src, c.diags));
    REQUIRE(c.diags.empty());  // no return needed
    // [px, py, weight, z (0 without depth)], then the vec4 value when one is given.
    CHECK(dump(*c.ast.root->body[1], true) ==
          "(splat bilinear (conv:double u:float) (+:double (conv:double y:int) 0.5:double) 1.0:double 0.0:double "
          "(conv:dvec4 (sample A rgba.red,rgba.green,rgba.blue,rgba.alpha:vec4 x:int y:int)))");
    CHECK(dump(*c.ast.root->body[2]).rfind("(splat parzen u 3.5 0.5 0.0", 0) == 0);  // weight and filter taken

    CHECK(splatErrors("if (x > 3) return;\nwrite(1.5, 1.5, vec4(1.0));").empty());
    CHECK(splatErrors("return vec4(1.0);") ==
          "this script writes pixels with write(...), so it doesn't return a colour; use 'return;' to stop early\n");
    CHECK(splatErrors("write(x, 1.5, vec4(1.0));") ==
          "write positions must both be whole pixels (ints) or both real (pixel centres at i + 0.5)\n");
    CHECK(splatErrors("write(x, y, vec4(1.0), 1.0, cubic);") ==
          "a filter needs real positions, e.g. write(float(x) + 0.5, float(y) + 0.5, v, cubic)\n");
    CHECK(splatErrors("write(1.5, 1.5, vec4(1.0), 1.0, keys);").empty());  // negative lobes are fine
    CHECK(splatErrors("write(1.5, 1.5, vec3(1.0));") ==
          "write takes a vec4 value (r, g, b, a) or out, found vec3; for a depth-tested write, the depth goes before it: write(px, py, z, value)\n");
    const std::string usage =
        "write takes a position, optionally a depth, optionally a value (out or a vec4) and a weight, and a filter: "
        "write(px, py), write(px, py, z), write(px, py, out, weight), write(px, py, z, in, 1.0, cubic)\n";
    // out as the value: written as it is (no value operand), with or without depth and weight.
    CHECK(splatErrors("write(1.5, 1.5);").empty());
    CHECK(splatErrors("write(1.5, 1.5, 2.0);").empty());                    // depth
    CHECK(splatErrors("write(1.5, 1.5, out, 0.5, cubic);").empty());       // weight
    CHECK(splatErrors("write(1.5, 1.5, 2.0, out, 0.5);").empty());         // depth and weight
    CHECK(splatErrors("out.motion.u = 1.0;\nwrite(1.5, 1.5);").empty());   // out is set in scatters too
    CHECK(splatErrors("write(1.5);") == usage);
    CHECK(splatErrors("write(1.5, 1.5, 2.0, vec4(1.0), 1.0, 1.0);") == usage);            // too many
    CHECK(splatErrors("write(1.5, 1.5, vec4(1.0), 1.0, 2.0);") == usage);                 // one number after the value
    CHECK(splatErrors("write(1.5, 1.5, 2.0, 3.0);") == usage);                            // two numbers, no value
    CHECK(splatErrors("write(1.5, 1.5, out, vec4(1.0));") == "a write weight must be a number, found vec4\n");  // two values
    CHECK(splatErrors("void f() { write(1.5, 1.5); }\nf();") ==
          "inside a function, write needs a vec4 value: write(px, py, value) ('out' belongs to the script)\n");
    // The depth form, typed: [px, py, weight, z, value].
    Checked d = runSplat("write(1.5, 2.5, 3, vec4(1.0), 0.5, parzen);");
    REQUIRE(d.diags.empty());
    CHECK(dump(*d.ast.root->body[0]) == "(splat parzen depth 1.5 2.5 0.5 (conv 3) (conv (conv 1.0)))");
    CHECK(splatErrors("write(1.5, 1.5, vec4(1.0), vec2(1.0));") == "a write weight must be a number, found vec2\n");
    CHECK(splatErrors("float w = write(1.5, 1.5, vec4(1.0));") ==
          "write(...) is a statement: put it on its own, not inside an expression\n");
    CHECK(splatErrors("float write = 1.0;") == "'write' is a function; pick another name\n");
}

TEST_CASE("Sema: structs", "[expr][sema][structs]") {
    const std::string hit = "struct Hit { vec3 p; float d; };\n";
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0), 2); h.d += 1.0; h.p.x = 0.5; float k = h.p.y + h.d;") == "<no error>");
    CHECK(firstError(hit + "let h = Hit(vec3(1.0), 2.0); Hit g = true ? h : Hit(vec3(0.0), 0.0); float k = (false ? h : g).d;") == "<no error>");
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0));") == "'Hit' takes 2 values (vec3 p, float d), got 1");
    CHECK(firstError(hit + "Hit h = Hit(1.0, 2.0);") == "field 'p' of 'Hit' needs a vec3, found a float");
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0), 2.0); float k = h.q;") == "'Hit' has no field 'q' (it has p, d)");
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0), 2.0); vec3 v = h;") == "the initial value of 'v' needs a vec3, found a Hit");
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0), 2.0); float k = float(h);") == "float(...) can't take a Hit; pick one of its fields");
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0), 2.0); Hit g = h + h;").find("Hit") != std::string::npos);
    CHECK(firstError(hit + "Hit h = Hit(vec3(1.0), 2.0); h += h;").find("Hit") != std::string::npos);
    CHECK(firstError(hit + "Hit v[2]; v[1].p.x = 1.0; v[0] = v[1]; float k = v[0].d + v.length;") == "<no error>");
    CHECK(firstError(hit + "Hit v[2]; v[1].p.xy = vec2(1.0);") == "assign one component at a time, e.g. 'v[i].x = ...;'");
    CHECK(firstError(hit + "Hit v[] = {Hit(vec3(1.0), 2.0), 3.0};") == "element 1 of 'v' needs a Hit, found a float");
    CHECK(firstError(hit + "float Hit = 1.0;") == "'Hit' is a type; pick another name");
    CHECK(firstError("struct S { float a; float a; };") == "'S' already has a field 'a'");
    CHECK(firstError("struct S { float a; };\nstruct T { S inner; };\nT t = T(S(1.0));\nT u = t;\nu.inner.a = 2.0;\nu.inner = S(3.0);\nout = vec4(t.inner.a);") == "<no error>");
    CHECK(firstError("struct S { S again; };") == "unknown type 'S'");  // its name is known after its fields
    CHECK(firstError("struct S { float a; };\nstruct T { S inner; };\nT t = T(1.0);") == "field 'inner' of 'T' needs a S, found a float");
    // Array fields.
    const std::string arr = "struct S { float w[4]; int n; };\n";
    CHECK(firstError(arr + "S s; s.w[1] = 2.0; s.n = s.w.length; float v[4]; S t = S(v, 3); t.w[t.n] += s.w[1];\nout = vec4(t.w[3]);") == "<no error>");
    CHECK(firstError("struct S { float w[0]; };") == "an array field has a length of 1 to 65536, like 'vec2 pts[8];'");
    CHECK(firstError(arr + "S s; float a = s.w;") == "'w' is an array field; pick an element like .w[i] (.w.length is how many there are)");
    CHECK(firstError(arr + "S s; S t; t.w = s.w;") == "'w' is an array field; pick an element like .w[i] (.w.length is how many there are)");
    CHECK(firstError(arr + "float v[3]; S s = S(v, 1);") == "field 'w' of 'S' is float[4]; pass an array of that type and length");
    CHECK(firstError(arr + "S s = S(1.0, 1);").find("field 'w' of 'S' is an array: pass a local array") == 0);
    CHECK(firstError(arr + "S s = S(1);") == "'S' takes 2 values (float w[4], int n), got 1");
    CHECK(firstError(arr + "S s; float a = s.n[0];") == "only arrays can be indexed with [...]");
    CHECK(firstError(arr + "S s; s.w[1].x = 1.0;").find("needs a vector") != std::string::npos);
    CHECK(firstError("struct S { float a[65536]; float b; };") == "'S' holds more than 65536 values with 'b'; a struct holds at most 65536");
    CHECK(firstError("struct S { float a[300]; };\nS v[300];") == "'v' holds 90000 values; a local array holds at most 65536");
    CHECK(firstError("struct P { vec2 pts[3]; };\nstruct Box { P ps[2]; };\nBox b; b.ps[1].pts[2].y = 1.0; b.ps[0] = b.ps[1];\nout = vec4(b.ps[0].pts[2].y + float(b.ps.length + b.ps[1].pts.length));") == "<no error>");
    CHECK(firstError("struct S { };") == "a struct needs at least one field");
    CHECK(firstError("struct S { float a; };\nstruct S { float b; };") == "'S' is already a type");
    CHECK(firstError("struct sin { float a; };") == "'sin' is a built-in function; pick another name");
    CHECK(firstError(hit + "float f(Hit h) { return h.d; }\nfloat k = f(vec3(1.0));").find("needs a Hit, found a vec3") != std::string::npos);
}

TEST_CASE("Sema: local arrays", "[expr][sema]") {
    CHECK(firstError("float v[4]; float w[] = {1.0, 2.0}; v[1] = w[0] + float(v.length + w.length);") == "<no error>");
    CHECK(firstError("vec3 c[2] = {vec3(1.0), vec3(0.0)}; c[1].y = 2.0; c[0] += c[1];") == "<no error>");
    CHECK(firstError("float v[4]; float a = v;") == "'v' is an array; pick an element like v[i] (v.length is how many there are)");
    CHECK(firstError("float v[3] = {1.0, 2.0};") == "'v' has 3 elements, and the list has 2 values");
    CHECK(firstError("float v[1] = {1.0, 2.0};") == "'v' has 1 element, and the list has 2 values");
    CHECK(firstError("float v[] ;") == "'v[]' takes its length from a list: 'float v[] = {1.0, 2.0};'");
    CHECK(firstError("float v[0];") == "a local array has 1 to 65536 elements");
    CHECK(firstError("float v[65537];") == "a local array has 1 to 65536 elements");
    CHECK(firstError("float v[65536];") == "<no error>");  // compile() also caps the bytes per pixel
    CHECK(firstError("float v[2] = 1.0;") == "an array's initial values are a list in braces, like '{1.0, 2.0, 3.0}', found '1.0'");
    CHECK(firstError("let v[2] = {1.0, 2.0};") == "an array is declared with its type: 'float v[4];'");
    CHECK(firstError("int k[2] = {1, 0.5};") == "element 1 of 'k' needs an int, found a float; convert it with int(...)");
    CHECK(firstError("float v[2]; v[0.5] = 1.0;") == "an array index must be an int, found float; use int(...)");
    CHECK(firstError("vec3 c[2]; c[0].xy = vec2(1.0);") == "assign one component at a time, e.g. 'v[i].x = ...;'");
    CHECK(firstError("float v[2]; v[0] = vec3(1.0);").find("assigning to 'v[...]'") == 0);
}
