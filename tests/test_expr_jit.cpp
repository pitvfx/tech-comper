#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "tc/expr/compile.h"
#include "tc/expr/jit.h"

using namespace tc::expr;

// Most JIT coverage is in test_expr_interp.cpp: every interpreter test there also runs the JIT
// and requires bit-identical pixels.

TEST_CASE("Without the JIT, programs run on the interpreter", "[expr][jit]") {
    CompileOptions noJit;
    noJit.jit = false;
    const CompileResult r = compile("return vec4(float(x));", HostInterface{.inputs = {"A"}, .uniforms = {}}, noJit);
    REQUIRE(r.ok());
    CHECK_FALSE(r.program->jit);
    tc::image::ImageBuffer out(tc::core::Box2i{0, 0, 4, 1}, tc::image::rgbaChannels());
    const ExecContext ctx;
    execute(*r.program, ctx, out.bounds(), out);  // Auto: interpreter
    CHECK(out.at(0, 3, 0) == 3.0f);
    CHECK_THROWS_AS(execute(*r.program, ctx, out.bounds(), out, Backend::Jit), std::runtime_error);
    tc::image::ImageBuffer twoChannels(out.bounds(), {"a", "b"});
    CHECK_THROWS_AS(execute(*r.program, ctx, out.bounds(), twoChannels), std::invalid_argument);
}

#if defined(TC_HAS_JIT)

TEST_CASE("JIT: LLVM compiles and runs code in this process", "[expr][jit]") {
    CHECK(tc::expr::detail::jitSmokeAdd(2, 3) == 5);
    CHECK(tc::expr::detail::jitSmokeAdd(-7, 7) == 0);  // second call reuses the compiled function
}

TEST_CASE("JIT: kernels are cached by source and host interface", "[expr][jit]") {
    const std::string src = "return vec4(float(x) * 0.25 + float(y) + 0.125);  // cache test " + std::to_string(__LINE__);
    const JitStats s0 = jitStats();
    const CompileResult a = compile(src, HostInterface{.inputs = {"A"}, .uniforms = {}});
    REQUIRE(a.ok());
    REQUIRE(a.program->jit);
    CHECK(a.program->jit->compileMs > 0.0);
    const JitStats s1 = jitStats();
    CHECK(s1.compiles == s0.compiles + 1);

    const CompileResult again = compile(src, HostInterface{.inputs = {"A"}, .uniforms = {}});
    CHECK(again.program->jit == a.program->jit);  // the same machine code
    CHECK(jitStats().cacheHits == s1.cacheHits + 1);
    CHECK(jitStats().compiles == s1.compiles);

    // A different host interface is a different kernel (uniform indices change), even if unused.
    HostInterface withUniform{.inputs = {"A"}, .uniforms = {}};
    withUniform.uniforms = {{"gain", Type::floatType(), 0}};
    const CompileResult other = compile(src, withUniform);
    CHECK(other.program->jit != a.program->jit);
    CHECK(jitStats().compiles == s1.compiles + 1);
}

TEST_CASE("JIT: generated IR follows the interpreter's semantics", "[expr][jit]") {
    const CompileResult r = compile(
        "double d = double(x) * 0.5 + double(y);\n"
        "int i = int(d);\n"
        "int q = i / (y - 3);\n"
        "return vec4(float(d), float(i + q), A(x, y).r, 1.0);\n",
        HostInterface{.inputs = {"A"}, .uniforms = {}});
    REQUIRE(r.ok());
    const std::string ll = jitDumpIR(r.program->function);
    INFO(ll);
    CHECK(ll.find("llvm.fptosi.sat.i32.f64") != std::string::npos);  // saturating int(), NaN -> 0
    CHECK(ll.find("fmuladd") == std::string::npos);                   // no FMA
    CHECK(ll.find(" fast ") == std::string::npos);                    // no fast-math flags
    CHECK(ll.find("sdiv i32") != std::string::npos);                  // guarded: see the selects
    CHECK(ll.find("!invariant.load") != std::string::npos);
}

TEST_CASE("Compile time of the reprojection kernel", "[!benchmark][expr][jit]") {
    std::ifstream file(TC_TEST_DATA_DIR "/reproject.tcx");
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();
    HostInterface h{.inputs = {}, .uniforms = {}};  // the script declares `input A;`
    const Type dbl = Type::doubleType();
    h.uniforms = {{"offset", Type::intType(), 0},        {"camFocal", dbl, 21},
                  {"camSensorW", dbl, 21},               {"camSensorH", dbl, 21},
                  {"camPos", Type::vec(Scalar::Double, 3), 21}, {"camR", Type::mat3(Scalar::Double), 21}};
    CompileOptions noJit;
    noJit.jit = false;
    {
        const auto check = compile(src, h);
        INFO(formatDiagnostics(src, check.diagnostics));
        REQUIRE(check.ok());  // or the benchmarks below time an error message
    }
    int n = 0;
    BENCHMARK("front end only (parse, check, lower, analyse, interpreter code)") {
        return compile(src, h, noJit).ok();
    };
    // The kernel cache keys on the generated code, not the text: a new host uniform makes every
    // compile a new kernel (a changed comment would hit the cache).
    BENCHMARK("front end + JIT (new kernel every time: no cache)") {
        HostInterface unique = h;
        unique.uniforms.push_back({"unique" + std::to_string(++n), Type::intType(), 0});
        return compile(src, unique).ok();
    };
    BENCHMARK("front end + JIT, cached kernel") {
        return compile(src, h).ok();
    };
}

#endif
