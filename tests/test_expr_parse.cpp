#include <catch2/catch_test_macros.hpp>

#include <string>

#include "tc/expr/lexer.h"
#include "tc/expr/parser.h"

using namespace tc::expr;

namespace {

// Dump of the top-level block, without the outer "(block ...)".
std::string parsed(std::string_view src) {
    Diagnostics d;
    const Ast ast = parse(src, d);
    INFO(formatDiagnostics(src, d));
    REQUIRE_FALSE(d.hasErrors());
    std::string out;
    for (const Stmt* s : ast.root->body) out += (out.empty() ? "" : " ") + dump(*s);
    return out;
}

// Dump of a single expression, parsed as `return <expr>;`.
std::string expr(const std::string& src) {
    const std::string s = parsed("return " + src + ";");
    return s.substr(8, s.size() - 9);  // strip "(return " and ")"
}

Diagnostics errors(std::string_view src) {
    Diagnostics d;
    (void)parse(src, d);
    return d;
}

}  // namespace

TEST_CASE("Lexer: tokens, numbers and positions", "[expr][parse]") {
    Diagnostics d;
    const auto t = lex("let a = 1.5e3;\n  b += .5 // c\n/* x\n y */ 12 >= 1. ", d);
    REQUIRE_FALSE(d.hasErrors());
    REQUIRE(t.size() == 12);
    CHECK(t[0].kind == Tok::Let);
    CHECK(t[1].kind == Tok::Ident);
    CHECK(t[1].text == "a");
    CHECK(t[3].kind == Tok::RealLit);
    CHECK(t[3].text == "1.5e3");
    CHECK(t[5].kind == Tok::Ident);  // b, line 2 column 3
    CHECK(t[5].loc.line == 2);
    CHECK(t[5].loc.column == 3);
    CHECK(t[6].kind == Tok::PlusAssign);
    CHECK(t[7].kind == Tok::RealLit);
    CHECK(t[7].text == ".5");
    CHECK(t[8].kind == Tok::IntLit);  // after the block comment, line 4
    CHECK(t[8].loc.line == 4);
    CHECK(t[8].loc.column == 7);
    CHECK(t[9].kind == Tok::Ge);
    CHECK(t[10].kind == Tok::RealLit);
    CHECK(t[11].kind == Tok::End);

    const auto u = lex("1.x 1.e5 2e-3", d);  // int then member access; reals with exponents
    CHECK(u[0].kind == Tok::IntLit);
    CHECK(u[1].kind == Tok::Dot);
    CHECK(u[3].kind == Tok::RealLit);
    CHECK(u[3].text == "1.e5");
    CHECK(u[4].kind == Tok::RealLit);
}

TEST_CASE("Lexer reports bad characters and numbers", "[expr][parse]") {
    Diagnostics d;
    (void)lex("a & b\n  c $ 1e+ 3abc /* open", d);
    REQUIRE(d.size() == 5);
    CHECK(d[0].message == "'&' isn't supported; use '&&' for logical and");
    CHECK(d[1].line == 2);
    CHECK(d[1].column == 5);
    CHECK(d[1].message == "unexpected character '$'");
    CHECK(d[2].message == "number has an exponent 'e' without digits after it");
    CHECK(d[3].message == "invalid number '3abc'");
    CHECK(d[4].message == "comment starting here is never closed with '*/'");
}

TEST_CASE("Parser: operator precedence and associativity", "[expr][parse]") {
    CHECK(expr("a + b * c") == "(+ a (* b c))");
    CHECK(expr("a - b - c") == "(- (- a b) c)");
    CHECK(expr("a / b * c % d") == "(% (* (/ a b) c) d)");
    CHECK(expr("-a * b") == "(* (- a) b)");
    CHECK(expr("!a && b || c && !d") == "(|| (&& (! a) b) (&& c (! d)))");
    CHECK(expr("a < b == c >= d") == "(== (< a b) (>= c d))");
    CHECK(expr("a + b < c * d") == "(< (+ a b) (* c d))");
    CHECK(expr("(a + b) * c") == "(* (+ a b) c)");
    CHECK(expr("c ? a : b ? d : e") == "(? c a (? b d e))");
    CHECK(expr("a || b ? 1 : 2") == "(? (|| a b) 1 2)");
    CHECK(expr("1 + 2.5 + 1e30 + true") == "(+ (+ (+ 1 2.5) 1e+30) true)");
}

TEST_CASE("Parser: ** is pow, above unary minus, right-associative", "[expr][parse]") {
    CHECK(expr("a ** b") == "(call ** a b)");
    CHECK(expr("a**b") == "(call ** a b)");
    CHECK(expr("-a ** 2") == "(- (call ** a 2))");
    CHECK(expr("2 ** 3 ** 2") == "(call ** 2 (call ** 3 2))");
    CHECK(expr("a * b ** 2") == "(* a (call ** b 2))");
    CHECK(expr("a ** 2 * b") == "(* (call ** a 2) b)");
    CHECK(expr("2 ** -1") == "(call ** 2 (- 1))");
    CHECK(expr("f(a).x ** v[1]") == "(call ** (. (call f a) x) (index v 1))");
    CHECK(errors("return a * *b;").hasErrors());  // spaced apart it is two '*', not '**'
    CHECK(errors("return a ** ;").hasErrors());
}

TEST_CASE("Parser: calls, members, indexing", "[expr][parse]") {
    CHECK(expr("A(x, y).depth.Z") == "(. (. (call A x y) depth) Z)");
    CHECK(expr("A(x + 1, y, frame - 1).rgb") == "(. (call A (+ x 1) y (- frame 1)) rgb)");
    CHECK(expr("transpose(camR[i]) * (w - camPos[i])") ==
          "(* (call transpose (index camR i)) (- w (index camPos i)))");
    CHECK(expr("vec4(0.0)") == "(call vec4 0.0)");
    CHECK(expr("f()") == "(call f)");
    CHECK(expr("v.xy.x") == "(. (. v xy) x)");
    CHECK(expr("-v.x") == "(- (. v x))");
}

TEST_CASE("Parser: statements", "[expr][parse]") {
    CHECK(parsed("let a = 1; double d = 2.0; dvec3 w = dvec3(0.0);") ==
          "(let a 1) (decl double d 2.0) (decl dvec3 w (call dvec3 0.0))");
    CHECK(parsed("a = 1; a += 2; a -= 3; a *= 4; a /= 5; v.x = 1; a++; a--; ++a; --a;") ==
          "(= a 1) (+= a 2) (-= a 3) (*= a 4) (/= a 5) (= (. v x) 1) (++ a) (-- a) (++ a) (-- a)");
    CHECK(parsed("if (a) b = 1; else if (c) { b = 2; } else b = 3;") ==
          "(if a (= b 1) (if c (block (= b 2)) (= b 3)))");
    CHECK(parsed("for (int f = 0; f <= 10; f++) { if (f == 5) continue; break; }") ==
          "(for (decl int f 0) (<= f 10) (++ f) (block (if (== f 5) (continue)) (break)))");
    CHECK(parsed("for (;;) ;") == "(for _ _ _ (block))");
    CHECK(parsed("while (n < 3) n += 1;") == "(while (< n 3) (+= n 1))");
    CHECK(parsed("return vec4(1.0); return;") == "(return (call vec4 1.0)) (return _)");
    CHECK(parsed("a + 1;") == "(expr (+ a 1))");  // parses; sema rejects it
}

TEST_CASE("Parser reports several errors with positions and recovers", "[expr][parse]") {
    const std::string src =
        "double d = A(x, y).depth.Z\n"   // missing ';'
        "if (d = 0) return vec4(0.0);\n"  // '=' instead of '=='
        "float = 1;\n"                    // missing name
        "float k;\n"                      // missing initial value
        "else x = 1;\n"
        "return vec4(d);\n";              // fine: parsing continued
    Diagnostics d;
    const Ast ast = parse(src, d);
    REQUIRE(d.errorCount() == 5);
    CHECK(d[0].line == 1);
    CHECK(d[0].column == 27);  // right after 'Z', where the ';' belongs
    CHECK(d[0].message == "expected ';', found 'if'");
    CHECK(d[1].line == 2);
    CHECK(d[1].message == "expected ')' to close the 'if' condition, found '=' ('=' assigns; use '==' to compare)");
    CHECK(d[2].line == 3);
    CHECK(d[2].message == "expected a variable name after 'float', found '='");
    CHECK(d[3].message == "variable 'k' needs an initial value: 'float k = ...;'");
    CHECK(d[4].message == "'else' without a matching 'if'");
    REQUIRE_FALSE(ast.root->body.empty());
    CHECK(dump(*ast.root->body.back()) == "(return (call vec4 d))");
}

TEST_CASE("Parser: more error messages", "[expr][parse]") {
    CHECK(errors("float3 v = 1;")[0].message == "unknown type 'float3'");
    CHECK(errors("return (a + b;")[0].message == "expected ')', found ';'");
    CHECK(errors("return a.;")[0].message == "expected a member name after '.', found ';'");
    CHECK(errors("return a.b(c);")[0].message == "only functions, types and inputs can be called");
    CHECK(errors("return 3000000000;")[0].message == "integer 3000000000 is too large (the maximum is 2147483647)");
    CHECK(errors("{ a = 1; ")[0].message == "expected '}' to close the block, found end of input");
    CHECK(errors("a = 1; }")[0].message == "unmatched '}'");
    CHECK(errors("return a ? b;")[0].message == "expected ':' in '?:', found ';'");
    // Deep nesting is an error, not a stack overflow.
    CHECK(errors("return " + std::string(5000, '(') + "1;")[0].message == "code is nested too deeply");
    CHECK(errors("return " + [] { std::string m; for (int i = 0; i < 5000; ++i) m += "- "; return m; }() + "1;")[0].message == "code is nested too deeply");
}

TEST_CASE("Error output shows the source line with a caret", "[expr][parse]") {
    const std::string src = "double d = 1.0;\n\tif (d = 0) return vec4(0.0);\n";
    Diagnostics d;
    (void)parse(src, d);
    REQUIRE(d.errorCount() == 1);
    CHECK(formatDiagnostics(src, d) ==
          "2:8: error: expected ')' to close the 'if' condition, found '=' ('=' assigns; use '==' to compare)\n"
          "    \tif (d = 0) return vec4(0.0);\n"
          "    \t      ^\n");
}

TEST_CASE("Error count is capped", "[expr][parse]") {
    std::string src;
    for (int i = 0; i < 50; ++i) src += "float = 1;\n";
    const Diagnostics d = errors(src);
    CHECK(d.errorCount() == Diagnostics::kMaxErrors);
}

TEST_CASE("closestMatch suggests likely typos only", "[expr][parse]") {
    const std::vector<std::string> names{"offset", "frame", "width", "camFocal"};
    CHECK(closestMatch("ofset", names) == "offset");
    CHECK(closestMatch("fram", names) == "frame");
    CHECK(closestMatch("camfocal", names) == "camFocal");
    CHECK(closestMatch("zzz", names).empty());
}

TEST_CASE("Parser: user functions at the top level", "[expr][parse][functions]") {
    Diagnostics d;
    const std::string src = "input src;\nfloat luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
                             "void nothing() { return; }\nparam float gain = 1.0;\nout = vec4(luma(src(x, y).rgb) * gain);";
    const Ast ast = parse(src, d);
    INFO(formatDiagnostics(src, d));
    REQUIRE_FALSE(d.hasErrors());  // params may follow function definitions
    REQUIRE(ast.functions.size() == 2);
    CHECK(ast.functions[0].name == "luma");
    CHECK(ast.functions[0].returnType == Type::floatType());
    REQUIRE(ast.functions[0].params.size() == 1);
    CHECK(ast.functions[0].params[0].name == "c");
    CHECK(ast.functions[0].params[0].type == Type::vec(Scalar::Float, 3));
    CHECK(ast.functions[1].returnType.isVoid());
    CHECK(ast.functions[1].params.empty());
    CHECK(dump(*ast.root->body[0]) == "(func 0)");
    CHECK(dump(*ast.functions[0].body).starts_with("(block (return (call dot c (call vec3 0.2126"));

    // Not inside blocks; parameters need types; arrays are read-only and sized.
    CHECK(errors("if (x > 0) { float f(float a) { return a; } }")[0].message ==
          "functions are defined at the top level of the script, not inside a block or another function");
    CHECK(errors("float f(a) { return a; }")[0].message == "unknown type 'a'");
    CHECK(errors("float f(float) { return 1.0; }")[0].message == "expected the parameter's name after its type, found ')'");
    CHECK(errors("float f(float a[0]) { return a; }")[0].message == "an array parameter has 1 to 65536 elements");
    CHECK(errors("float f(out float a[3]) { return 1.0; }")[0].message == "an array parameter is read-only: it can't be out or inout");
    CHECK(errors("float f(void a) { return 1.0; }")[0].message == "a parameter can't be void");
    // A variable called like a type-and-name is still a declaration.
    CHECK(parsed("float a = 1.0;") == "(decl float a 1.0)");
}
