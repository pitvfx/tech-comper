#include "tc/expr/matrix.h"

namespace tc::expr {

namespace {

template <class T>
void inverse3(T* m) {
    const T c00 = m[4] * m[8] - m[5] * m[7];
    const T c01 = m[5] * m[6] - m[3] * m[8];
    const T c02 = m[3] * m[7] - m[4] * m[6];
    const T det = m[0] * c00 + m[1] * c01 + m[2] * c02;
    const T inv = T(1) / det;
    T r[9];
    r[0] = c00 * inv;
    r[1] = (m[2] * m[7] - m[1] * m[8]) * inv;
    r[2] = (m[1] * m[5] - m[2] * m[4]) * inv;
    r[3] = c01 * inv;
    r[4] = (m[0] * m[8] - m[2] * m[6]) * inv;
    r[5] = (m[2] * m[3] - m[0] * m[5]) * inv;
    r[6] = c02 * inv;
    r[7] = (m[1] * m[6] - m[0] * m[7]) * inv;
    r[8] = (m[0] * m[4] - m[1] * m[3]) * inv;
    for (int i = 0; i < 9; ++i) m[i] = r[i];
}

// 2x2 sub-determinants of the top two rows (s) and the bottom two (c).
template <class T>
void inverse4(T* m) {
    const T s0 = m[0] * m[5] - m[4] * m[1];
    const T s1 = m[0] * m[6] - m[4] * m[2];
    const T s2 = m[0] * m[7] - m[4] * m[3];
    const T s3 = m[1] * m[6] - m[5] * m[2];
    const T s4 = m[1] * m[7] - m[5] * m[3];
    const T s5 = m[2] * m[7] - m[6] * m[3];
    const T c5 = m[10] * m[15] - m[14] * m[11];
    const T c4 = m[9] * m[15] - m[13] * m[11];
    const T c3 = m[9] * m[14] - m[13] * m[10];
    const T c2 = m[8] * m[15] - m[12] * m[11];
    const T c1 = m[8] * m[14] - m[12] * m[10];
    const T c0 = m[8] * m[13] - m[12] * m[9];
    const T det = s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0;
    const T inv = T(1) / det;
    T r[16];
    r[0] = (m[5] * c5 - m[6] * c4 + m[7] * c3) * inv;
    r[1] = (-m[1] * c5 + m[2] * c4 - m[3] * c3) * inv;
    r[2] = (m[13] * s5 - m[14] * s4 + m[15] * s3) * inv;
    r[3] = (-m[9] * s5 + m[10] * s4 - m[11] * s3) * inv;
    r[4] = (-m[4] * c5 + m[6] * c2 - m[7] * c1) * inv;
    r[5] = (m[0] * c5 - m[2] * c2 + m[3] * c1) * inv;
    r[6] = (-m[12] * s5 + m[14] * s2 - m[15] * s1) * inv;
    r[7] = (m[8] * s5 - m[10] * s2 + m[11] * s1) * inv;
    r[8] = (m[4] * c4 - m[5] * c2 + m[7] * c0) * inv;
    r[9] = (-m[0] * c4 + m[1] * c2 - m[3] * c0) * inv;
    r[10] = (m[12] * s4 - m[13] * s2 + m[15] * s0) * inv;
    r[11] = (-m[8] * s4 + m[9] * s2 - m[11] * s0) * inv;
    r[12] = (-m[4] * c3 + m[5] * c1 - m[6] * c0) * inv;
    r[13] = (m[0] * c3 - m[1] * c1 + m[2] * c0) * inv;
    r[14] = (-m[12] * s3 + m[13] * s1 - m[14] * s0) * inv;
    r[15] = (m[8] * s3 - m[9] * s1 + m[10] * s0) * inv;
    for (int i = 0; i < 16; ++i) m[i] = r[i];
}

}  // namespace

void inverseF(float* m, std::int32_t n) {
    if (n == 4) inverse4(m);
    else inverse3(m);
}

void inverseD(double* m, std::int32_t n) {
    if (n == 4) inverse4(m);
    else inverse3(m);
}

}  // namespace tc::expr
