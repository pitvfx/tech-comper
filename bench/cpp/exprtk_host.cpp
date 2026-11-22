// Host fuer die ExprTk-Expression (interpretierter AST, C++).
// Jeder Thread kompiliert seine eigene Instanz der Nutzer-Expression.
// Aufruf: exprtk_host <data_dir> <frame> <offset> <expr_file> <repeats> <out.f32>
#include <omp.h>
#include <fstream>
#include <sstream>
#include "common.hpp"
#include "exprtk.hpp"

using T = double;

struct PixFn : exprtk::ifunction<T> {
    const Seq* S;
    explicit PixFn(const Seq* s) : exprtk::ifunction<T>(4), S(s) { exprtk::disable_has_side_effects(*this); }
    T operator()(const T& f, const T& c, const T& x, const T& y) override {
        return S->pix(int(f), int(c), int(x), int(y));
    }
};
struct CamFn : exprtk::ifunction<T> {
    const Seq* S;
    explicit CamFn(const Seq* s) : exprtk::ifunction<T>(2), S(s) { exprtk::disable_has_side_effects(*this); }
    T operator()(const T& f, const T& k) override { return S->cam(int(f), int(k)); }
};

struct Instance {
    T x = 0, y = 0, r = 0, g = 0, b = 0, a = 0;
    PixFn pix; CamFn cam;
    exprtk::symbol_table<T> st;
    exprtk::expression<T> ex;
    Instance(const Seq& S, int frame, int offset, const std::string& src) : pix(&S), cam(&S) {
        st.add_variable("x", x); st.add_variable("y", y);
        st.add_variable("r", r); st.add_variable("g", g);
        st.add_variable("b", b); st.add_variable("a", a);
        // Pro Frame konstante Werte -> ExprTk darf sie zur Compile-Zeit falten
        st.add_constant("width", S.W); st.add_constant("height", S.H);
        st.add_constant("frame", frame); st.add_constant("offset", offset);
        st.add_function("pix", pix); st.add_function("cam", cam);
        st.add_constants();
        ex.register_symbol_table(st);
        exprtk::parser<T> p;
        if (!p.compile(src, ex)) {
            std::fprintf(stderr, "ExprTk-Fehler: %s\n", p.error().c_str());
            for (std::size_t i = 0; i < p.error_count(); ++i) {
                auto e = p.get_error(i);
                std::fprintf(stderr, "  pos %d: %s\n", int(e.token.position), e.diagnostic.c_str());
            }
            std::exit(2);
        }
    }
};

int main(int argc, char** argv) {
    if (argc < 7) { std::fprintf(stderr, "usage: exprtk_host dir frame offset expr reps out\n"); return 1; }
    Seq S = load_seq(argv[1]);
    int frame = std::atoi(argv[2]), offset = std::atoi(argv[3]);
    require_range(S, frame, offset);
    std::ifstream in(argv[4]); std::stringstream ss; ss << in.rdbuf();
    std::string src = ss.str();
    int reps = std::atoi(argv[5]);
    const int W = S.W, H = S.H;
    std::vector<float> out(size_t(W) * H * 4);

    int nt = omp_get_max_threads();
    std::vector<Instance*> inst(nt);
    double t0 = now_ms();
    inst[0] = new Instance(S, frame, offset, src);
    double compile_ms = now_ms() - t0;
    for (int i = 1; i < nt; ++i) inst[i] = new Instance(S, frame, offset, src);

    double best = 1e30;
    for (int rep = 0; rep < reps; ++rep) {
        double t1 = now_ms();
#pragma omp parallel for schedule(dynamic, 4)
        for (int yy = 0; yy < H; ++yy) {
            Instance& I = *inst[omp_get_thread_num()];
            I.y = yy;
            for (int xx = 0; xx < W; ++xx) {
                I.x = xx;
                I.ex.value();
                float* o = &out[(size_t(yy) * W + xx) * 4];
                o[0] = float(I.r); o[1] = float(I.g); o[2] = float(I.b); o[3] = float(I.a);
            }
        }
        best = std::min(best, now_ms() - t1);
    }
    write_out(argv[6], out);
    std::printf("{\"engine\":\"cpp_exprtk\",\"threads\":%d,\"compile_ms\":%.2f,\"run_ms\":%.2f}\n", nt, compile_ms, best);
}
