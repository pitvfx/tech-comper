#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <tuple>
#include <span>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/expr/jit.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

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

namespace {

// A scratch directory for the disk cache, removed after the test; restores "off".
struct DiskCacheDir {
    std::filesystem::path dir;
    DiskCacheDir() {
        dir = std::filesystem::temp_directory_path() /
              ("tc_kernel_cache_test_" + std::to_string(std::random_device{}()) + "_" + std::to_string(std::random_device{}()));
        jitSetDiskCache(dir.string());
    }
    ~DiskCacheDir() {
        jitSetDiskCache("");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    std::vector<std::filesystem::path> entries() const {
        std::vector<std::filesystem::path> v;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".o" && it->path().filename().string().rfind("own-", 0) != 0) v.push_back(it->path());  // kernels, not own math
        return v;
    }
};

std::vector<float> runRgba(const Program& p, Backend backend) {
    tc::image::ImageBuffer out(tc::core::Box2i{0, 0, 37, 5}, tc::image::rgbaChannels());
    const ExecContext ctx;
    execute(p, ctx, out.bounds(), out, backend);
    std::vector<float> v;
    for (int c = 0; c < 4; ++c)
        for (int y = 0; y < 5; ++y)
            for (int x = 0; x < 37; ++x) v.push_back(out.at(c, x, y));
    return v;
}

bool sameBits(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

}  // namespace

TEST_CASE("JIT disk cache: a kernel compiled once loads from disk and gives the same bits", "[expr][jit][diskcache]") {
    DiskCacheDir cache;
    // Host functions (inverse) are called by name, so the loaded object links in this process;
    // own math (tables as globals) and a loop exercise the rest. A unique comment would not do:
    // the key is the IR, so the line number makes this test's kernel its own.
    const std::string src = "mat3 m = mat3(2.0 + float(x), 1.0, 0.0, 0.5, 3.0, float(y), 0.0, 0.25, 4.0);\n"
                            "vec3 i = inverse(m) * vec3(1.0, 2.0, 3.0);\n"
                            "float s = 0.0; for (int k = 0; k < 3; ++k) s += sin(float(x * k) * 0.37) * pow(1.5, float(k));\n"
                            "return vec4(i.x, i.z + s, exp(float(y) * 0.1), float(" + std::to_string(__LINE__) + "));\n";
    const HostInterface h{.inputs = {}, .uniforms = {}};
    const JitStats s0 = jitStats();
    const CompileResult a = compile(src, h);
    REQUIRE(a.ok());
    REQUIRE(a.program->jit);
    CHECK_FALSE(a.program->jit->fromDisk);
    CHECK(jitStats().diskWrites == s0.diskWrites + 1);
    REQUIRE(cache.entries().size() == 1);
    const std::vector<float> compiled = runRgba(*a.program, Backend::Jit);
    CHECK(sameBits(compiled, runRgba(*a.program, Backend::Interpreter)));

    tc::expr::detail::jitForgetKernels();  // as a new process would: only the disk has it
    const CompileResult b = compile(src, h);
    REQUIRE(b.ok());
    REQUIRE(b.program->jit);
    CHECK(b.program->jit->fromDisk);
    CHECK(b.program->jit != a.program->jit);
    CHECK(jitStats().diskHits == s0.diskHits + 1);
    CHECK(jitStats().diskWrites == s0.diskWrites + 1);
    CHECK(sameBits(runRgba(*b.program, Backend::Jit), compiled));

    // A damaged entry is ignored and rewritten.
    const std::filesystem::path entry = cache.entries().front();
    const auto size = std::filesystem::file_size(entry);
    std::filesystem::resize_file(entry, size - 7);
    tc::expr::detail::jitForgetKernels();
    const CompileResult c = compile(src, h);
    REQUIRE(c.program->jit);
    CHECK_FALSE(c.program->jit->fromDisk);
    CHECK(jitStats().diskWrites == s0.diskWrites + 2);
    CHECK(std::filesystem::file_size(entry) == size);
    CHECK(sameBits(runRgba(*c.program, Backend::Jit), compiled));

    // An entry whose IR differs (a hash collision, or a file copied over) is never loaded: the
    // file holds the IR it was compiled from and is compared in full.
    const CompileResult d0 = compile("return vec4(float(x) * 3.0, 1.0, 2.0, float(" + std::to_string(__LINE__) + "));", h);
    REQUIRE(d0.program->jit);
    REQUIRE(cache.entries().size() == 2);
    std::filesystem::path otherEntry;
    for (const auto& p : cache.entries())
        if (p != entry) otherEntry = p;
    std::filesystem::copy_file(otherEntry, entry, std::filesystem::copy_options::overwrite_existing);
    tc::expr::detail::jitForgetKernels();
    const CompileResult e = compile(src, h);
    REQUIRE(e.program->jit);
    CHECK_FALSE(e.program->jit->fromDisk);
    CHECK(sameBits(runRgba(*e.program, Backend::Jit), compiled));
}

TEST_CASE("JIT disk cache: off when no directory is set", "[expr][jit][diskcache]") {
    jitSetDiskCache("");
    CHECK(jitDiskCache().empty());
    const JitStats s0 = jitStats();
    const CompileResult a = compile("return vec4(float(y) * 0.5, float(" + std::to_string(__LINE__) + "), 0.0, 1.0);", HostInterface{});
    REQUIRE(a.program->jit);
    CHECK(jitStats().diskWrites == s0.diskWrites);
    CHECK(jitStats().diskHits == s0.diskHits);
}

TEST_CASE("Compile time with the disk cache", "[!benchmark][expr][jit][diskcache]") {
    std::ifstream file(TC_TEST_DATA_DIR "/reproject.tcx");
    std::stringstream ss;
    ss << file.rdbuf();
    const std::string src = ss.str();
    HostInterface h{.inputs = {}, .uniforms = {}};
    const Type dbl = Type::doubleType();
    h.uniforms = {{"offset", Type::intType(), 0},        {"camFocal", dbl, 21},
                  {"camSensorW", dbl, 21},               {"camSensorH", dbl, 21},
                  {"camPos", Type::vec(Scalar::Double, 3), 21}, {"camR", Type::mat3(Scalar::Double), 21}};
    const std::string blur = "input A; vec4 s = vec4(0.0);\n"
                             "for (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) s += A(x + i, y + j);\n"
                             "out = s / 81.0;\n";
    const std::string fbm = "out = vec4(fbm(vec3(float(x) * 0.01, float(y) * 0.01, float(frame) * 0.1), 5));\n";
    DiskCacheDir cache;
    for (const auto& [name, text, host] : {std::tuple{"reprojection", src, h}, std::tuple{"9x9 blur", blur, HostInterface{}},
                                           std::tuple{"fbm(vec3, 5)", fbm, HostInterface{}}}) {
        tc::expr::detail::jitForgetKernels();
        jitSetDiskCache("");
        const CompileResult cold = compile(text, host);
        REQUIRE(cold.ok());
        REQUIRE(cold.program->jit);
        jitSetDiskCache(cache.dir.string());
        tc::expr::detail::jitForgetKernels();
        REQUIRE_FALSE(compile(text, host).program->jit->fromDisk);  // writes the entry
        double loadMs = 1e9;
        for (int k = 0; k < 10; ++k) {
            tc::expr::detail::jitForgetKernels();
            const CompileResult hit = compile(text, host);
            REQUIRE(hit.program->jit->fromDisk);
            loadMs = std::min(loadMs, hit.program->jit->compileMs);
        }
        std::printf("%-14s compiled %.1f ms, from the disk cache %.2f ms (best of 10)\n", name, cold.program->jit->compileMs, loadMs);
    }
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
    // Saturating int(), NaN -> 0 (in a vector body, the vector form).
    CHECK((ll.find("llvm.fptosi.sat.i32.f64") != std::string::npos || ll.find("llvm.fptosi.sat.v8i32.v8f64") != std::string::npos));
    CHECK(ll.find("fmuladd") == std::string::npos);  // no FMA
    CHECK(ll.find(" fast ") == std::string::npos);   // no fast-math flags
    CHECK((ll.find("sdiv i32") != std::string::npos || ll.find("sdiv <8 x i32>") != std::string::npos));  // guarded: see the selects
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

TEST_CASE("JIT: own math is compiled once per process, not per kernel", "[expr][jit][math]") {
    // Two different kernels calling the same functions: the second compiles none of them.
    const HostInterface h{.inputs = {}, .uniforms = {}};
    const CompileResult a = compile("double u = double(x) * 0.1; return vec4(float(pow(u, 1.5) + atan2(u, 2.0)), float(" +
                                        std::to_string(__LINE__) + "), 0.0, 1.0);", h);
    REQUIRE(a.program->jit);
    const int made = jitStats().ownFunctions;
    CHECK(made > 0);
    const CompileResult b = compile("double u = double(y) * 0.3; return vec4(float(atan2(2.0, u) - pow(u, 0.5)), float(" +
                                        std::to_string(__LINE__) + "), 1.0, 1.0);", h);
    REQUIRE(b.program->jit);
    CHECK(jitStats().ownFunctions == made);
    CHECK(sameBits(runRgba(*b.program, Backend::Jit), runRgba(*b.program, Backend::Interpreter)));
}

#endif

TEST_CASE("JIT SPMD: the vector body gives the scalar body's bits, branches that split the lanes and rows' ends included", "[expr][jit][spmd]") {
    // Always: every kernel the vector body can run gets it (Auto picks math-heavy ones only).
    struct Restore {
        SpmdMode m = jitSpmd();
        ~Restore() { jitSetSpmd(m); }
    } restore;
    const char* scripts[] = {
        // straight math, ints, doubles, bools, matrices
        "input A; double d = double(x) * 0.37 - double(y) * 1.5; int i = int(d) % 7 - (x / (y - 3));\n"
        "bool odd = (x + y) % 2 == 1; mat3 m = mat3(1.0, 2.0, float(i), 0.5, float(y), 1.0, 0.0, 1.0, float(x));\n"
        "vec3 v = m * vec3(float(x), 1.0, float(odd ? 1 : 0));\n"
        "return vec4(float(d), float(i), v.x + v.y, fract(v.z * 0.001));",
        // noise family and random
        "input A; vec2 p = vec2(float(x), float(y)) * 0.07;\n"
        "return vec4(noise(p), fbm(vec3(p, 0.3), 4, 2), random(x, y), worley(p));",
        // varying branches: lanes split on many chunks
        "input A; float v = 0.0;\n"
        "if ((x / 3 + y) % 4 == 0) v = noise(vec2(float(x), float(y)) * 0.1); else if (x % 5 == 2) return vec4(1.0);\n"
        "return vec4(v, float(x), float(y), 1.0);",
        // a loop with a varying trip count (lanes leave it at different times)
        "input A; float s = 0.0; for (int i = 0; i < (x * 7 + y) % 11; ++i) s += sin(float(i) * 0.3 + float(x));\n"
        "return vec4(s, 0.0, 0.0, 1.0);",
        // reads (per lane), exact and filtered, and calls
        "input A; vec4 a = A(x + 1, y - 2); vec4 f = A(float(x) * 0.7 + 0.25, float(y) * 1.3, cubic);\n"
        "return vec4(a.r + f.g, atan2(f.b, a.g + 1.0), tan(a.r * 0.1), pow(abs(f.r) + 1.0, 1.5));",
        // the masked body: a uniform counter used after a varying break, a phi after the loop
        "input A; int i = 0; float z = 0.0;\n"
        "for (; i < 20; ++i) { z = z * 0.9 + float(x % 7) * 0.3; if (z > float(y % 9)) break; }\n"
        "float w = i < 20 ? z : -1.0; return vec4(float(i), z, w, 1.0);",
        // nested loops: the inner one's result used in the outer, varying breaks in both, a return in the inner
        "input A; float acc = 0.0; int n = 0;\n"
        "for (int j = 0; j < 6; ++j) { float s = 0.0;\n"
        "  for (int k = 0; k < (x + j) % 5; ++k) { s += float(k * j) * 0.25; if (s > float(y)) break; if (x * j == 77) return vec4(9.0); }\n"
        "  acc += s; ++n; if (acc > float(x % 13)) break; }\n"
        "return vec4(acc, float(n), 0.0, 1.0);",
        // while with a varying continue (back edges from two places), different steps
        "input A; int i = 0; float s = 0.0;\n"
        "while (i < 30) { if ((i + x) % 3 == 0) { i += 2; s += 1.0; continue; } i += 1; s += sin(float(i)); if (s > float(y % 6)) break; }\n"
        "return vec4(s, float(i), 0.0, 1.0);",
        // a uniform loop inside a varying branch, a varying loop after it; reads in the loop
        "input A; vec4 c = vec4(0.0);\n"
        "if (x % 3 != 1) { for (int k = 0; k < 4; ++k) c += A(x + k, y) * 0.25; } else { c = vec4(noise(vec2(float(x), float(y)) * 0.2)); }\n"
        "int t = 0; while (c.r < 2.0 && t < 12) { c.r += 0.3 + float(x % 4) * 0.1; ++t; }\n"
        "out = c; out.a = float(t);",
        // local arrays: a sort with a data-dependent inner loop (varying indices, masked stores)
        "input A; float v[9]; int n = 0;\n"
        "for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) { v[n] = A(x + i, y + j).r; ++n; }\n"
        "for (int i = 1; i < 9; ++i) { float k = v[i]; int j = i - 1; while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; --j; } v[j + 1] = k; }\n"
        "return vec4(v[4], v[0], v[8], 1.0);",
        // writes at varying indices inside varying branches, reads at clamped indices, a table
        "input A; int h[6]; vec2 t[] = {vec2(0.1, 0.2), vec2(0.3, 0.5), vec2(0.7, 1.1)};\n"
        "for (int i = 0; i < 12; ++i) { int b = (x * 3 + y * i) % 7; if (b < 6 && (x + i) % 2 == 0) h[b] += i; else if (b == 6) h[x % 6] -= 1; }\n"
        "vec2 q = t[(x + y) % 4]; return vec4(float(h[0] + h[3]), float(h[y % 6]), q.x, q.y + float(h[-2 + x % 9]));",
        // window reads as vector loads (step 1) or gathers: a neighbourhood loop, taps outside loops
        "input A; vec3 a = vec3(0.0); for (int j = -1; j <= 1; ++j) for (int i = -2; i <= 2; ++i) a += A(x + i, y + j).rgb;\n"
        "vec4 c = A(x - 1, y) + A(x, y + 1) * 0.5; out.rgb = a * 0.1 + c.rgb; out.a = c.a;",
        // filtered reads with proven footprints (sampleFilteredLanes): translates (vector loads
        // per tap at step 1, a fraction the same in every lane), float and double positions
        "input A; vec4 b = A(float(x) - 1.8, float(y) + 0.3); vec4 c = A(float(x) + 2.7, float(y) - 1.1, cubic);\n"
        "dvec4 l = A(double(x) + 0.5 - 3.25, double(y) + 0.5, lanczos4); out = b * 0.3 + c * 0.5 + vec4(l) * 0.2;",
        // a fraction per lane under a declared radius (gathers), impulse, mitchell
        "input A max 3; vec4 w = A(float(x) + fract(float(x) * 0.37) * 2.0, float(y) + fract(float(y) * 0.29) * 2.0, sinc4);\n"
        "vec4 i = A(float(x) + 0.5, float(y) - 0.75, impulse); vec4 m = A(float(x) + 0.1, float(y) + 0.2, mitchell);\n"
        "out = w + i * 0.5 + m * 0.25;",
        // a filtered neighbourhood loop
        "input A; vec4 a = vec4(0.0); for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i)\n"
        "a += A(float(x + i) + 0.75, float(y + j) + 0.25, lanczos6); out = a / 25.0;",
    };
    tc::graph::Graph g;
    auto& src = g.create<tc::nodes::Expression>();
    src.setFormat(tc::core::Box2i{0, 0, 64, 40});
    REQUIRE(src.setSource("out = vec4(float((x * 13 + y * 7) % 17) / 17.0 - 0.2, float(x) * 0.1, float(y % 5), 1.0);").empty());
    tc::render::TileCache cache(64ull << 20);
    tc::render::Evaluator ev(cache);
    const std::vector<int> frames{1};
    std::vector<tc::image::TileView> views{ev.view(&src, tc::graph::RenderContext{1.0}, src.getRegionOfDefinition({}))};
    const InputFrames in{views, frames};
    ExecContext ctx;
    ctx.frame = 1;
    ctx.width = 64;
    ctx.height = 40;
    ctx.inputs = std::span<const InputFrames>(&in, 1);
    // 12 threads: sites outside loops whose windows would be copies read through the view (no window).
    for (int threads : {1, 12})
    for (const char* script : scripts) {
        INFO(script << "\nthreads " << threads);
        ctx.threads = threads;
        // Widths that aren't multiples of 8 (partial chunks), off the origin, across the source's
        // edges; then inside it, where sampled calls borrow the source's tile as their window
        // (steps 2 and 4 read it with strided loads, 3 gathers).
        const std::pair<int, tc::core::Box2i> calls[] = {
            {1, {-3, -2, 34, 21}},  {2, {-12, -12, 26, 8}}, {3, {-3, -3, 36, 21}}, {4, {-12, -12, 64, 28}},
            {2, {4, 4, 30, 20}},    {3, {3, 3, 30, 21}},    {4, {4, 4, 44, 24}},
        };
        for (const auto& [step, box] : calls) {
            INFO("step " << step << " box " << box.x1 << " " << box.y1 << " " << box.x2 << " " << box.y2);
            const tc::core::Box2i outBox{box.x1 / step, box.y1 / step, box.x2 / step, box.y2 / step};
            std::vector<tc::image::ImageBuffer> results;
            // Auto too: neighbourhoods get a vector version for step 1 (windows present) and a scalar one.
            for (SpmdMode mode : {SpmdMode::Off, SpmdMode::Always, SpmdMode::Auto}) {
                jitSetSpmd(mode);
                const CompileResult r = compile(script, HostInterface{});
                INFO(formatDiagnostics(script, r.diagnostics));
                REQUIRE(r.ok());
                REQUIRE(r.program->jit);
                const std::string ir = jitDumpIR(r.program->function);
                if (mode != SpmdMode::Auto) CHECK((ir.find("v.chunk") != std::string::npos) == (mode == SpmdMode::Always));
                if (mode == SpmdMode::Auto && std::string(script).find("int i = -2; i <= 2") != std::string::npos)
                    CHECK(ir.find(".vector") != std::string::npos);
                if (mode == SpmdMode::Auto && std::string(script).find("lanczos6") != std::string::npos)
                    CHECK(ir.find("fv.seq") != std::string::npos);  // filtered reads 8 wide (the step-1 version)
                results.emplace_back(outBox, tc::image::rgbaChannels());
                execute(*r.program, ctx, box, results.back(), Backend::Jit, step);
            }
            for (std::size_t k = 1; k < results.size(); ++k) {
                INFO("mode " << k);
                int differ = 0;
                for (int c = 0; c < 4; ++c)
                    for (int y = outBox.y1; y < outBox.y2; ++y)
                        for (int x = outBox.x1; x < outBox.x2; ++x) {
                            const float a = results[0].at(c, x, y), v = results[k].at(c, x, y);
                            differ += std::memcmp(&a, &v, sizeof(float)) != 0;
                        }
                CHECK(differ == 0);
            }
        }
    }
}

TEST_CASE("Gather calls split around borrowed windows give the bits of unsplit ones", "[expr][windows]") {
    // On many threads, reads outside loops get no copied window; a call then borrows the tile over
    // its interior and runs its edge bands through the views. One thread copies windows (no split).
    const tc::core::Box2i fmt{0, 0, 700, 530};
    const char* script =
        "input s; out.rgb = (s(x - 1, y).rgb + s(x, y + 1).rgb * 0.5 + s(x + 2, y - 1).rgb) * 0.3; out.a = s(x, y - 2).a + float(x % 3);";
    for (Backend backend : {Backend::Jit, Backend::Interpreter}) {
        INFO("backend " << int(backend));
        std::vector<tc::image::ImageBuffer> results;
        for (int threads : {1, 12}) {
            tc::graph::Graph g;
            auto& src = g.create<tc::nodes::Expression>();
            src.setFormat(fmt);
            REQUIRE(src.setSource("out = vec4(float((x * 13 + y * 7) % 17) * 0.1, float(x) * 0.01, float(y % 5), float(x + y) * 0.001);").empty());
            auto& e = g.create<tc::nodes::Expression>();
            REQUIRE(e.setSource(script).empty());
            e.setBackend(backend);
            REQUIRE(g.connect(e, 0, &src));
            tc::render::TileCache cache(256ull << 20);
            tc::render::Evaluator ev(cache, {threads});
            results.push_back(ev.readRegion(&e, tc::graph::RenderContext{1.0}, fmt));
        }
        int differ = 0;
        for (std::size_t c = 0; c < 4; ++c)
            for (int y = fmt.y1; y < fmt.y2; ++y)
                for (int x = fmt.x1; x < fmt.x2; ++x) {
                    const float a = results[0].at(int(c), x, y), b = results[1].at(int(c), x, y);
                    differ += std::memcmp(&a, &b, sizeof(float)) != 0;
                }
        CHECK(differ == 0);
    }
}
