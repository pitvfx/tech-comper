#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Colour management, Qt-free. With TC_HAS_COLOR it wraps OpenColorIO 2 (private to color.cpp);
// without it only the built-in sRGB config exists (Config::builtinSrgb), which is also the
// fallback when no OCIO config can be loaded.
//
// Images inside tech-comper are in the config's working space (its scene_linear role): Read
// converts into it, Write out of it, the viewer from it to a display.
namespace tc::color {

#if defined(TC_HAS_COLOR)
inline constexpr bool kOcioAvailable = true;
#else
inline constexpr bool kOcioAvailable = false;
#endif

// OCIO's GPU shader for a conversion (2026-12-08, the viewer's GPU display), as plain data so
// the colour module stays free of OpenGL: a GLSL function `vec4 ocioDisplay(vec4 inPixel)`
// declaring its own samplers and uniforms, the LUT textures it samples and the uniforms' values.
struct GpuShader {
    std::string text, function, cacheId;
    struct Texture {
        std::string name, sampler;
        int width = 0, height = 0, depth = 0;  // depth > 0: a 3D LUT (width = height = depth); else 2D
        bool rgb = true;                      // three channels, else one (red)
        bool linear = true;                   // interpolation, else nearest
        std::vector<float> values;
    };
    std::vector<Texture> textures;
    struct Uniform {
        std::string name;
        enum Kind { Float, Bool, Float3, FloatArray, IntArray } kind = Float;
        std::vector<float> floats;
        std::vector<int> ints;
    };
    std::vector<Uniform> uniforms;
};

// A colour conversion, cheap to copy (shared). apply() is thread-safe.
class Processor {
public:
    Processor() = default;  // the identity
    bool isNoOp() const { return !impl_; }
    // In place on n pixels of planar rows (alpha untouched).
    void apply(float* r, float* g, float* b, std::size_t n) const;
    // The same on premultiplied pixels (2026-12-08): where alpha isn't 0, rgb is divided by it,
    // converted and multiplied back; where it is 0 (or a is null), converted as it is.
    void applyPremultiplied(float* r, float* g, float* b, const float* a, std::size_t n) const;
    // One pixel (rgb) in place: OCIO's single-pixel path (an image description per call costs
    // ~1 us; this is what scripts calling color_transform per pixel use).
    void applyPixel(float* rgb) const;

    // This conversion baked into a size^3 3D LUT (tetrahedral interpolation) over a log shaper
    // (ACEScct's curve: inputs from about -0.0069 to 65504; below clamps, NaN reads as 0):
    // approximate, for display (viewer). The lattice's outputs are clamped to [lo, hi] (see
    // kLutLo). `parallel(n, body)` runs body(i) for i < n (the evaluator's threads); empty: serial.
    // A no-op stays a no-op.
    using ParallelFor = std::function<void(int n, const std::function<void(int)>& body)>;
    Processor baked(int size = kLutSize, float lo = kLutLo, float hi = kLutHi, const ParallelFor& parallel = {}) const;
    // The lattice's outputs clamped to [kLutLo, kLutHi]: the display's range (measured at 129^3:
    // the most accurate of [0, 1], [-0.25, 1.25], ..., unclamped; it also bounds the cells where
    // the exact transform runs away, e.g. bright out-of-gamut highlights).
    static constexpr float kLutLo = 0.0f, kLutHi = 1.0f;
    bool isBaked() const;
    // OCIO's GPU shader for this conversion (GLSL 4.0, else 1.3; the function `ocioDisplay`),
    // made once per processor; null for the identity, the built-in config's conversions, baked
    // LUTs and builds without OCIO.
    std::shared_ptr<const GpuShader> gpuShader(bool glsl4 = true) const;
    // 129: the user's choice (2026-11-26) after measuring 65 (see the colour tests); 25 MB.
    static constexpr int kLutSize = 129;

    struct Impl;

private:
    friend class Config;
    explicit Processor(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}
    std::shared_ptr<const Impl> impl_;
};

class Config {
public:
    // The process's config: the first call loads $OCIO, else OCIO's built-in default
    // (ocio://default, OCIO >= 2.2), else builtinSrgb(). Thread-safe.
    static std::shared_ptr<const Config> current();
    // Replaces it (tc-render --ocio, tests). Null: back to the default lookup on the next current().
    static void setCurrent(std::shared_ptr<const Config> config);
    // A config file or an OCIO URI ("ocio://default", "ocio://studio-config-latest"). Null, with
    // `error` set, when it can't be loaded (or without OCIO).
    static std::shared_ptr<const Config> load(const std::string& path, std::string& error);
    // The built-in config: colorspaces "linear" (scene_linear) and "sRGB" (the sRGB curve; roles
    // texture_paint, color_picking, matte_paint), display "sRGB" with view "Standard".
    static std::shared_ptr<const Config> builtinSrgb();
    // Why current() fell back to builtinSrgb() (empty when it didn't).
    static std::string fallbackReason();
    // OCIO's built-in configs, (URI, name for a menu), recommended ones first ("ocio://default"
    // first of all); empty without OCIO >= 2.2.
    static std::vector<std::pair<std::string, std::string>> builtinConfigs();

    ~Config();
    Config(const Config&) = delete;
    Config& operator=(const Config&) = delete;

    bool isBuiltin() const { return impl_ == nullptr; }
    // Where it came from ("ocio://default", a path, "built-in sRGB").
    const std::string& source() const { return source_; }
    // Changes when the config's content does: part of node hashes (Read).
    const std::string& id() const { return id_; }

    std::vector<std::string> colorSpaces() const;
    bool hasColorSpace(const std::string& name) const;
    // A data space (normals, ids): never converted.
    bool isData(const std::string& name) const;
    // The scene_linear role's colorspace: what images are in.
    std::string workingSpace() const;
    // A role's colorspace, or empty.
    std::string role(const std::string& name) const;
    // What a file is in when nobody says: float data (EXR, HDR) the working space (no conversion, as
    // Nuke's "linear" default); integer data (PNG, JPG, 8/16-bit TIFF) the first of the roles
    // texture_paint, color_picking, matte_paint the config has (sRGB Encoded Rec.709 in OCIO's CG
    // config), else the working space.
    std::string autoSpace(bool floatData) const;

    std::vector<std::string> displays() const;
    std::vector<std::string> views(const std::string& display) const;
    std::string defaultDisplay() const;
    std::string defaultView(const std::string& display) const;

    // src -> dst (names or roles). Throws std::runtime_error naming an unknown colorspace.
    // Cached: a second call is a lookup.
    Processor processor(const std::string& src, const std::string& dst) const;
    // A display's view: `space` (empty: the working space) -> the display, or inverse: the
    // display -> `space`. Throws std::runtime_error for unknown names.
    Processor displayProcessor(const std::string& display, const std::string& view, bool inverse = false,
                               const std::string& space = {}) const;

    // The config's looks (none in the built-in config).
    std::vector<std::string> looks() const;
    // `space` (empty: the working space) through look `look` and back to `space` (OCIO's
    // LookTransform), or the inverse look. Throws std::runtime_error for unknown names.
    Processor lookProcessor(const std::string& look, bool inverse = false, const std::string& space = {}) const;

    // The working space's linear RGB -> CIE XYZ (D65 white, Y = 1 for RGB white), and back,
    // row-major. From the config: the working space -> its aces_interchange role (ACES2065-1,
    // whose AP0 primaries and D60 white are known; Bradford-adapted to D65), else -> a linear
    // Rec.709 colorspace it has, else assumed linear Rec.709 (`note` says which). The built-in
    // config's working space is linear Rec.709.
    struct XyzMatrices {
        std::array<double, 9> toXyz{}, fromXyz{};
        std::string note;  // how it was found
    };
    const XyzMatrices& xyz() const;

    struct Impl;

private:
    Config();
    std::shared_ptr<Impl> impl_;  // null: the built-in sRGB config
    std::string source_, id_;
    struct Cache;
    std::unique_ptr<Cache> cache_;
};

// The sRGB curve (IEC 61966-2-1), the built-in config's conversions, in double.
double srgbToLinear(double v);
double linearToSrgb(double v);

// The baked LUTs' shaper: ACEScct's encoding (linear segment below 2^-7), and its inverse.
float lutShaper(float v);
float lutShaperInverse(float c);

}  // namespace tc::color
