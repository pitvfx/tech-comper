#include <catch2/catch_test_macros.hpp>

#include <string>

#include "tc/expr/analysis.h"
#include "tc/expr/lower.h"
#include "tc/expr/parser.h"
#include "tc/expr/sema.h"

using namespace tc::expr;
using tc::expr::ir::Op;

namespace {

struct Lowered {
    ir::Function f;
    std::vector<InputAccess> access;
};

Lowered lowered(const std::string& src, int numInputs = 1) {
    HostInterface h;
    for (int i = 0; i < numInputs; ++i) h.inputs.push_back(std::string(1, char('A' + i)));
    h.uniforms = {{"offset", Type::intType(), 0}, {"gain", Type::floatType(), 0}, {"k", Type::doubleType(), 4}};
    Diagnostics d;
    Ast ast = parse(src, d);
    check(ast, h, d);
    INFO(formatDiagnostics(src, d));
    REQUIRE_FALSE(d.hasErrors());
    Lowered out{lower(ast, h), {}};
    analyzeUniformity(out.f);
    out.access = analyzeAccess(out.f, numInputs);
    return out;
}

// The first instruction with `op` (in block order), or nullptr.
const ir::Inst* first(const ir::Function& f, Op op, int skip = 0) {
    for (const auto& b : f.blocks)
        for (ir::ValueId v : b.insts)
            if (f[v].op == op && skip-- == 0) return &f[v];
    return nullptr;
}

}  // namespace

TEST_CASE("IR: straight-line code, constants pooled in the entry block", "[expr][ir]") {
    const auto l = lowered("float g = gain * 2.0;\nreturn vec4(A(x, y).rgb * g, 1.0);");
    CHECK(ir::print(l.f) ==
          "b0:\n"
          "  %0:int = builtin x   ; varying\n"
          "  %1:int = builtin y   ; varying\n"
          "  %2:float = uniform gain\n"
          "  %3:float = const 2\n"
          "  %4:float = const 1\n"
          "  %5:float = mul %2, %3\n"
          "  %6:vec3 = sample A[rgba.red,rgba.green,rgba.blue], %0, %1   ; varying\n"
          "  %7:vec3 = convert %5\n"
          "  %8:vec3 = mul %6, %7   ; varying\n"
          "  %9:vec4 = construct %8, %4   ; varying\n"
          "  %10:float = extract %9.x   ; varying\n"
          "  %11:float = extract %9.y   ; varying\n"
          "  %12:float = extract %9.z   ; varying\n"
          "  %13:float = extract %9.w   ; varying\n"
          "  ret %10, %11, %12, %13\n");  // one float per output channel
}

TEST_CASE("IR: if/else merges values with a phi; return drops dead code", "[expr][ir]") {
    const auto l = lowered(
        "float v = A(x, y).r;\n"
        "float o = 0.0;\n"
        "if (v > 0.5) o = 1.0; else if (offset > 2) o = 2.0;\n"
        "return vec4(o);\n"
        "float never = 3.0;\n");
    CHECK(ir::print(l.f) ==
          "b0:\n"
          "  %0:int = builtin x   ; varying\n"
          "  %1:int = builtin y   ; varying\n"
          "  %2:float = const 0\n"
          "  %3:float = const 0.5\n"
          "  %4:float = const 1\n"
          "  %5:int = uniform offset\n"
          "  %6:int = const 2\n"
          "  %7:float = const 2\n"
          "  %8:float = sample A[rgba.red], %0, %1   ; varying\n"
          "  %9:bool = gt %8, %3   ; varying\n"
          "  condbr %9, b4, b1\n"
          "b1:  ; preds b0\n"
          "  %11:bool = gt %5, %6\n"
          "  condbr %11, b2, b3\n"
          "b2:  ; preds b1\n"
          "  br b3\n"
          "b3:  ; preds b1 b2\n"
          "  %14:float = phi [%2, b1], [%7, b2]\n"
          "  br b5\n"
          "b4:  ; preds b0\n"
          "  br b5\n"
          "b5:  ; preds b4 b3\n"
          "  %17:float = phi [%4, b4], [%14, b3]   ; varying\n"
          "  ret %17, %17, %17, %17\n");
    // The inner phi (b3) joins on a uniform condition: uniform. The outer one (b5) is varying
    // although each incoming value is uniform: which one arrives depends on the varying branch in b0.
}

TEST_CASE("IR: a phi joining uniform branches is uniform", "[expr][ir]") {
    const auto l = lowered("float o = 0.0;\nif (offset > 2) o = 1.0;\nreturn vec4(o * A(x, y).r);");
    const ir::Inst* phi = first(l.f, Op::Phi);
    REQUIRE(phi);
    CHECK(phi->uniform);
    CHECK_FALSE(first(l.f, Op::Mul)->uniform);
}

TEST_CASE("IR: loops, continue and break; counter stays uniform", "[expr][ir]") {
    const auto l = lowered(
        "int n = 0;\n"
        "for (int f = frame - offset; f <= frame + offset; f++) {\n"
        "    if (f == frame) continue;\n"
        "    if (A(x, y, f).r > 0.5) break;\n"
        "    n++;\n"
        "}\n"
        "return vec4(float(n));\n");
    CHECK(ir::print(l.f) ==
          "b0:\n"
          "  %0:int = builtin x   ; varying\n"
          "  %1:int = builtin y   ; varying\n"
          "  %2:int = const 0\n"
          "  %3:int = builtin frame\n"
          "  %4:int = uniform offset\n"
          "  %5:float = const 0.5\n"
          "  %6:int = const 1\n"
          "  %7:int = sub %3, %4\n"
          "  br b1\n"
          "b1:  ; preds b0 b8\n"
          "  %9:int = phi [%2, b0], [%25, b8]   ; varying\n"
          "  %10:int = phi [%7, b0], [%26, b8]\n"
          "  %11:int = add %3, %4\n"
          "  %12:bool = le %10, %11\n"
          "  condbr %12, b2, b6\n"
          "b2:  ; preds b1\n"
          "  %14:bool = eq %10, %3\n"
          "  condbr %14, b7, b3\n"
          "b3:  ; preds b2\n"
          "  %16:float = sample A[rgba.red], %0, %1, %10   ; varying\n"
          "  %17:bool = gt %16, %5   ; varying\n"
          "  condbr %17, b5, b4\n"
          "b4:  ; preds b3\n"
          "  %19:int = add %9, %6   ; varying\n"
          "  br b8\n"
          "b5:  ; preds b3\n"
          "  br b6\n"
          "b6:  ; preds b1 b5\n"
          "  %22:float = convert %9   ; varying\n"
          "  ret %22, %22, %22, %22\n"
          "b7:  ; preds b2\n"
          "  br b8\n"
          "b8:  ; preds b7 b4\n"
          "  %25:int = phi [%9, b7], [%19, b4]   ; varying\n"
          "  %26:int = add %10, %6\n"
          "  br b1\n");
    // %10 (the loop counter f) is uniform; %9 (n) is varying because some pixels skip n++.
}

TEST_CASE("IR: values leaving a loop with a varying break are varying", "[expr][ir]") {
    // j only depends on the iteration, but pixels leave at different iterations.
    const auto l = lowered(
        "int j = 0;\n"
        "while (j < 10) {\n"
        "    if (A(x, y).r > float(j)) break;\n"
        "    j++;\n"
        "}\n"
        "int after = j * 2;\n"
        "return vec4(float(after));\n");
    const ir::Inst* headerPhi = first(l.f, Op::Phi);
    REQUIRE(headerPhi);
    CHECK(headerPhi->uniform);  // inside the loop: every active pixel sees the same j
    const ir::Inst* mul = first(l.f, Op::Mul);
    REQUIRE(mul);
    CHECK_FALSE(mul->uniform);  // after the loop: j differs per pixel

    // Same loop without the varying break: j is uniform after the loop too.
    const auto u = lowered("int j = 0;\nwhile (j < 10) { if (offset > j) break; j++; }\nreturn vec4(float(j * 2));");
    CHECK(first(u.f, Op::Mul)->uniform);
}

TEST_CASE("IR: && and || short-circuit", "[expr][ir]") {
    const auto l = lowered("bool b = offset > 1 || A(x, y).r > 0.5;\nreturn vec4(b ? 1.0 : 0.0);");
    const ir::Inst* phi = first(l.f, Op::Phi);
    REQUIRE(phi);
    CHECK(phi->operands.size() == 2);
    CHECK(l.f[phi->operands[0]].op == Op::Const);  // the short cut: true
    CHECK(l.f.constants[static_cast<std::size_t>(l.f[phi->operands[0]].imm)] == 1.0);
    CHECK_FALSE(phi->uniform);  // the second operand reads the image
    REQUIRE(first(l.f, Op::Select));
    CHECK(first(l.f, Op::Sample)->block != 0);  // only evaluated when offset <= 1
}

TEST_CASE("IR: component assignment, swizzles, matrices, uniform arrays", "[expr][ir]") {
    const auto l = lowered(
        "dvec3 p = dvec3(k[0], k[1], k[offset]);\n"
        "p.y = 5.0;\n"
        "dmat3 m = dmat3(p, p.zyx, dvec3(1.0));\n"
        "return vec4(vec3(transpose(m) * p), 1.0);\n");
    CHECK(first(l.f, Op::Insert)->imm == 1);
    CHECK(ir::swizzleCount(first(l.f, Op::Extract)->imm) == 3);
    CHECK(ir::swizzleIndex(first(l.f, Op::Extract)->imm, 0) == 2);
    CHECK(first(l.f, Op::MatVec) != nullptr);
    CHECK(first(l.f, Op::Uniform, 2)->operands.size() == 1);  // k[offset] is indexed
    CHECK(first(l.f, Op::MatVec)->uniform);                     // no pixel data involved
}

TEST_CASE("IR: input access analysis", "[expr][ir]") {
    SECTION("constant offsets bound the ROI and frames") {
        const auto l = lowered(
            "return vec4(A(x - 2, y).r + A(x + 3, y + 1, frame - 1).r + A(x, 1 + y, frame + 2).r + B(x, y).r);", 3);
        const InputAccess& a = l.access[0];
        CHECK(a.read);
        CHECK(a.roiBounded);
        CHECK(a.dxMin == -2);
        CHECK(a.dxMax == 3);
        CHECK(a.dyMin == 0);
        CHECK(a.dyMax == 1);
        CHECK(a.framesBounded);
        CHECK(a.frameOffsets == std::vector<int>{-1, 0, 2});
        CHECK(l.access[1].read);
        CHECK(l.access[1].frameOffsets == std::vector<int>{0});
        CHECK_FALSE(l.access[2].read);
    }
    SECTION("data-dependent positions or frames fall back") {
        const auto l = lowered(
            "int dx = int(A(x, y).r * 10.0);\n"
            "float s = A(x + dx, y).g;\n"
            "for (int f = frame - 1; f <= frame + 1; f++) s += A(x, y, f).b;\n"
            "return vec4(s);");
        CHECK_FALSE(l.access[0].roiBounded);
        CHECK_FALSE(l.access[0].framesBounded);
        CHECK(l.access[0].frameOffsets == std::vector<int>{0});  // the bounded reads it did see
    }
}
