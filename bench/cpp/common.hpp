// Gemeinsame Daten fuer alle C++-Hosts: Rohwerte aus prep.py laden, Ergebnis schreiben.
#pragma once
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

struct Seq {
    int W = 0, H = 0, first = 0, last = 0;
    std::vector<float> px;    // [F][H][W][4]  R G B depth
    std::vector<double> cams; // [F][18]: 9 Rohwerte + Rotationsmatrix Kamera->Welt (row-major)
    int F() const { return last - first + 1; }

    inline double pix(int f, int c, int ix, int iy) const {
        ix = ix < 0 ? 0 : (ix > W - 1 ? W - 1 : ix);
        iy = iy < 0 ? 0 : (iy > H - 1 ? H - 1 : iy);
        return px[((size_t(f - first) * H + iy) * W + ix) * 4 + c];
    }
    inline double cam(int f, int k) const { return cams[size_t(f - first) * 18 + k]; }
};

inline Seq load_seq(const std::string& dir) {
    Seq s;
    FILE* m = std::fopen((dir + "/meta.txt").c_str(), "r");
    if (!m || std::fscanf(m, "%d %d %d %d", &s.W, &s.H, &s.first, &s.last) != 4) { std::perror("meta"); std::exit(1); }
    std::fclose(m);
    s.px.resize(size_t(s.F()) * s.H * s.W * 4);
    s.cams.resize(size_t(s.F()) * 9);
    FILE* a = std::fopen((dir + "/seq.f32").c_str(), "rb");
    FILE* b = std::fopen((dir + "/cams.f64").c_str(), "rb");
    if (!a || !b || std::fread(s.px.data(), 4, s.px.size(), a) != s.px.size() ||
        std::fread(s.cams.data(), 8, s.cams.size(), b) != s.cams.size()) { std::perror("data"); std::exit(1); }
    std::fclose(a); std::fclose(b);
    // Abgeleitete Werte: R = Ry*Rz*Rx (xzy) pro Frame -> cam(f, 9..17)
    std::vector<double> ext(size_t(s.F()) * 18);
    for (int i = 0; i < s.F(); ++i) {
        const double* c = &s.cams[size_t(i) * 9];
        double* e = &ext[size_t(i) * 18];
        for (int k = 0; k < 9; ++k) e[k] = c[k];
        const double d2r = M_PI / 180.0;
        double cx = std::cos(c[6]*d2r), sx = std::sin(c[6]*d2r), cy = std::cos(c[7]*d2r), sy = std::sin(c[7]*d2r);
        double cz = std::cos(c[8]*d2r), sz = std::sin(c[8]*d2r);
        double M[9] = {cy*cz, -cy*sz*cx + sy*sx, cy*sz*sx + sy*cx,
                       sz,     cz*cx,             -cz*sx,
                       -sy*cz, sy*sz*cx + cy*sx,  -sy*sz*sx + cy*cx};
        for (int k = 0; k < 9; ++k) e[9 + k] = M[k];
    }
    s.cams.swap(ext);
    return s;
}

// pix()/cam() pruefen f nicht (Tempo). Deshalb vorab: [frame-offset, frame+offset] muss in den Daten liegen.
inline void require_range(const Seq& s, int frame, int offset) {
    if (offset < 1 || frame - offset < s.first || frame + offset > s.last) {
        std::fprintf(stderr, "Frames %d..%d liegen nicht in den Daten (%d..%d). "
                     "Daten mit gen/generate.py neu erzeugen.\n", frame - offset, frame + offset, s.first, s.last);
        std::exit(3);
    }
}

inline void write_out(const std::string& path, const std::vector<float>& out) {
    FILE* o = std::fopen(path.c_str(), "wb");
    std::fwrite(out.data(), 4, out.size(), o);
    std::fclose(o);
}

inline double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
