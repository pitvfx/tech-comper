// Output params (2026-12-28): `output` declares a value, a `measure { ... }` block computes it from
// every pixel of the image.
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "tc/expr/compile.h"

using namespace tc::expr;

namespace {

CompileResult build(const std::string& source, bool jit = false) { return compile(source, {}, {.jit = jit}); }

std::string errorsOf(const std::string& source) {
    std::string out;
    for (const auto& i : build(source).diagnostics)
        if (i.severity == Diagnostic::Severity::Error) out += i.message + "\n";
    return out;
}

}  // namespace

TEST_CASE("Measure: outputs are declared and typed", "[measure][expr]") {
    const auto r = build("input plate;\noutput int whites \"White pixels\" tooltip \"How many\";\noutput dvec3 total hidden;\n"
                         "output float peak frames 2;\n"
                         "measure { if (in.r >= 1.0) whites += 1; total += dvec3(in.rgb); peak = max(peak, in.r); }\n"
                         "out = in / float(max(whites, 1));");
    REQUIRE(r.ok());
    const auto& o = r.program->outputParams;
    REQUIRE(o.size() == 3);
    CHECK(o[0].name == "whites");
    CHECK(o[0].label == "White pixels");
    CHECK(o[0].tooltip == "How many");
    CHECK(o[0].reduction == tc::core::Reduction::Sum);
    CHECK_FALSE(o[0].hidden);
    CHECK(o[1].hidden);
    CHECK(o[1].firstSlot == 1);
    CHECK(o[2].firstSlot == 4);
    CHECK(o[2].reduction == tc::core::Reduction::Max);
    CHECK(o[2].framesConstant == 2);
    CHECK(r.program->host.uniforms[std::size_t(o[1].uniform)].name == "total");
}

TEST_CASE("Measure: the allowed writes", "[measure][expr]") {
    CHECK(errorsOf("input p; output int n; measure { n++; }") == "");
    CHECK(errorsOf("input p; output vec3 lo; measure { lo = min(lo, in.rgb); }") == "");
    CHECK(errorsOf("input p; output vec3 lo; measure { lo.x = min(lo.x, in.r); lo.z = min(lo.z, in.b); }") == "");
    CHECK(errorsOf("input p; output vec3 s; measure { s += 1.0; }") == "");
    CHECK(errorsOf("float two(float a) { return a * 2.0; }\noutput float v; measure { if (x > 3) return; v += two(float(x)); }") == "");
}

TEST_CASE("Measure: output and measure stay usable as names", "[measure][expr]") {
    CHECK(errorsOf("param int output = 1;\nfloat measure = 2.0;\nout = vec4(measure * float(output));") == "");
    const std::filesystem::path root = std::filesystem::path(TC_TEST_DATA_DIR) / ".." / "..";
    int scripts = 0;
    for (const char* dir : {"examples/scripts", "macros"})
        for (const auto& f : std::filesystem::directory_iterator(root / dir)) {
            if (f.path().extension() != ".tcx") continue;
            std::ifstream in(f.path());
            const std::string text((std::istreambuf_iterator<char>(in)), {});
            INFO(f.path().string());
            CHECK(errorsOf(text) == "");
            ++scripts;
        }
    CHECK(scripts > 20);
}

TEST_CASE("Measure: refused scripts say why", "[measure][expr]") {
    const std::string forms = "'v += x;', 'v = min(v, x);' or 'v = max(v, x);'";
    struct Case {
        std::string code, message;
    };
    const std::string head = "input plate;\noutput float v;\n";
    const Case cases[] = {
        {head, "output 'v' is never measured: add measure { v += ...; }"},
        {head + "measure { }", "output 'v' is never measured"},
        {head + "measure { v = in.r; }", forms},
        {head + "measure { v -= in.r; }", forms},
        {head + "measure { v += v; }", forms},
        {head + "measure { v = max(in.r, v); }", forms},
        {head + "measure { float a = v; v += a; }", forms},
        {head + "measure { v += in.r; v = max(v, in.r); }", "'v' is already a sum"},
        {head + "measure { v += in.r; out.r = 1.0; }", "measure can't write out"},
        {head + "measure { v += in.r; float a = out.r; }", "measure can't write out"},
        {head + "measure { v += in.r; return in; }", "measure returns nothing"},
        {head + "measure { v += in.r; write(x, y); }", "measure can't write"},
        {head + "void w() { write(1, 1, vec4(1.0)); }\nmeasure { v += in.r; w(); }", "measure can't write"},
        {"input plate;\nfeedback prev start 1;\noutput float v;\nmeasure { v += prev(x, y, frame - 1).r; }", "measure can't read 'prev'"},
        {"input plate;\nfeedback prev start 1;\noutput float v;\nfloat p() { return prev(x, y, frame - 1).r; }\nmeasure { v += p(); }",
         "measure can't read 'prev'"},
        {"input plate;\nfeedback prev start 1;\noutput float v;\nfloat p(input s) { return s(x, y, frame - 1).r; }\nmeasure { v += p(prev); }",
         "measure can't read 'prev'"},
        {head + "measure { v += in.r; }\nv = 1.0;", "'v' is an output: only measure writes it"},
        {head + "measure { v += in.r; }\nv += 1.0;", "'v' is an output: only measure writes it"},
        {head + "measure { v += in.r; }\nmeasure { v += in.g; }", "only one measure block"},
        {"output float v = 1.0;\nmeasure { v += 1.0; }", "an output has no default"},
        {"output float v[3];\nmeasure { v += 1.0; }", "an output can't be an array"},
        {"output bool b;\nmeasure { b += 1; }", "int, float, double or their vectors"},
        {"output mat3 m;\nmeasure { m += 1; }", "int, float, double or their vectors"},
        {"param float gain = 1.0;\noutput float gain;\nmeasure { gain += 1.0; }", "'gain' is already a param"},
        {"output float v;\noutput float v;\nmeasure { v += 1.0; }", "'v' is already an output"},
        {head + "if (x > 1) { measure { v += in.r; } }", "goes at the top level"},
        {head + "void f() { measure { v += in.r; } }", "goes at the top level"},
        {head + "float f() { return v; }\nmeasure { v += f(); }", "measure can't read 'v'"},
        {"output float v frames 300;\nmeasure { v += 1.0; }", "0 to 256"},
        {"param float g = 1.0;\noutput float v frames g;\nmeasure { v += 1.0; }", "an int param"},
        {"output int n;\nmeasure { n += 0.5; }", "needs an int"},
        {"float a = 1.0;\noutput float v;\nmeasure { v += 1.0; }", "go at the top of the script"},
        {head + "float a = 1.0;\nmeasure { v += a; }", "unknown name 'a'"},
    };
    for (const Case& c : cases) {
        INFO(c.code);
        const std::string e = errorsOf(c.code);
        INFO(e);
        CHECK(e.find(c.message) != std::string::npos);
    }
}
