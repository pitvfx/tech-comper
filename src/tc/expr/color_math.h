#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

// Colour functions of the DSL: the technical-space shorthands (rgb_to_hsv, lab_to_rgb, ...) and
// the OCIO conversions (color_transform, color_display). Both backends call colorCallF/D (the JIT
// by address), so their results are the same by construction. Part of tc_expr, compiled with
// -ffp-contract=off: the arithmetic here is the definition.
//
// Conventions: hue in 0..1 for HSV, HSL and HSI, in degrees (0..360) for LCh(ab), LCh(uv) and
// OkLCh; L in 0..100 for Lab and Luv (Oklab: 0..1). XYZ is D65 with Y = 1 for RGB white; Lab and
// Luv are relative to D65. The CIE-based ones (XYZ, Yxy, Lab, LCh, Luv, LChuv, Oklab, OkLCh) take
// the working space's linear RGB through KernelArgs::colorMatrix (from the OCIO config); the
// others (HSV, HSL, HSI, CMY, YCbCr, YPbPr, YIQ, YUV) work on the values as given. ICtCp (BT.2100)
// takes the same linear RGB: 1.0 is 100 nits, through BT.2020 primaries and the PQ curve, so its
// I, Ct, Cp are PQ-encoded values (I is 0.508 for white). uvprime is (Y, u', v') as Yxy is (Y, x, y). YPbPr: Y 0..1,
// Pb/Pr -0.5..0.5; YCbCr: the same in video range, normalised (Y 16..235 / 255, Cb/Cr centred on
// 128 / 255); both take a standard (Rec.601, 709, 2020; default 709). YIQ: NTSC (FCC 1953); YUV:
// analogue PAL (BT.470: U = 0.492 (B - Y), V = 0.877 (R - Y)).
namespace tc::expr {

struct KernelArgs;

enum class ColorOp : std::int32_t {
    Transform,  // an OCIO conversion: KernelArgs::colorProcs[site] (color_transform, color_display)
    RgbToHsv, HsvToRgb, RgbToHsl, HslToRgb, RgbToHsi, HsiToRgb, RgbToCmy, CmyToRgb,
    RgbToXyz, XyzToRgb, RgbToYxy, YxyToRgb, RgbToLab, LabToRgb, RgbToLch, LchToRgb,
    RgbToLuv, LuvToRgb, RgbToLchuv, LchuvToRgb, RgbToOklab, OklabToRgb, RgbToOklch, OklchToRgb,
    RgbToYcbcr, YcbcrToRgb, RgbToYpbpr, YpbprToRgb, RgbToYiq, YiqToRgb, RgbToYuv, YuvToRgb,
    RgbToIctcp, IctcpToRgb, RgbToUvprime, UvprimeToRgb,
};
// The script names, in ColorOp order from RgbToHsv.
inline constexpr std::string_view kColorOpNames[] = {
    "rgb_to_hsv", "hsv_to_rgb", "rgb_to_hsl", "hsl_to_rgb", "rgb_to_hsi", "hsi_to_rgb", "rgb_to_cmy", "cmy_to_rgb",
    "rgb_to_xyz", "xyz_to_rgb", "rgb_to_yxy", "yxy_to_rgb", "rgb_to_lab", "lab_to_rgb", "rgb_to_lch", "lch_to_rgb",
    "rgb_to_luv", "luv_to_rgb", "rgb_to_lchuv", "lchuv_to_rgb", "rgb_to_oklab", "oklab_to_rgb", "rgb_to_oklch", "oklch_to_rgb",
    "rgb_to_ycbcr", "ycbcr_to_rgb", "rgb_to_ypbpr", "ypbpr_to_rgb", "rgb_to_yiq", "yiq_to_rgb", "rgb_to_yuv", "yuv_to_rgb",
    "rgb_to_ictcp", "ictcp_to_rgb", "rgb_to_uvprime", "uvprime_to_rgb",
};
std::optional<ColorOp> parseColorOp(std::string_view name);
// The ops that go through the working space's XYZ matrix.
bool colorOpUsesXyz(ColorOp op);
// The ops that take a standard: rec601 (0), rec709 (1), rec2020 (2).
bool colorOpTakesStandard(ColorOp op);
inline constexpr std::string_view kColorStandardNames[] = {"rec601", "rec709", "rec2020"};
std::optional<int> parseColorStandard(std::string_view name);

// The three first values of `v` in place (a fourth, alpha, is left alone). `arg`: the site of a
// Transform, the standard of YCbCr/YPbPr. Transform works in float (OCIO's precision).
void colorCallF(const KernelArgs* a, std::int32_t op, std::int32_t arg, float* v);
void colorCallD(const KernelArgs* a, std::int32_t op, std::int32_t arg, double* v);
// A Transform on n pixels of planar float rows in place: what colorCallF does to each of them
// (nothing without a processor; the host's row apply, which gives the same bits as its per-pixel
// one, else per pixel). The JIT calls it once per chunk of a row at top-level colour calls.
void colorRowsF(const KernelArgs* a, std::int32_t site, float* r, float* g, float* b, std::int64_t n);

// The math alone, in double (tests): `m` is the 18-number working-space XYZ matrix and its inverse.
void colorMath(ColorOp op, int standard, const double* m, double v[3]);

}  // namespace tc::expr
