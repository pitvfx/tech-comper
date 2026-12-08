// SPMD kernels (2026-12-08): the vector body against the scalar one, A/B in one run.
//   ./build/release-native/tests/tc_tests "SPMD at 1080p*"
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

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
    };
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
            double ms[2] = {0, 0}, compile[2] = {0, 0};
            tc::nodes::Expression* nodes[2];
            for (int on : {0, 1}) {
                tc::expr::jitSetSpmd(on ? tc::expr::SpmdMode::Auto : tc::expr::SpmdMode::Off);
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
