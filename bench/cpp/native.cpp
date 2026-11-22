// Referenz: derselbe Algorithmus als handgeschriebenes C++ (keine Expression).
//   literal : 1:1 wie die Nutzer-Expression (sin/cos pro Pixel und Frame)
//   hoisted : Rotationen pro Frame einmal vorberechnet (was ein "schlauer" Compiler/Host leisten koennte)
// Aufruf: native <data_dir> <frame> <offset> <mode> <repeats> <out.f32>
#include <omp.h>
#include "common.hpp"

static inline double deg2rad(double v) { return v * M_PI / 180.0; }

template <bool HOIST>
static void run(const Seq& S, int frame, int offset, std::vector<float>& out) {
    const int W = S.W, H = S.H;
    // Fuer "hoisted": Rotationsmatrix (Kamera->Welt) pro Frame, Zeilen-major
    std::vector<double> R(size_t(S.F()) * 9);
    for (int f = S.first; f <= S.last; ++f) {
        double cx = cos(deg2rad(S.cam(f, 6))), sx = sin(deg2rad(S.cam(f, 6)));
        double cy = cos(deg2rad(S.cam(f, 7))), sy = sin(deg2rad(S.cam(f, 7)));
        double cz = cos(deg2rad(S.cam(f, 8))), sz = sin(deg2rad(S.cam(f, 8)));
        // Ry*Rz*Rx
        double Rx[9] = {1, 0, 0, 0, cx, -sx, 0, sx, cx};
        double Rz[9] = {cz, -sz, 0, sz, cz, 0, 0, 0, 1};
        double Ry[9] = {cy, 0, sy, 0, 1, 0, -sy, 0, cy};
        double T[9], M[9];
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
            T[i*3+j] = 0; for (int k = 0; k < 3; ++k) T[i*3+j] += Rz[i*3+k] * Rx[k*3+j]; }
        for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
            M[i*3+j] = 0; for (int k = 0; k < 3; ++k) M[i*3+j] += Ry[i*3+k] * T[k*3+j]; }
        for (int i = 0; i < 9; ++i) R[size_t(f - S.first) * 9 + i] = M[i];
    }

#pragma omp parallel for schedule(dynamic, 4)
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float* o = &out[(size_t(y) * W + x) * 4];
            o[0] = o[1] = o[2] = o[3] = 0.f;
            double d = S.pix(frame, 3, x, y);
            if (!(d > 0 && d < 1e30)) continue;
            double fc = S.cam(frame, 0);
            double vx = ((x + 0.5) / W - 0.5) * S.cam(frame, 1) / fc * d;
            double vy = (0.5 - (y + 0.5) / H) * S.cam(frame, 2) / fc * d;
            double vz = -d, wx, wy, wz;
            if (HOIST) {
                const double* M = &R[size_t(frame - S.first) * 9];
                wx = M[0]*vx + M[1]*vy + M[2]*vz + S.cam(frame, 3);
                wy = M[3]*vx + M[4]*vy + M[5]*vz + S.cam(frame, 4);
                wz = M[6]*vx + M[7]*vy + M[8]*vz + S.cam(frame, 5);
            } else {
                double c, s, t;
                c = cos(deg2rad(S.cam(frame, 6))); s = sin(deg2rad(S.cam(frame, 6)));
                t = c*vy - s*vz; vz = s*vy + c*vz; vy = t;
                c = cos(deg2rad(S.cam(frame, 8))); s = sin(deg2rad(S.cam(frame, 8)));
                t = c*vx - s*vy; vy = s*vx + c*vy; vx = t;
                c = cos(deg2rad(S.cam(frame, 7))); s = sin(deg2rad(S.cam(frame, 7)));
                t = c*vx + s*vz; vz = -s*vx + c*vz; vx = t;
                wx = vx + S.cam(frame, 3); wy = vy + S.cam(frame, 4); wz = vz + S.cam(frame, 5);
            }
            double sr = 0, sg = 0, sb = 0; int n = 0;
            for (int f = frame - offset; f <= frame + offset; ++f) {
                if (f == frame) continue;
                double qx = wx - S.cam(f, 3), qy = wy - S.cam(f, 4), qz = wz - S.cam(f, 5);
                if (HOIST) {
                    const double* M = &R[size_t(f - S.first) * 9];  // R^T * q
                    double ax = M[0]*qx + M[3]*qy + M[6]*qz;
                    double ay = M[1]*qx + M[4]*qy + M[7]*qz;
                    double az = M[2]*qx + M[5]*qy + M[8]*qz;
                    qx = ax; qy = ay; qz = az;
                } else {
                    double c, s, t;
                    c = cos(deg2rad(S.cam(f, 7))); s = sin(deg2rad(S.cam(f, 7)));
                    t = c*qx - s*qz; qz = s*qx + c*qz; qx = t;
                    c = cos(deg2rad(S.cam(f, 8))); s = sin(deg2rad(S.cam(f, 8)));
                    t = c*qx + s*qy; qy = -s*qx + c*qy; qx = t;
                    c = cos(deg2rad(S.cam(f, 6))); s = sin(deg2rad(S.cam(f, 6)));
                    t = c*qy + s*qz; qz = -s*qy + c*qz; qy = t;
                }
                if (qz >= 0) continue;
                double z = -qz, ff = S.cam(f, 0);
                double px = ((qx * ff / z) / S.cam(f, 1) + 0.5) * W - 0.5;
                double py = (0.5 - (qy * ff / z) / S.cam(f, 2)) * H - 0.5;
                if (px < 0 || py < 0 || px > W - 1 || py > H - 1) continue;
                double dn = S.pix(f, 3, int(std::floor(px + 0.5)), int(std::floor(py + 0.5)));
                if (std::fabs(dn - z) > 0.01 * z) continue;
                int x0 = int(std::floor(px)), y0 = int(std::floor(py));
                int x1 = std::min(x0 + 1, W - 1), y1 = std::min(y0 + 1, H - 1);
                double fx = px - x0, fy = py - y0;
                double w00 = (1-fx)*(1-fy), w10 = fx*(1-fy), w01 = (1-fx)*fy, w11 = fx*fy;
                sr += w00*S.pix(f,0,x0,y0) + w10*S.pix(f,0,x1,y0) + w01*S.pix(f,0,x0,y1) + w11*S.pix(f,0,x1,y1);
                sg += w00*S.pix(f,1,x0,y0) + w10*S.pix(f,1,x1,y0) + w01*S.pix(f,1,x0,y1) + w11*S.pix(f,1,x1,y1);
                sb += w00*S.pix(f,2,x0,y0) + w10*S.pix(f,2,x1,y0) + w01*S.pix(f,2,x0,y1) + w11*S.pix(f,2,x1,y1);
                ++n;
            }
            if (n > 0) { o[0] = float(sr / n); o[1] = float(sg / n); o[2] = float(sb / n); }
            o[3] = float(double(n) / (2 * offset));
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 7) { std::fprintf(stderr, "usage: native dir frame offset literal|hoisted repeats out\n"); return 1; }
    Seq S = load_seq(argv[1]);
    int frame = std::atoi(argv[2]), offset = std::atoi(argv[3]);
    require_range(S, frame, offset);
    bool hoist = std::string(argv[4]) == "hoisted";
    int reps = std::atoi(argv[5]);
    std::vector<float> out(size_t(S.W) * S.H * 4);
    double best = 1e30;
    for (int i = 0; i < reps; ++i) {
        double t0 = now_ms();
        if (hoist) run<true>(S, frame, offset, out); else run<false>(S, frame, offset, out);
        best = std::min(best, now_ms() - t0);
    }
    write_out(argv[6], out);
    std::printf("{\"engine\":\"cpp_native_%s\",\"threads\":%d,\"compile_ms\":0,\"run_ms\":%.2f}\n",
                argv[4], omp_get_max_threads(), best);
}
