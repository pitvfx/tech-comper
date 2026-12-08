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

}  // namespace tc::expr
