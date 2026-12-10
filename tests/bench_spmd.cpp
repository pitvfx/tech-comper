// SPMD kernels (2026-12-08): the vector body against the scalar one, A/B in one run.
//   ./build/release-native/tests/tc_tests "SPMD at 1080p*"
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "tc/expr/compile.h"
#include "tc/expr/jit.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"
#include "tc/render/evaluator.h"

using tc::core::Box2i;

#if defined(TC_HAS_JIT)
TEST_CASE("SPMD at 1080p: math-heavy kernels, vector body vs scalar", "[!benchmark][expr][spmd]") {
    const Box2i hd{0, 0, 1920, 1080};
    struct Case {
        const char* name;
        const char* script;
    };
    const Case cases[] = {
        {"fbm(vec3, 5)", "param float k = 1.0; out = vec4(fbm(vec3(float(x), float(y), float(frame)) * 0.01 * k, 5));"},
        {"noise(vec3)", "param float k = 1.0; out = vec4(noise(vec3(float(x), float(y), float(frame)) * 0.01 * k));"},
        {"noise(vec2)", "param float k = 1.0; out = vec4(noise(vec2(float(x), float(y)) * 0.01 * k));"},
        {"random(x, y, frame)", "param float k = 1.0; out = vec4(random(x, y, frame) * k);"},
        {"curl(vec3)", "param float k = 1.0; out.rgb = curl(vec3(float(x), float(y), 0.5) * 0.01 * k); out.a = 1.0;"},
        {"worley(vec2)", "param float k = 1.0; out = vec4(worley(vec2(float(x), float(y)) * 0.02 * k));"},
        {"grade (ACES fit) of a plate", "input s; param float k = 1.0; vec3 c = s(x, y).rgb * k;\n"
                                         "c = c * (2.51 * c + 0.03) / (c * (2.43 * c + 0.59) + 0.14); out.rgb = c;"},
        {"fbm in a branch (circles)", "param float k = 1.0; vec2 p = vec2(float(x), float(y)) * 0.01 * k;\n"
                                      "if (length(fract(p * 0.25) - 0.5) < 0.3) out = vec4(fbm(vec3(p, 0.5), 5)); else out = vec4(0.1);"},
        {"sin/cos pattern", "param float k = 1.0; float a = float(x) * 0.01 * k; float b = float(y) * 0.013;\n"
                            "out = vec4(sin(a) * cos(b) + sin(a * 2.1 + b) * 0.5 + cos(a - b * 3.0) * sin(b * 1.7));"},
        {"pow gamma + exp/log grade", "input s; param float k = 1.0; vec3 c = max(s(x, y).rgb * k, vec3(0.0));\n"
                                      "c = pow(c, vec3(1.0 / 2.2)); c = log(1.0 + exp(c * 3.0)) * 0.3; out.rgb = c;"},
        {"polar warp (atan2, tan)", "param float k = 1.0; vec2 p = vec2(float(x) - 960.0, float(y) - 540.0) * 0.01 * k;\n"
                                    "float a = atan2(p.y, p.x); float r = length(p);\n"
                                    "out = vec4(sin(a * 5.0 + r), cos(r * 3.0), tan(a * 0.3), 1.0);"},
        // The same in double (own double math since 2026-12-10; libm before).
        {"sin/cos pattern (double)", "param float k = 1.0; double a = double(x) * 0.01 * double(k); double b = double(y) * 0.013;\n"
                                     "out = vec4(float(sin(a) * cos(b) + sin(a * 2.1 + b) * 0.5 + cos(a - b * 3.0) * sin(b * 1.7)));"},
        {"pow/exp/log grade (double)", "input s; param float k = 1.0; dvec3 c = max(dvec3(s(x, y).rgb * k), dvec3(0.0));\n"
                                       "c = pow(c, dvec3(1.0 / 2.2)); c = log(1.0 + exp(c * 3.0)) * 0.3; out.rgb = vec3(c);"},
        {"polar warp (double)", "param float k = 1.0; dvec2 p = dvec2(double(x) - 960.0, double(y) - 540.0) * 0.01 * double(k);\n"
                                "double a = atan2(p.y, p.x); double r = length(p);\n"
                                "out = vec4(float(sin(a * 5.0 + r)), float(cos(r * 3.0)), float(tan(a * 0.3)), 1.0);"},
        // Loops whose trip count varies per pixel (lanes leave at different iterations).
        {"mandelbrot (64 iterations)", "param float k = 1.0; vec2 c = vec2(float(x) / 1920.0 * 3.0 - 2.2, float(y) / 1080.0 * 2.0 - 1.0) * k;\n"
                                       "vec2 z = vec2(0.0); int i = 0;\n"
                                       "for (; i < 64; ++i) { if (dot(z, z) > 4.0) break; z = vec2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c; }\n"
                                       "out = vec4(float(i) / 64.0);"},
        {"sphere tracing (noise SDF)", "param float k = 1.0; vec3 ro = vec3(0.0, 0.0, -3.0);\n"
                                       "vec3 rd = normalize(vec3((float(x) - 960.0) / 1080.0, (float(y) - 540.0) / 1080.0, 1.0));\n"
                                       "float t = 0.0; float hit = 0.0;\n"
                                       "for (int i = 0; i < 48; ++i) { vec3 p = ro + rd * t;\n"
                                       "  float d = length(p) - 1.0 + 0.15 * noise(p * 3.0 * k);\n"
                                       "  if (d < 0.001) { hit = 1.0; break; } t += d; if (t > 8.0) break; }\n"
                                       "out = vec4(hit * exp(-t * 0.3));"},
        {"early returns", "param float k = 1.0; vec2 p = vec2(float(x), float(y)) * 0.004 * k;\n"
                          "float n = noise(p * 2.0); if (n < -0.2) return vec4(0.0);\n"
                          "float m = noise(vec3(p, n) * 4.0); if (m > 0.3) return vec4(m);\n"
                          "out = vec4(fbm(vec3(p, m), 4));"},
        // Local arrays.
        {"3x3 median (insertion sort)", "input s; param float k = 1.0; float v[9]; int n = 0;\n"
                                        "for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) { v[n] = s(x + i, y + j).r * k; ++n; }\n"
                                        "for (int i = 1; i < 9; ++i) { float t = v[i]; int j = i - 1;\n"
                                        "  while (j >= 0 && v[j] > t) { v[j + 1] = v[j]; --j; } v[j + 1] = t; }\n"
                                        "out = vec4(v[4]);"},
        {"octave weights table + noise", "param float k = 1.0; float w[6] = {1.0, 0.5, 0.3, 0.2, 0.12, 0.08}; vec2 p = vec2(float(x), float(y)) * 0.01 * k;\n"
                                         "float s = 0.0; for (int i = 0; i < 6; ++i) { s += w[i] * noise(p); p *= 2.03; }\n"
                                         "out = vec4(s);"},
        {"histogram of a neighbourhood", "input s; param float k = 1.0; int h[8];\n"
                                         "for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) h[int(clamp(s(x + i, y + j).r * k, 0.0, 0.999) * 8.0)] += 1;\n"
                                         "int best = 0; for (int i = 1; i < 8; ++i) if (h[i] > h[best]) best = i;\n"
                                         "out = vec4(float(best) / 8.0);"},
    };
    const char* modeEnv = std::getenv("TC_SPMD_BENCH");  // "always": the SPMD column forces the vector body
    const tc::expr::SpmdMode onMode = modeEnv && std::string(modeEnv) == "always" ? tc::expr::SpmdMode::Always : tc::expr::SpmdMode::Auto;
    const char* stepEnv = std::getenv("TC_BENCH_STEP");  // 2 or 4: sampled renders (the fitted viewer) instead of 1:1
    const int step = stepEnv ? std::max(1, std::atoi(stepEnv)) : 1;
    const char* only = std::getenv("TC_BENCH_ONLY");     // run the cases whose name contains this
    double v = 1.0;
    for (int threads : {0, 1}) {
        tc::render::TileCache cache(std::size_t{2} << 30);
        tc::render::Evaluator ev(cache, {threads});
        tc::graph::Graph g;
        auto& src = g.create<tc::nodes::Expression>();
        src.setFormat(hd);
        REQUIRE(src.setSource("out = vec4(float(x) / 1920.0, float(y) / 1080.0, 0.5, 1.0);").empty());
        (void)ev.view(&src, {1}, hd);
        for (const Case& c : cases) {
            if (only && std::string(c.name).find(only) == std::string::npos) continue;
            double ms[2] = {0, 0}, compile[2] = {0, 0};
            tc::nodes::Expression* nodes[2];
            for (int on : {0, 1}) {
                tc::expr::jitSetSpmd(on ? onMode : tc::expr::SpmdMode::Off);
                auto& e = g.create<tc::nodes::Expression>();
                e.setFormat(hd);
                REQUIRE(e.setSource(c.script).empty());
                if (e.inputCount()) REQUIRE(g.connect(e, 0, &src));
                compile[on] = e.program()->jit ? e.program()->jit->compileMs : 0.0;
                nodes[on] = &e;
            }
            tc::expr::jitSetSpmd(tc::expr::SpmdMode::Auto);
            std::vector<double> t[2];
            for (int round = 0; round < 9; ++round)
                for (int on : {0, 1}) {
                    nodes[on]->setParam("k", {v += 1e-7});
                    const auto t0 = std::chrono::steady_clock::now();
                    if (step > 1)
                        (void)ev.sampled(nodes[on], {1}, hd, step);
                    else
                        (void)ev.view(nodes[on], {1}, hd);
                    t[on].push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                }
            for (int on : {0, 1}) {
                std::sort(t[on].begin(), t[on].end());
                ms[on] = t[on][t[on].size() / 2];
            }
            std::printf("%-30s %s: scalar %7.1f ms, SPMD %7.1f ms (%.2fx); compile %.0f -> %.0f ms\n", c.name,
                        threads == 1 ? "1 thread  " : "all threads", ms[0], ms[1], ms[0] / ms[1], compile[0], compile[1]);
        }
    }
}
#endif

#if defined(TC_HAS_JIT)
// Own math and noise in kernels (2026-12-10): compile time of several different kernels calling
// the same functions (each its own script: a constant differs), the first and the median of the rest.
TEST_CASE("Compile time of kernels calling shared functions", "[!benchmark][expr][spmd]") {
    const char* scripts[] = {
        "param float k = 1.0; vec3 c = vec3(float(x), float(y), 0.5) * 0.001 * k * K;\n"
        "c = pow(c, vec3(1.0 / 2.2)); c = log(1.0 + exp(c * 3.0)) * 0.3; out.rgb = c;",
        "param float k = 1.0; dvec3 c = dvec3(double(x), double(y), 0.5) * 0.001 * double(k) * K;\n"
        "c = pow(c, dvec3(1.0 / 2.2)); c = log(1.0 + exp(c * 3.0)) * 0.3; out.rgb = vec3(c);",
        "param float k = 1.0; double a = double(x) * 0.01 * double(k) * K; double b = double(y) * 0.013;\n"
        "out = vec4(float(sin(a) * cos(b) + atan2(a, b) * tan(b * 0.1)));",
        "param float k = 1.0; vec2 p = vec2(float(x), float(y)) * 0.01 * k * K; out = vec4(noise(p) * 0.5 + 0.5);",
        "param float k = 1.0; vec3 p = vec3(float(x), float(y), float(frame)) * 0.01 * k * K; out = vec4(fbm(p, 5) * 0.5 + 0.5);",
        "param float k = 1.0; vec3 p = vec3(float(x), float(y), float(frame)) * 0.01 * k * K;\n"
        "out.rgb = vec3(noise(p, 1) + noise(p * 2.0, 2), noise(p, 3) - noise(p * 3.0, 4), noise(p, 5) * noise(p * 0.5, 6));",
    };
    const char* names[] = {"float pow/exp/log", "double pow/exp/log", "double sin cos tan atan2", "noise(vec2)", "fbm(vec3, 5)", "six noise(vec3)"};
    for (int s = 0; s < 6; ++s) {
        std::vector<double> ms;
        for (int i = 0; i < 6; ++i) {
            std::string src = scripts[s];
            src.replace(src.find(" K"), 2, " " + std::to_string(1.0 + 0.001 * (i + 1000 * s)));
            const auto r = tc::expr::compile(src, {});
            REQUIRE(r.ok());
            REQUIRE(r.program->jit);
            ms.push_back(r.program->jit->compileMs);
        }
        std::vector<double> rest(ms.begin() + 1, ms.end());
        std::sort(rest.begin(), rest.end());
        std::printf("%-26s compile: first %5.1f ms, then %5.1f ms (median of %zu)\n", names[s], ms[0], rest[rest.size() / 2], rest.size());
    }
}
#endif
