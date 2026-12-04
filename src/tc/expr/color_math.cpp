#include "tc/expr/color_math.h"

#include <array>
#include <cmath>

#include "tc/expr/kernel_args.h"

// Part of tc_expr (-ffp-contract=off): the definition of the DSL's colour functions.
namespace tc::expr {

std::optional<ColorOp> parseColorOp(std::string_view name) {
    for (std::size_t i = 0; i < std::size(kColorOpNames); ++i)
        if (kColorOpNames[i] == name) return static_cast<ColorOp>(i + 1);
    return std::nullopt;
}

bool colorOpUsesXyz(ColorOp op) {
    return (op >= ColorOp::RgbToXyz && op <= ColorOp::OklchToRgb) || (op >= ColorOp::RgbToIctcp && op <= ColorOp::UvprimeToRgb);
}
bool colorOpTakesStandard(ColorOp op) { return op >= ColorOp::RgbToYcbcr && op <= ColorOp::YpbprToRgb; }

std::optional<int> parseColorStandard(std::string_view name) {
    for (std::size_t i = 0; i < std::size(kColorStandardNames); ++i)
        if (kColorStandardNames[i] == name) return static_cast<int>(i);
    return std::nullopt;
}

namespace {

constexpr double kPi = 3.14159265358979323846;

// 3x3 inverse by cofactors (fixed order: the same bits on every call).
std::array<double, 9> invert3(const std::array<double, 9>& m) {
    const double c00 = m[4] * m[8] - m[5] * m[7], c01 = m[5] * m[6] - m[3] * m[8], c02 = m[3] * m[7] - m[4] * m[6];
    const double det = m[0] * c00 + m[1] * c01 + m[2] * c02;
    const double inv = 1.0 / det;
    return {c00 * inv, (m[2] * m[7] - m[1] * m[8]) * inv, (m[1] * m[5] - m[2] * m[4]) * inv,
            c01 * inv, (m[0] * m[8] - m[2] * m[6]) * inv, (m[2] * m[3] - m[0] * m[5]) * inv,
            c02 * inv, (m[1] * m[6] - m[0] * m[7]) * inv, (m[0] * m[4] - m[1] * m[3]) * inv};
}

// BT.2020 linear RGB to XYZ (D65), its inverse, and BT.2100's linear RGB to LMS.
const std::array<double, 9> kBt2020ToXyz = {0.636958, 0.144617, 0.168881, 0.262700, 0.677998, 0.059302, 0.0, 0.028073, 1.060985};
const std::array<double, 9> kXyzToBt2020 = invert3(kBt2020ToXyz);
const std::array<double, 9> kRgb2020ToLms = {0.412109375, 0.523925781, 0.063964844, 0.166748047, 0.720458984,
                                             0.112792969, 0.024170898, 0.075400391, 0.900429688};
const std::array<double, 9> kLmsToRgb2020 = invert3(kRgb2020ToLms);

// SMPTE ST 2084 (PQ): nits to the encoded value and back.
constexpr double kPqM1 = 2610.0 / 16384.0, kPqM2 = 2523.0 / 4096.0 * 128.0, kPqC1 = 3424.0 / 4096.0,
                 kPqC2 = 2413.0 / 4096.0 * 32.0, kPqC3 = 2392.0 / 4096.0 * 32.0;
double pqEncode(double nits) {
    const double p = std::pow(std::max(0.0, nits) / 10000.0, kPqM1);
    return std::pow((kPqC1 + kPqC2 * p) / (1.0 + kPqC3 * p), kPqM2);
}
double pqDecode(double e) {
    const double p = std::pow(std::max(0.0, e), 1.0 / kPqM2);
    return 10000.0 * std::pow(std::max(0.0, p - kPqC1) / (kPqC2 - kPqC3 * p), 1.0 / kPqM1);
}

// D65 white, XYZ with Y = 1 (from x = 0.3127, y = 0.3290).
constexpr double kWx = 0.3127 / 0.3290, kWy = 1.0, kWz = (1.0 - 0.3127 - 0.3290) / 0.3290;

using M3 = std::array<double, 9>;
void apply(const double* m, double v[3]) {
    const double a = v[0], b = v[1], c = v[2];
    v[0] = m[0] * a + m[1] * b + m[2] * c;
    v[1] = m[3] * a + m[4] * b + m[5] * c;
    v[2] = m[6] * a + m[7] * b + m[8] * c;
}
M3 inverse(const M3& m) {
    const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    const double A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g, det = a * A + b * B + c * C;
    return {A / det, -(b * i - c * h) / det, (b * f - c * e) / det, B / det, (a * i - c * g) / det, -(a * f - c * d) / det,
            C / det, -(a * h - b * g) / det, (a * e - b * d) / det};
}

// Oklab (Ottosson): XYZ D65 -> LMS, cube root, -> Lab.
const M3 kOkM1{0.8189330101, 0.3618667424, -0.1288597137, 0.0329845436, 0.9293118715, 0.0361456387,
               0.0482003018, 0.2643662691, 0.6338517070};
const M3 kOkM2{0.2104542553, 0.7936177850, -0.0040720468, 1.9779984951, -2.4285922050, 0.4505937099,
               0.0259040371, 0.7827717662, -0.8086757660};
const M3 kOkM1i = inverse(kOkM1), kOkM2i = inverse(kOkM2);
// YIQ (NTSC, FCC).
const M3 kYiq{0.299, 0.587, 0.114, 0.595716, -0.274453, -0.321263, 0.211456, -0.522591, 0.311135};
const M3 kYiqi = inverse(kYiq);
constexpr double kKr[3] = {0.299, 0.2126, 0.2627}, kKb[3] = {0.114, 0.0722, 0.0593};

// CIE L* from Y / Yn, and back.
double fLab(double t) {
    constexpr double d = 6.0 / 29.0;
    return t > d * d * d ? std::cbrt(t) : t / (3.0 * d * d) + 4.0 / 29.0;
}
double fLabInv(double t) {
    constexpr double d = 6.0 / 29.0;
    return t > d ? t * t * t : 3.0 * d * d * (t - 4.0 / 29.0);
}
// Hue in degrees in [0, 360).
double hueDeg(double b, double a) {
    double h = std::atan2(b, a) * (180.0 / kPi);
    return h < 0.0 ? h + 360.0 : h;
}
void toPolar(double v[3]) {  // (L, a, b) -> (L, C, h degrees)
    const double c = std::sqrt(v[1] * v[1] + v[2] * v[2]), h = hueDeg(v[2], v[1]);
    v[1] = c, v[2] = h;
}
void fromPolar(double v[3]) {
    const double r = v[2] * (kPi / 180.0), c = v[1];
    v[1] = c * std::cos(r), v[2] = c * std::sin(r);
}
double hue01(double h) { return h - std::floor(h); }  // wraps to [0, 1)

void rgbToHsv(double v[3]) {
    const double r = v[0], g = v[1], b = v[2];
    const double mx = std::fmax(r, std::fmax(g, b)), mn = std::fmin(r, std::fmin(g, b)), d = mx - mn;
    double h = 0.0;
    if (d > 0.0) {
        if (mx == r) h = (g - b) / d;
        else if (mx == g) h = 2.0 + (b - r) / d;
        else h = 4.0 + (r - g) / d;
        h = hue01(h / 6.0);
    }
    v[0] = h, v[1] = mx > 0.0 ? d / mx : 0.0, v[2] = mx;
}
// Hue (0..1), chroma, and the value added to every channel -> rgb.
void hueChroma(double h, double c, double m, double v[3]) {
    const double hp = hue01(h) * 6.0, x = c * (1.0 - std::fabs(std::fmod(hp, 2.0) - 1.0));
    double r = 0, g = 0, b = 0;
    if (hp < 1) r = c, g = x;
    else if (hp < 2) r = x, g = c;
    else if (hp < 3) g = c, b = x;
    else if (hp < 4) g = x, b = c;
    else if (hp < 5) r = x, b = c;
    else r = c, b = x;
    v[0] = r + m, v[1] = g + m, v[2] = b + m;
}
void hsvToRgb(double v[3]) {
    const double c = v[2] * v[1];
    hueChroma(v[0], c, v[2] - c, v);
}
void rgbToHsl(double v[3]) {
    const double r = v[0], g = v[1], b = v[2];
    const double mx = std::fmax(r, std::fmax(g, b)), mn = std::fmin(r, std::fmin(g, b)), d = mx - mn, l = (mx + mn) / 2.0;
    rgbToHsv(v);  // the same hue
    const double den = 1.0 - std::fabs(2.0 * l - 1.0);
    v[1] = d > 0.0 && den > 0.0 ? d / den : 0.0;
    v[2] = l;
}
void hslToRgb(double v[3]) {
    const double c = (1.0 - std::fabs(2.0 * v[2] - 1.0)) * v[1];
    hueChroma(v[0], c, v[2] - c / 2.0, v);
}
void rgbToHsi(double v[3]) {
    const double r = v[0], g = v[1], b = v[2], i = (r + g + b) / 3.0, mn = std::fmin(r, std::fmin(g, b));
    const double num = 0.5 * ((r - g) + (r - b)), den = std::sqrt((r - g) * (r - g) + (r - b) * (g - b));
    double h = 0.0;
    if (den > 0.0) {
        double t = num / den;
        t = t > 1.0 ? 1.0 : (t < -1.0 ? -1.0 : t);
        h = std::acos(t) / (2.0 * kPi);
        if (b > g) h = 1.0 - h;
        h = hue01(h);
    }
    v[0] = h, v[1] = i > 0.0 ? 1.0 - mn / i : 0.0, v[2] = i;
}
void hsiToRgb(double v[3]) {
    const double i = v[2], s = v[1];
    double h = hue01(v[0]) * 2.0 * kPi;
    auto part = [&](double hh) { return i * (1.0 + s * std::cos(hh) / std::cos(kPi / 3.0 - hh)); };
    double r, g, b;
    if (h < 2.0 * kPi / 3.0) {
        b = i * (1.0 - s), r = part(h), g = 3.0 * i - r - b;
    } else if (h < 4.0 * kPi / 3.0) {
        h -= 2.0 * kPi / 3.0;
        r = i * (1.0 - s), g = part(h), b = 3.0 * i - r - g;
    } else {
        h -= 4.0 * kPi / 3.0;
        g = i * (1.0 - s), b = part(h), r = 3.0 * i - g - b;
    }
    v[0] = r, v[1] = g, v[2] = b;
}

void xyzToLab(double v[3]) {
    const double fx = fLab(v[0] / kWx), fy = fLab(v[1] / kWy), fz = fLab(v[2] / kWz);
    v[0] = 116.0 * fy - 16.0, v[1] = 500.0 * (fx - fy), v[2] = 200.0 * (fy - fz);
}
void labToXyz(double v[3]) {
    const double fy = (v[0] + 16.0) / 116.0, fx = fy + v[1] / 500.0, fz = fy - v[2] / 200.0;
    v[0] = kWx * fLabInv(fx), v[1] = kWy * fLabInv(fy), v[2] = kWz * fLabInv(fz);
}
void uvPrime(double X, double Y, double Z, double& u, double& w) {
    const double d = X + 15.0 * Y + 3.0 * Z;
    u = d > 0.0 ? 4.0 * X / d : 0.0, w = d > 0.0 ? 9.0 * Y / d : 0.0;
}
void xyzToLuv(double v[3]) {
    double u, w, un, vn;
    uvPrime(v[0], v[1], v[2], u, w);
    uvPrime(kWx, kWy, kWz, un, vn);
    const double L = 116.0 * fLab(v[1] / kWy) - 16.0;
    v[0] = L, v[1] = 13.0 * L * (u - un), v[2] = 13.0 * L * (w - vn);
}
void luvToXyz(double v[3]) {
    double un, vn;
    uvPrime(kWx, kWy, kWz, un, vn);
    const double L = v[0];
    if (L <= 0.0) {
        v[0] = v[1] = v[2] = 0.0;
        return;
    }
    const double u = v[1] / (13.0 * L) + un, w = v[2] / (13.0 * L) + vn;
    const double Y = kWy * fLabInv((L + 16.0) / 116.0);
    v[0] = w != 0.0 ? Y * 9.0 * u / (4.0 * w) : 0.0;
    v[1] = Y;
    v[2] = w != 0.0 ? Y * (12.0 - 3.0 * u - 20.0 * w) / (4.0 * w) : 0.0;
}
void xyzToOklab(double v[3]) {
    apply(kOkM1.data(), v);
    for (int k = 0; k < 3; ++k) v[k] = std::cbrt(v[k]);
    apply(kOkM2.data(), v);
}
void oklabToXyz(double v[3]) {
    apply(kOkM2i.data(), v);
    for (int k = 0; k < 3; ++k) v[k] = v[k] * v[k] * v[k];
    apply(kOkM1i.data(), v);
}
void rgbToYpbpr(int s, double v[3]) {
    const double kr = kKr[s], kb = kKb[s], y = kr * v[0] + (1.0 - kr - kb) * v[1] + kb * v[2];
    const double pb = 0.5 * (v[2] - y) / (1.0 - kb), pr = 0.5 * (v[0] - y) / (1.0 - kr);
    v[0] = y, v[1] = pb, v[2] = pr;
}
void ypbprToRgb(int s, double v[3]) {
    const double kr = kKr[s], kb = kKb[s], y = v[0];
    const double r = y + 2.0 * (1.0 - kr) * v[2], b = y + 2.0 * (1.0 - kb) * v[1];
    const double g = (y - kr * r - kb * b) / (1.0 - kr - kb);
    v[0] = r, v[1] = g, v[2] = b;
}

// XYZ to ICtCp (BT.2100): 1.0 of linear RGB is 100 nits, through BT.2020 and PQ.
void xyzToIctcp(double v[3]) {
    const auto& a = kXyzToBt2020;
    double r = a[0] * v[0] + a[1] * v[1] + a[2] * v[2];
    double g = a[3] * v[0] + a[4] * v[1] + a[5] * v[2];
    double b = a[6] * v[0] + a[7] * v[1] + a[8] * v[2];
    const auto& q = kRgb2020ToLms;
    const double L = pqEncode(100.0 * (q[0] * r + q[1] * g + q[2] * b));
    const double M = pqEncode(100.0 * (q[3] * r + q[4] * g + q[5] * b));
    const double S = pqEncode(100.0 * (q[6] * r + q[7] * g + q[8] * b));
    v[0] = 0.5 * (L + M);
    v[1] = (6610.0 * L - 13613.0 * M + 7003.0 * S) / 4096.0;
    v[2] = (17933.0 * L - 17390.0 * M - 543.0 * S) / 4096.0;
}

// ICtCp to XYZ (the inverse of xyzToIctcp, with BT.2100's inverse coefficients).
void ictcpToXyz(double v[3]) {
    const double L = v[0] + 0.008609037 * v[1] + 0.111029625 * v[2];
    const double M = v[0] - 0.008609037 * v[1] - 0.111029625 * v[2];
    const double S = v[0] + 0.560031335 * v[1] - 0.320627175 * v[2];
    const double l = pqDecode(L) / 100.0, m = pqDecode(M) / 100.0, s = pqDecode(S) / 100.0;
    const auto& q = kLmsToRgb2020;
    const double r = q[0] * l + q[1] * m + q[2] * s;
    const double g = q[3] * l + q[4] * m + q[5] * s;
    const double b = q[6] * l + q[7] * m + q[8] * s;
    const auto& x = kBt2020ToXyz;
    v[0] = x[0] * r + x[1] * g + x[2] * b;
    v[1] = x[3] * r + x[4] * g + x[5] * b;
    v[2] = x[6] * r + x[7] * g + x[8] * b;
}

// XYZ to (Y, u', v') (CIE 1976); D65 for black.
void xyzToUvprime(double v[3]) {
    const double X = v[0], Y = v[1], Z = v[2];
    const double den = X + 15.0 * Y + 3.0 * Z;
    const double u = den != 0.0 ? 4.0 * X / den : 0.1978, w = den != 0.0 ? 9.0 * Y / den : 0.4683;
    v[0] = Y, v[1] = u, v[2] = w;
}

// (Y, u', v') to XYZ; zeros where v' is 0.
void uvprimeToXyz(double v[3]) {
    const double Y = v[0], u = v[1], w = v[2];
    if (w == 0.0) {
        v[0] = v[1] = v[2] = 0.0;
        return;
    }
    const double X = 9.0 * u * Y / (4.0 * w);
    const double Z = (9.0 * Y / w - X - 15.0 * Y) / 3.0;
    v[0] = X, v[1] = Y, v[2] = Z;
}

}  // namespace

void colorMath(ColorOp op, int standard, const double* m, double v[3]) {
    const int s = standard < 0 || standard > 2 ? 1 : standard;
    switch (op) {
    case ColorOp::Transform: return;
    case ColorOp::RgbToHsv: return rgbToHsv(v);
    case ColorOp::HsvToRgb: return hsvToRgb(v);
    case ColorOp::RgbToHsl: return rgbToHsl(v);
    case ColorOp::HslToRgb: return hslToRgb(v);
    case ColorOp::RgbToHsi: return rgbToHsi(v);
    case ColorOp::HsiToRgb: return hsiToRgb(v);
    case ColorOp::RgbToCmy:
    case ColorOp::CmyToRgb:
        for (int k = 0; k < 3; ++k) v[k] = 1.0 - v[k];
        return;
    case ColorOp::RgbToXyz: return apply(m, v);
    case ColorOp::XyzToRgb: return apply(m + 9, v);
    case ColorOp::RgbToYxy: {
        apply(m, v);
        const double sum = v[0] + v[1] + v[2], Y = v[1];
        const double x = sum != 0.0 ? v[0] / sum : 0.3127, y = sum != 0.0 ? v[1] / sum : 0.3290;
        v[0] = Y, v[1] = x, v[2] = y;
        return;
    }
    case ColorOp::YxyToRgb: {
        const double Y = v[0], x = v[1], y = v[2];
        v[0] = y != 0.0 ? x * Y / y : 0.0, v[1] = Y, v[2] = y != 0.0 ? (1.0 - x - y) * Y / y : 0.0;
        return apply(m + 9, v);
    }
    case ColorOp::RgbToLab: apply(m, v); return xyzToLab(v);
    case ColorOp::LabToRgb: labToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToLch: apply(m, v); xyzToLab(v); return toPolar(v);
    case ColorOp::LchToRgb: fromPolar(v); labToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToLuv: apply(m, v); return xyzToLuv(v);
    case ColorOp::LuvToRgb: luvToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToLchuv: apply(m, v); xyzToLuv(v); return toPolar(v);
    case ColorOp::LchuvToRgb: fromPolar(v); luvToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToOklab: apply(m, v); return xyzToOklab(v);
    case ColorOp::OklabToRgb: oklabToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToOklch: apply(m, v); xyzToOklab(v); return toPolar(v);
    case ColorOp::OklchToRgb: fromPolar(v); oklabToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToYpbpr: return rgbToYpbpr(s, v);
    case ColorOp::YpbprToRgb: return ypbprToRgb(s, v);
    case ColorOp::RgbToYcbcr:
        rgbToYpbpr(s, v);
        v[0] = 16.0 / 255.0 + 219.0 / 255.0 * v[0];
        v[1] = 128.0 / 255.0 + 224.0 / 255.0 * v[1];
        v[2] = 128.0 / 255.0 + 224.0 / 255.0 * v[2];
        return;
    case ColorOp::YcbcrToRgb:
        v[0] = (v[0] - 16.0 / 255.0) * (255.0 / 219.0);
        v[1] = (v[1] - 128.0 / 255.0) * (255.0 / 224.0);
        v[2] = (v[2] - 128.0 / 255.0) * (255.0 / 224.0);
        return ypbprToRgb(s, v);
    case ColorOp::RgbToYiq: return apply(kYiq.data(), v);
    case ColorOp::YiqToRgb: return apply(kYiqi.data(), v);
    case ColorOp::RgbToIctcp: apply(m, v); return xyzToIctcp(v);
    case ColorOp::IctcpToRgb: ictcpToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToUvprime: apply(m, v); return xyzToUvprime(v);
    case ColorOp::UvprimeToRgb: uvprimeToXyz(v); return apply(m + 9, v);
    case ColorOp::RgbToYuv: {
        const double y = 0.299 * v[0] + 0.587 * v[1] + 0.114 * v[2];
        const double u = 0.492 * (v[2] - y), w = 0.877 * (v[0] - y);
        v[0] = y, v[1] = u, v[2] = w;
        return;
    }
    case ColorOp::YuvToRgb: {
        const double y = v[0], b = y + v[1] / 0.492, r = y + v[2] / 0.877;
        v[0] = r, v[1] = (y - 0.299 * r - 0.114 * b) / 0.587, v[2] = b;
        return;
    }
    }
}

namespace {

// The identity matrices, for calls without a matrix (only the CIE ops need it).
constexpr double kIdentity18[18] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1};

}  // namespace

void colorCallD(const KernelArgs* a, std::int32_t op, std::int32_t arg, double* v) {
    if (op == std::int32_t(ColorOp::Transform)) {
        const void* proc = a->colorProcs ? a->colorProcs[arg] : nullptr;
        if (!proc || !a->colorApply) return;
        float f[3] = {float(v[0]), float(v[1]), float(v[2])};
        a->colorApply(proc, f);
        v[0] = f[0], v[1] = f[1], v[2] = f[2];
        return;
    }
    colorMath(static_cast<ColorOp>(op), arg, a->colorMatrix ? a->colorMatrix : kIdentity18, v);
}

void colorCallF(const KernelArgs* a, std::int32_t op, std::int32_t arg, float* v) {
    if (op == std::int32_t(ColorOp::Transform)) {
        const void* proc = a->colorProcs ? a->colorProcs[arg] : nullptr;
        if (proc && a->colorApply) a->colorApply(proc, v);
        return;
    }
    double d[3] = {v[0], v[1], v[2]};
    colorMath(static_cast<ColorOp>(op), arg, a->colorMatrix ? a->colorMatrix : kIdentity18, d);
    v[0] = float(d[0]), v[1] = float(d[1]), v[2] = float(d[2]);
}

void colorRowsF(const KernelArgs* a, std::int32_t site, float* r, float* g, float* b, std::int64_t n) {
    const void* proc = a->colorProcs ? a->colorProcs[site] : nullptr;
    if (!proc || !a->colorApply || n <= 0) return;
    if (a->colorApplyRows) return a->colorApplyRows(proc, r, g, b, n);
    for (std::int64_t i = 0; i < n; ++i) {
        float v[3] = {r[i], g[i], b[i]};
        a->colorApply(proc, v);
        r[i] = v[0], g[i] = v[1], b[i] = v[2];
    }
}

}  // namespace tc::expr
