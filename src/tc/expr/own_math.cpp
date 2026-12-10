#include "tc/expr/own_math.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

// The JIT emits these exact operations (Codegen::ownMath in jit.cpp): change both together. Compiled
// with -ffp-contract=off (tc_expr), so a * b + c stays two roundings.
namespace tc::expr {
using namespace own;

namespace {
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr float kNaNf = std::numeric_limits<float>::quiet_NaN();

// d = n * pi/2 + r, |r| <= ~pi/4 (exact enough for |d| < 2^20 pi/2); q = n mod 4.
struct Reduced {
    double r, q;
};
Reduced reduce(double d) {
    const double n = std::floor(d * kInvPio2 + 0.5);
    const double r = ((d - n * kPio2_1) - n * kPio2_2) - n * kPio2_3;
    const double q = n - 4.0 * std::floor(n * 0.25);
    return {r, q};
}
double sinPoly(double r) {
    const double z = r * r;
    const double v = z * r;
    const double p = kS[1] + z * (kS[2] + z * (kS[3] + z * (kS[4] + z * kS[5])));
    return r + v * (kS[0] + z * p);
}
double cosPoly(double r) {
    const double z = r * r;
    const double p = z * (kC[0] + z * (kC[1] + z * (kC[2] + z * (kC[3] + z * (kC[4] + z * kC[5])))));
    return (1.0 - 0.5 * z) + z * p;
}
double clampUnit(double v) {  // past ~2^20 pi/2 the reduction loses r: keep sin and cos in [-1, 1]
    v = v < -1.0 ? -1.0 : v;
    return 1.0 < v ? 1.0 : v;
}
// The quadrant's polynomial (sin: s, c, -s, -c; cos: c, -s, -c, s).
double sinQ(const Reduced& rq) {
    const bool odd = rq.q == 1.0 || rq.q == 3.0;
    const double p = odd ? cosPoly(rq.r) : sinPoly(rq.r);
    return rq.q >= 2.0 ? -p : p;
}
double cosQ(const Reduced& rq) {
    const bool odd = rq.q == 1.0 || rq.q == 3.0;
    const double p = odd ? sinPoly(rq.r) : cosPoly(rq.r);
    return rq.q == 1.0 || rq.q == 2.0 ? -p : p;
}
}  // namespace

namespace own {
double exp2Core(double t) {
    t = t == t ? t : 0.0;
    t = t < kExp2Lo ? kExp2Lo : t;
    t = kExp2Hi < t ? kExp2Hi : t;
    const double kd = std::floor(t * 32.0 + 0.5);
    const double r = t - kd * 0.03125;
    const std::int64_t ki = static_cast<std::int64_t>(kd);
    const std::int64_t j = ki & 31;
    const std::int64_t e = ki >> 5;
    const double s = std::bit_cast<double>(std::bit_cast<std::uint64_t>(kExp2T[j]) + (static_cast<std::uint64_t>(e) << 52));
    const double p = r * (kExp2C[0] + r * (kExp2C[1] + r * (kExp2C[2] + r * kExp2C[3])));
    return s + s * p;
}

double logCore(double d) {
    if (d == 0.0) return -kInf;
    if (d == kInf) return kInf;
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(d);
    double k = static_cast<double>(static_cast<std::int64_t>(bits >> 52) - 1023);
    double m = std::bit_cast<double>((bits & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull);
    if (m >= 1.5) {
        m = m * 0.5;
        k = k + 1.0;
    }
    const std::int64_t i = static_cast<std::int64_t>(std::floor((m - 0.75) * 128.0 + 0.5));
    const double r = m * kLogInvC[i] - 1.0;
    const double p = r + (r * r) * (-0.5 + r * (kThird + r * (-0.25 + r * 0.2)));
    return (k * kLn2 + kLogC[i]) + p;
}

double atanD(double t) {
    double num = t, den = 1.0;
    int id = -1;
    if (t < 0.4375) {
    } else if (t < 0.6875) {
        id = 0;
        num = 2.0 * t - 1.0;
        den = 2.0 + t;
    } else if (t < 1.1875) {
        id = 1;
        num = t - 1.0;
        den = t + 1.0;
    } else if (t < 2.4375) {
        id = 2;
        num = t - 1.5;
        den = 1.0 + 1.5 * t;
    } else {
        id = 3;
        num = -1.0;
        den = t;
    }
    const double u = num / den;
    const double z = u * u;
    const double w = z * z;
    const double s1 = z * (kAT[0] + w * (kAT[2] + w * (kAT[4] + w * (kAT[6] + w * (kAT[8] + w * kAT[10])))));
    const double s2 = w * (kAT[1] + w * (kAT[3] + w * (kAT[5] + w * (kAT[7] + w * kAT[9]))));
    const double us = u * (s1 + s2);
    if (id < 0) return u - us;
    return kAtanHi[id] - ((us - kAtanLo[id]) - u);
}
}  // namespace own

float ownSinF(float x) {
    if (x != x) return x;
    const double d = x;
    if (d == kInf || d == -kInf) return kNaNf;
    if (d == 0.0) return x;  // keeps -0
    return static_cast<float>(clampUnit(sinQ(reduce(d))));
}

float ownCosF(float x) {
    if (x != x) return x;
    const double d = x;
    if (d == kInf || d == -kInf) return kNaNf;
    return static_cast<float>(clampUnit(cosQ(reduce(d))));
}

float ownTanF(float x) {
    if (x != x) return x;
    const double d = x;
    if (d == kInf || d == -kInf) return kNaNf;
    if (d == 0.0) return x;
    const Reduced rq = reduce(d);
    return static_cast<float>(sinQ(rq) / cosQ(rq));
}

float ownExpF(float x) {
    if (x != x) return x;
    return static_cast<float>(exp2Core(static_cast<double>(x) * kInvLn2d));
}

float ownLogF(float x) {
    if (x != x) return x;
    if (x < 0.0f) return kNaNf;
    return static_cast<float>(logCore(static_cast<double>(x)));
}

float ownPowF(float x, float y) {
    const double xd = x, yd = y;
    if (yd == 0.0) return 1.0f;
    if (xd == 1.0) return 1.0f;
    if (x != x) return x;
    if (y != y) return y;
    const double ax = std::fabs(xd);
    const bool yInt = std::floor(yd) == yd;
    const double h = yd * 0.5;
    const bool yOdd = yInt && std::floor(h) != h;
    if (ax == 1.0 && (yd == kInf || yd == -kInf)) return 1.0f;
    if (xd < 0.0 && xd != -kInf && !yInt) return kNaNf;
    const double t = (yd * logCore(ax)) * kInvLn2d;
    double r = exp2Core(t);
    if (std::signbit(xd) && yOdd) r = -r;
    return static_cast<float>(r);
}

float ownAtan2F(float y, float x) {
    if (x != x) return x;
    if (y != y) return y;
    const double yd = y, xd = x;
    const double ay = std::fabs(yd), ax = std::fabs(xd);
    double a = atanD(ay / ax);
    if (ay == 0.0) a = 0.0;
    if (ay == kInf && ax == kInf) a = kPio4;
    if (std::signbit(xd)) a = kPi - a;
    if (std::signbit(yd)) a = -a;
    return static_cast<float>(a);
}


// ---- doubles (2026-12-10) ----
namespace {
DD twoSum(double a, double b) {
    const double s = a + b;
    const double bb = s - a;
    return {s, (a - (s - bb)) + (b - bb)};
}
DD fastTwoSum(double a, double b) {  // |a| >= |b|
    const double s = a + b;
    return {s, b - (s - a)};
}
double pow2i(std::int64_t n) { return std::bit_cast<double>(static_cast<std::uint64_t>(n + 1023) << 52); }  // n in [-1022, 1023]

// d = n pi/2 + (y0 + y1); q = n mod 4.
struct ReducedD {
    double y0, y1, q;
};
ReducedD reduceD(double d) {
    const double n = std::floor(d * kInvPio2 + 0.5);
    const double a = d - n * kDPio2_1;
    const DD s1 = twoSum(a, -(n * kDPio2_2));
    const DD s2 = twoSum(s1.hi, -(n * kDPio2_3));
    const double lo = (s1.lo + s2.lo) - n * kDPio2_3t;
    const DD y = twoSum(s2.hi, lo);
    // Past ~2^60 the parts' products lose r entirely (and the kernels would overflow): 0.
    const bool lost = !(std::fabs(y.hi) <= 1.0);
    return {lost ? 0.0 : y.hi, lost ? 0.0 : y.lo, n - 4.0 * std::floor(n * 0.25)};
}
// fdlibm's __kernel_sin / __kernel_cos (the FreeBSD form of the latter) on y0 + y1, as hi + lo
// (hi is the kernel's own rounded result; tan divides the pairs).
DD sinKD(double x, double y) {
    const double z = x * x;
    const double v = z * x;
    const double r = kS[1] + z * (kS[2] + z * (kS[3] + z * (kS[4] + z * kS[5])));
    return fastTwoSum(x, -((z * (0.5 * y - v * r) - y) - v * kS[0]));
}
DD cosKD(double x, double y) {
    const double z = x * x;
    const double r = z * (kC[0] + z * (kC[1] + z * (kC[2] + z * (kC[3] + z * (kC[4] + z * kC[5])))));
    const double hz = 0.5 * z;
    const double w = 1.0 - hz;
    return fastTwoSum(w, ((1.0 - w) - hz) + (z * r - x * y));
}
// atanD's steps for t + tl, kept as hi + lo: the interval's hi plus the rest, and tl's slope.
DD atanDD(double t, double tl) {
    double num = t, den = 1.0, hi = 0.0, lo = 0.0;
    if (t < 0.4375) {
    } else if (t < 0.6875) {
        num = 2.0 * t - 1.0, den = 2.0 + t, hi = kAtanHi[0], lo = kAtanLo[0];
    } else if (t < 1.1875) {
        num = t - 1.0, den = t + 1.0, hi = kAtanHi[1], lo = kAtanLo[1];
    } else if (t < 2.4375) {
        num = t - 1.5, den = 1.0 + 1.5 * t, hi = kAtanHi[2], lo = kAtanLo[2];
    } else {
        num = -1.0, den = t, hi = kAtanHi[3], lo = kAtanLo[3];
    }
    const double u = num / den;
    const double z = u * u;
    const double w = z * z;
    const double s1 = z * (kAT[0] + w * (kAT[2] + w * (kAT[4] + w * (kAT[6] + w * (kAT[8] + w * kAT[10])))));
    const double s2 = w * (kAT[1] + w * (kAT[3] + w * (kAT[5] + w * (kAT[7] + w * kAT[9]))));
    const double us = u * (s1 + s2);
    const double c = (std::fabs(tl) < kInf ? tl : 0.0) / (1.0 + t * t);  // no correction when it isn't finite (x or y infinite or 0)
    const DD a = twoSum(hi, u);
    return fastTwoSum(a.hi, ((a.lo + lo) - us) + c);
}
}  // namespace

namespace own {
DD logDD(double d) {
    const bool sub = d < 0x1p-1022;
    const double d2 = sub ? d * 0x1p54 : d;
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(d2);
    double k = static_cast<double>(static_cast<std::int64_t>(bits >> 52) - 1023) + (sub ? -54.0 : 0.0);
    double m = std::bit_cast<double>((bits & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull);
    if (m >= 1.5) {
        m = m * 0.5;
        k = k + 1.0;
    }
    const std::int64_t i = static_cast<std::int64_t>(std::floor((m - 0.75) * 128.0 + 0.5));
    const double ic = kDLogInvC[i];
    const double p = m * ic;
    const double e = std::fma(m, ic, -p);  // m * ic - 1 = (p - 1) + e exactly
    const DD r = twoSum(p - 1.0, e);
    const double rh = r.hi, rl = r.lo;
    const double r2h = rh * rh;
    const double r2l = std::fma(rh, rh, -r2h) + (2.0 * rh) * rl;
    const double poly = kThird - rh * (0.25 - rh * (0.2 - rh * ((1.0 / 6.0) - rh * ((1.0 / 7.0) - rh * (0.125 - rh * ((1.0 / 9.0) - rh * 0.1))))));
    const double q = (rh * r2h) * poly;
    const DD s1 = twoSum(k * kDLn2Hi, kDLogCH[i]);
    const DD s2 = twoSum(s1.hi, rh);
    const DD s3 = twoSum(s2.hi, -0.5 * r2h);
    const double lo = ((((k * kDLn2Lo + kDLogCL[i]) + rl) - 0.5 * r2l) + q) + ((s1.lo + s2.lo) + s3.lo);
    return fastTwoSum(s3.hi, lo);
}

double expDD(double hi, double lo) {
    hi = hi == hi ? hi : 0.0;  // (callers never pass NaN; the JIT computes every path)
    double t = hi < kDExpLo ? kDExpLo : hi;
    t = kDExpHi < t ? kDExpHi : t;
    const double l = t == hi ? lo : 0.0;
    const double kd = std::floor(t * kDInvLn2_32 + 0.5);
    const double rh = t - kd * kDLn2_32Hi;  // exact
    const double rl = l - kd * kDLn2_32Lo;
    const std::int64_t k = static_cast<std::int64_t>(kd);
    const std::int64_t j = k & 31;
    const std::int64_t e = k >> 5;
    const DD r = twoSum(rh, rl);  // rl is up to ~2^-32: renormalised, so the cross terms vanish
    const double poly = 0.5 + r.hi * ((1.0 / 6.0) + r.hi * ((1.0 / 24.0) + r.hi * ((1.0 / 120.0) + r.hi * ((1.0 / 720.0) + r.hi * (1.0 / 5040.0)))));
    const double p = r.hi + (r.lo + (r.hi * r.hi) * poly);
    const double v = kDExpTH[j] + (kDExpTL[j] + kDExpTH[j] * p);
    const std::int64_t e1 = e >> 1;
    return (v * pow2i(e1)) * pow2i(e - e1);
}
}  // namespace own

double ownSinD(double x) {
    if (x != x) return x;
    if (x == kInf || x == -kInf) return std::numeric_limits<double>::quiet_NaN();
    if (x == 0.0) return x;
    const ReducedD r = reduceD(x);
    const bool odd = r.q == 1.0 || r.q == 3.0;
    const double p = odd ? cosKD(r.y0, r.y1).hi : sinKD(r.y0, r.y1).hi;
    return clampUnit(r.q >= 2.0 ? -p : p);
}

double ownCosD(double x) {
    if (x != x) return x;
    if (x == kInf || x == -kInf) return std::numeric_limits<double>::quiet_NaN();
    const ReducedD r = reduceD(x);
    const bool odd = r.q == 1.0 || r.q == 3.0;
    const double p = odd ? sinKD(r.y0, r.y1).hi : cosKD(r.y0, r.y1).hi;
    return clampUnit(r.q == 1.0 || r.q == 2.0 ? -p : p);
}

double ownTanD(double x) {
    if (x != x) return x;
    if (x == kInf || x == -kInf) return std::numeric_limits<double>::quiet_NaN();
    if (x == 0.0) return x;
    const ReducedD r = reduceD(x);
    const bool odd = r.q == 1.0 || r.q == 3.0;
    const DD s = sinKD(r.y0, r.y1), c = cosKD(r.y0, r.y1);
    // tan = num / den, both hi + lo: t, then the remainder (num - t den) / den (fma: t * dh exact).
    // Quadrants 2 and 3 negate both: the same quotient.
    const double nh = odd ? c.hi : s.hi, nl = odd ? c.lo : s.lo;
    const double dh = odd ? -s.hi : c.hi, dl = odd ? -s.lo : c.lo;
    const double t = nh / dh;
    const double rem = (std::fma(-t, dh, nh) + nl) - t * dl;
    return t + rem / dh;
}

double ownExpD(double x) {
    if (x != x) return x;
    return expDD(x, 0.0);
}

double ownLogD(double x) {
    if (x != x) return x;
    if (x < 0.0) return std::numeric_limits<double>::quiet_NaN();
    if (x == 0.0) return -kInf;
    if (x == kInf) return kInf;
    return logDD(x).hi;
}

double ownPowD(double x, double y) {
    if (y == 0.0) return 1.0;
    if (x == 1.0) return 1.0;
    if (x != x) return x;
    if (y != y) return y;
    const double ax = std::fabs(x);
    const bool yInt = std::floor(y) == y;
    const double h = y * 0.5;
    const bool yOdd = yInt && std::floor(h) != h;
    if (ax == 1.0 && (y == kInf || y == -kInf)) return 1.0;
    if (x < 0.0 && x != -kInf && !yInt) return std::numeric_limits<double>::quiet_NaN();
    const DD l = ax == 0.0 ? DD{-kInf, 0.0} : ax == kInf ? DD{kInf, 0.0} : logDD(ax);
    const double th = y * l.hi;
    const double tl = std::fma(y, l.hi, -th) + y * l.lo;
    double r = expDD(th, tl);
    if (std::signbit(x) && yOdd) r = -r;
    return r;
}

double ownAtan2D(double y, double x) {
    if (x != x) return x;
    if (y != y) return y;
    const double ay = std::fabs(y), ax = std::fabs(x);
    const double t = ay / ax;
    const double tl = std::fma(-t, ax, ay) / ax;  // t + tl = ay / ax to ~2^-106
    DD a = atanDD(t, tl);
    if (ay == 0.0) a = {0.0, 0.0};
    if (ay == kInf && ax == kInf) a = {kPio4, 0.0};
    if (std::signbit(x)) {  // pi - a, pi as kPi + kDPiLo
        const DD d = twoSum(kPi, -a.hi);
        a = {d.hi, d.lo + (kDPiLo - a.lo)};
    }
    const double v = a.hi + a.lo;
    return std::signbit(y) ? -v : v;
}

}  // namespace tc::expr
