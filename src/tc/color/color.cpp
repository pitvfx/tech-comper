#include "tc/color/color.h"
#include "tc/core/edit_epoch.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <vector>

#if defined(TC_HAS_COLOR)
#include <OpenColorIO/OpenColorIO.h>
namespace OCIO = OCIO_NAMESPACE;
#endif

namespace tc::color {

double srgbToLinear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double linearToSrgb(double v) { return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055; }

namespace {

constexpr const char* kLinear = "linear";
constexpr const char* kSrgb = "sRGB";

}  // namespace

namespace {

// log2 of a normal float > 0, to ~1e-6: exponent bits plus ln of the mantissa m in [1, 2) by the
// series ln m = 2 (u + u^3/3 + u^5/5 + u^7/7 + u^9/9), u = (m - 1) / (m + 1) in [0, 1/3]. ~2x
// faster than libm's log2f, which dominated the baked LUT's per-pixel cost.
inline float fastLog2(float x) {
    std::uint32_t i;
    std::memcpy(&i, &x, sizeof i);
    const float e = float(int(i >> 23) - 127);
    i = (i & 0x007FFFFFu) | 0x3F800000u;
    float m;
    std::memcpy(&m, &i, sizeof m);
    const float u = (m - 1.0f) / (m + 1.0f), u2 = u * u;
    const float ln = 2.0f * u * (1.0f + u2 * (1.0f / 3.0f + u2 * (1.0f / 5.0f + u2 * (1.0f / 7.0f + u2 * (1.0f / 9.0f)))));
    return e + ln * 1.44269504088896341f;
}

}  // namespace

float lutShaper(float v) {
    if (!(v > 0.0078125f)) {
        const float c = v * 10.5402377416545f + 0.0729055341958355f;
        return c > 0.0f ? c : 0.0f;  // also NaN
    }
    if (!(v < 3.0e38f)) v = 3.0e38f;  // inf
    return (fastLog2(v) + 9.72f) / 17.52f;
}

float lutShaperInverse(float c) {
    if (c <= 0.155251141552511f) return (c - 0.0729055341958355f) / 10.5402377416545f;
    return std::exp2(c * 17.52f - 9.72f);
}

namespace {

// The shaper's top: the encoding of 65504 (half float's largest).
const float kShaperMax = lutShaper(65504.0f);

}  // namespace

struct Processor::Impl {
    enum class Builtin { None, ToLinear, ToSrgb, Baked } builtin = Builtin::None;
    // Baked: rgb triples, r fastest, then g, then b; size^3 entries.
    std::vector<float> lut;
    int size = 0;
#if defined(TC_HAS_COLOR)
    OCIO::ConstCPUProcessorRcPtr cpu;
    OCIO::ConstProcessorRcPtr proc;  // for gpuShader()
#endif
    // gpuShader()'s, made once per GLSL version (0: 4.0, 1: 1.3).
    mutable std::once_flag gpuOnce[2];
    mutable std::shared_ptr<const GpuShader> gpu[2];
};

namespace {

// Tetrahedral interpolation in a size^3 rgb LUT at shaped coordinates (lattice units).
inline void tetrahedral(const float* lut, int size, float x, float y, float z, float out[3]) {
    const int n1 = size - 1;
    auto split = [&](float v, int& i, float& f) {
        if (!(v > 0.0f)) v = 0.0f;
        if (v >= float(n1)) {
            i = n1 - 1;
            f = 1.0f;
            return;
        }
        i = int(v);
        f = v - float(i);
    };
    int ir, ig, ib;
    float fr, fg, fb;
    split(x, ir, fr);
    split(y, ig, fg);
    split(z, ib, fb);
    const std::size_t sr = 3, sg = std::size_t(size) * 3, sb = std::size_t(size) * std::size_t(size) * 3;
    const float* c000 = lut + std::size_t(ib) * sb + std::size_t(ig) * sg + std::size_t(ir) * sr;
    const float* c111 = c000 + sb + sg + sr;
    // The tetrahedron the point lies in, by the order of its fractions.
    const float *a, *bq;
    float w0, w1, w2, w3;  // weights of c000, a, bq, c111
    if (fr > fg) {
        if (fg > fb) {  // r > g > b
            a = c000 + sr, bq = c000 + sr + sg;
            w0 = 1 - fr, w1 = fr - fg, w2 = fg - fb, w3 = fb;
        } else if (fr > fb) {  // r > b >= g
            a = c000 + sr, bq = c000 + sr + sb;
            w0 = 1 - fr, w1 = fr - fb, w2 = fb - fg, w3 = fg;
        } else {  // b >= r > g
            a = c000 + sb, bq = c000 + sb + sr;
            w0 = 1 - fb, w1 = fb - fr, w2 = fr - fg, w3 = fg;
        }
    } else {
        if (fb > fg) {  // b > g >= r
            a = c000 + sb, bq = c000 + sb + sg;
            w0 = 1 - fb, w1 = fb - fg, w2 = fg - fr, w3 = fr;
        } else if (fb > fr) {  // g >= b > r
            a = c000 + sg, bq = c000 + sg + sb;
            w0 = 1 - fg, w1 = fg - fb, w2 = fb - fr, w3 = fr;
        } else {  // g >= r >= b
            a = c000 + sg, bq = c000 + sg + sr;
            w0 = 1 - fg, w1 = fg - fr, w2 = fr - fb, w3 = fb;
        }
    }
    for (int k = 0; k < 3; ++k) out[k] = w0 * c000[k] + w1 * a[k] + w2 * bq[k] + w3 * c111[k];
}

}  // namespace

void Processor::apply(float* r, float* g, float* b, std::size_t n) const {
    if (!impl_ || n == 0) return;
    if (impl_->builtin == Impl::Builtin::Baked) {
        const float scale = float(impl_->size - 1) / kShaperMax;
        const float* lut = impl_->lut.data();
        for (std::size_t i = 0; i < n; ++i) {
            float o[3];
            tetrahedral(lut, impl_->size, lutShaper(r[i]) * scale, lutShaper(g[i]) * scale, lutShaper(b[i]) * scale, o);
            r[i] = o[0], g[i] = o[1], b[i] = o[2];
        }
        return;
    }
    if (impl_->builtin != Impl::Builtin::None) {
        const bool toLinear = impl_->builtin == Impl::Builtin::ToLinear;
        for (float* p : {r, g, b})
            for (std::size_t i = 0; i < n; ++i) p[i] = float(toLinear ? srgbToLinear(p[i]) : linearToSrgb(p[i]));
        return;
    }
#if defined(TC_HAS_COLOR)
    OCIO::PlanarImageDesc desc(r, g, b, nullptr, long(n), 1);
    impl_->cpu->apply(desc);
#endif
}

void Processor::applyPremultiplied(float* r, float* g, float* b, const float* a, std::size_t n) const {
    if (!impl_ || n == 0) return;
    if (a)
        for (std::size_t i = 0; i < n; ++i)
            if (a[i] != 0.0f) r[i] /= a[i], g[i] /= a[i], b[i] /= a[i];
    apply(r, g, b, n);
    if (a)
        for (std::size_t i = 0; i < n; ++i)
            if (a[i] != 0.0f) r[i] *= a[i], g[i] *= a[i], b[i] *= a[i];
}

void Processor::applyPixel(float* rgb) const {
    if (!impl_) return;
#if defined(TC_HAS_COLOR)
    if (impl_->cpu) {
        impl_->cpu->applyRGB(rgb);
        return;
    }
#endif
    apply(&rgb[0], &rgb[1], &rgb[2], 1);
}

#if defined(TC_HAS_COLOR)
bool makeGpuShader(const OCIO::Processor& proc, GpuShader& out, bool glsl4);
#endif

std::shared_ptr<const GpuShader> Processor::gpuShader(bool glsl4) const {
#if defined(TC_HAS_COLOR)
    if (!impl_ || !impl_->proc) return nullptr;
    const int k = glsl4 ? 0 : 1;
    std::call_once(impl_->gpuOnce[k], [&] {
        auto shader = std::make_shared<GpuShader>();
        if (makeGpuShader(*impl_->proc, *shader, glsl4)) impl_->gpu[k] = std::move(shader);
    });
    return impl_->gpu[k];
#else
    (void)glsl4;
    return nullptr;
#endif
}

#if defined(TC_HAS_COLOR)
bool makeGpuShader(const OCIO::Processor& proc, GpuShader& out, bool glsl4) {
    const std::string functionName = "ocioDisplay";
    try {
        OCIO::GpuShaderDescRcPtr desc = OCIO::GpuShaderDesc::CreateShaderDesc();
        desc->setLanguage(glsl4 ? OCIO::GPU_LANGUAGE_GLSL_4_0 : OCIO::GPU_LANGUAGE_GLSL_1_3);
        desc->setFunctionName(functionName.c_str());
        desc->setResourcePrefix("ocio_");
        desc->setAllowTexture1D(false);  // 1D LUTs as 2D textures: no 1D textures needed
        proc.getDefaultGPUProcessor()->extractGpuShaderInfo(desc);
        out.text = desc->getShaderText();
        out.function = functionName;
        out.cacheId = proc.getCacheID();
        for (unsigned i = 0; i < desc->getNumTextures(); ++i) {
            const char *name = nullptr, *sampler = nullptr;
            unsigned w = 0, h = 0;
            OCIO::GpuShaderDesc::TextureType type{};
            OCIO::GpuShaderDesc::TextureDimensions dims{};
            OCIO::Interpolation interp{};
            desc->getTexture(i, name, sampler, w, h, type, dims, interp);
            const float* values = nullptr;
            desc->getTextureValues(i, values);
            GpuShader::Texture t;
            t.name = name, t.sampler = sampler;
            t.width = int(w), t.height = int(h), t.depth = 0;
            t.rgb = type == OCIO::GpuShaderDesc::TEXTURE_RGB_CHANNEL;
            t.linear = interp != OCIO::INTERP_NEAREST;
            const std::size_t n = std::size_t(w) * std::max(1u, h) * (t.rgb ? 3 : 1);
            t.values.assign(values, values + n);
            out.textures.push_back(std::move(t));
        }
        for (unsigned i = 0; i < desc->getNum3DTextures(); ++i) {
            const char *name = nullptr, *sampler = nullptr;
            unsigned edge = 0;
            OCIO::Interpolation interp{};
            desc->get3DTexture(i, name, sampler, edge, interp);
            const float* values = nullptr;
            desc->get3DTextureValues(i, values);
            GpuShader::Texture t;
            t.name = name, t.sampler = sampler;
            t.width = t.height = t.depth = int(edge);
            t.rgb = true;
            t.linear = interp != OCIO::INTERP_NEAREST;
            t.values.assign(values, values + std::size_t(edge) * edge * edge * 3);
            out.textures.push_back(std::move(t));
        }
        for (unsigned i = 0; i < desc->getNumUniforms(); ++i) {
            OCIO::GpuShaderDesc::UniformData data;
            GpuShader::Uniform u;
            u.name = desc->getUniform(i, data);
            switch (data.m_type) {
                case OCIO::UNIFORM_DOUBLE: u.kind = GpuShader::Uniform::Float, u.floats = {float(data.m_getDouble())}; break;
                case OCIO::UNIFORM_BOOL: u.kind = GpuShader::Uniform::Bool, u.ints = {data.m_getBool() ? 1 : 0}; break;
                case OCIO::UNIFORM_FLOAT3: {
                    const auto v = data.m_getFloat3();
                    u.kind = GpuShader::Uniform::Float3, u.floats = {v[0], v[1], v[2]};
                    break;
                }
                case OCIO::UNIFORM_VECTOR_FLOAT: {
                    const int n = data.m_vectorFloat.m_getSize();
                    const float* v = data.m_vectorFloat.m_getVector();
                    u.kind = GpuShader::Uniform::FloatArray, u.floats.assign(v, v + n);
                    break;
                }
                case OCIO::UNIFORM_VECTOR_INT: {
                    const int n = data.m_vectorInt.m_getSize();
                    const int* v = data.m_vectorInt.m_getVector();
                    u.kind = GpuShader::Uniform::IntArray, u.ints.assign(v, v + n);
                    break;
                }
                default: continue;
            }
            out.uniforms.push_back(std::move(u));
        }
        return true;
    } catch (const std::exception&) {
        out = GpuShader();
        return false;
    }
}
#endif

bool Processor::isBaked() const { return impl_ && impl_->builtin == Impl::Builtin::Baked; }

Processor Processor::baked(int size, float lo, float hi, const ParallelFor& parallel) const {
    if (!impl_) return {};
    if (size < 2) throw std::invalid_argument("a baked LUT needs at least 2 points per axis");
    auto impl = std::make_shared<Impl>();
    impl->builtin = Impl::Builtin::Baked;
    impl->size = size;
    impl->lut.resize(std::size_t(size) * std::size_t(size) * std::size_t(size) * 3);
    // The lattice's inputs: the shaper's inverse at each point.
    std::vector<float> in(static_cast<std::size_t>(size));
    for (int i = 0; i < size; ++i) in[std::size_t(i)] = lutShaperInverse(kShaperMax * float(i) / float(size - 1));
    // One (b, g) row of r values per item, through the exact conversion.
    auto slice = [&](int bi) {
        const auto n = static_cast<std::size_t>(size);
        std::vector<float> R(n), G(n), B(n);
        for (int gi = 0; gi < size; ++gi) {
            for (int ri = 0; ri < size; ++ri) {
                R[std::size_t(ri)] = in[std::size_t(ri)];
                G[std::size_t(ri)] = in[std::size_t(gi)];
                B[std::size_t(ri)] = in[std::size_t(bi)];
            }
            apply(R.data(), G.data(), B.data(), std::size_t(size));
            float* dst = impl->lut.data() + (std::size_t(bi) * std::size_t(size) + std::size_t(gi)) * std::size_t(size) * 3;
            auto out = [&](float v) { return v > lo ? (v < hi ? v : hi) : (v == v ? lo : 0.0f); };  // NaN: 0
            for (int ri = 0; ri < size; ++ri) {
                dst[std::size_t(ri) * 3 + 0] = out(R[std::size_t(ri)]);
                dst[std::size_t(ri) * 3 + 1] = out(G[std::size_t(ri)]);
                dst[std::size_t(ri) * 3 + 2] = out(B[std::size_t(ri)]);
            }
        }
    };
    if (parallel) parallel(size, slice);
    else
        for (int bi = 0; bi < size; ++bi) slice(bi);
    return Processor(std::move(impl));
}

struct Config::Impl {
#if defined(TC_HAS_COLOR)
    OCIO::ConstConfigRcPtr config;
#endif
};

struct Config::Cache {
    std::mutex mutex;
    std::map<std::string, Processor> processors;
    std::unique_ptr<XyzMatrices> xyz;
};

Config::Config() : cache_(std::make_unique<Cache>()) {}
Config::~Config() = default;

namespace {

std::mutex& currentMutex() {
    static std::mutex m;
    return m;
}
std::shared_ptr<const Config>& currentConfig() {
    static std::shared_ptr<const Config> c;
    return c;
}
std::string& fallback() {
    static std::string s;
    return s;
}

}  // namespace

std::shared_ptr<const Config> Config::builtinSrgb() {
    static const std::shared_ptr<const Config> builtin = [] {
        std::shared_ptr<Config> c(new Config());
        c->source_ = "built-in sRGB";
        c->id_ = "tc-builtin-srgb-1";
        return std::shared_ptr<const Config>(std::move(c));
    }();
    return builtin;
}

std::vector<std::pair<std::string, std::string>> Config::builtinConfigs() {
    std::vector<std::pair<std::string, std::string>> out;
#if defined(TC_HAS_COLOR) && OCIO_VERSION_HEX >= 0x02020000
    out.emplace_back("ocio://default", "OCIO default (built-in)");
    const OCIO::BuiltinConfigRegistry& reg = OCIO::BuiltinConfigRegistry::Get();
    std::vector<std::pair<std::string, std::string>> others;
    for (std::size_t i = 0; i < reg.getNumBuiltinConfigs(); ++i) {
        std::pair<std::string, std::string> c{std::string("ocio://") + reg.getBuiltinConfigName(i), reg.getBuiltinConfigUIName(i)};
        (reg.isBuiltinConfigRecommended(i) ? out : others).push_back(std::move(c));
    }
    out.insert(out.end(), others.begin(), others.end());
#endif
    return out;
}

std::shared_ptr<const Config> Config::load(const std::string& path, std::string& error) {
    error.clear();
#if defined(TC_HAS_COLOR)
    try {
        std::shared_ptr<Config> c(new Config());
        c->impl_ = std::make_shared<Impl>();
        c->impl_->config = OCIO::Config::CreateFromFile(path.c_str());
        c->source_ = path;
        c->id_ = path + "|" + c->impl_->config->getCacheID();
        return c;
    } catch (const std::exception& e) {
        error = e.what();
        return nullptr;
    }
#else
    error = "built without OpenColorIO (TC_ENABLE_COLOR=OFF): can't load " + path;
    return nullptr;
#endif
}

std::shared_ptr<const Config> Config::current() {
    std::lock_guard lock(currentMutex());
    std::shared_ptr<const Config>& c = currentConfig();
    if (c) return c;
    std::string error;
    if (const char* env = std::getenv("OCIO"); env && *env) {
        c = load(env, error);
        if (!c) fallback() = "$OCIO (" + std::string(env) + "): " + error;
    }
#if defined(TC_HAS_COLOR) && OCIO_VERSION_HEX >= 0x02020000
    if (!c && !std::getenv("OCIO")) {
        c = load("ocio://default", error);
        if (!c) fallback() = "ocio://default: " + error;
    }
#elif defined(TC_HAS_COLOR)
    if (!c && fallback().empty()) fallback() = "OpenColorIO < 2.2 has no built-in config and $OCIO isn't set";
#else
    if (fallback().empty()) fallback() = "built without OpenColorIO";
#endif
    if (!c) c = builtinSrgb();
    return c;
}

void Config::setCurrent(std::shared_ptr<const Config> config) {
    core::bumpEditEpoch();  // hashes that include the config id (Read, colour functions) change
    std::lock_guard lock(currentMutex());
    currentConfig() = std::move(config);
    fallback().clear();
}

std::string Config::fallbackReason() {
    std::lock_guard lock(currentMutex());
    return fallback();
}

std::vector<std::string> Config::colorSpaces() const {
    if (!impl_) return {kLinear, kSrgb};
    std::vector<std::string> out;
#if defined(TC_HAS_COLOR)
    for (int i = 0; i < impl_->config->getNumColorSpaces(); ++i) out.emplace_back(impl_->config->getColorSpaceNameByIndex(i));
#endif
    return out;
}

bool Config::hasColorSpace(const std::string& name) const {
    if (!impl_) return name == kLinear || name == kSrgb || !role(name).empty();
#if defined(TC_HAS_COLOR)
    return impl_->config->getColorSpace(name.c_str()) != nullptr;
#else
    return false;
#endif
}

bool Config::isData(const std::string& name) const {
#if defined(TC_HAS_COLOR)
    if (impl_)
        if (const auto cs = impl_->config->getColorSpace(name.c_str())) return cs->isData();
#endif
    (void)name;
    return false;
}

std::string Config::role(const std::string& name) const {
    if (!impl_) {
        if (name == "scene_linear") return kLinear;
        if (name == "texture_paint" || name == "color_picking" || name == "matte_paint") return kSrgb;
        return {};
    }
#if defined(TC_HAS_COLOR)
    if (!impl_->config->hasRole(name.c_str())) return {};
    if (const auto cs = impl_->config->getColorSpace(name.c_str())) return cs->getName();
#endif
    return {};
}

std::string Config::workingSpace() const {
    const std::string s = role("scene_linear");
    return s.empty() ? std::string(kLinear) : s;
}

std::string Config::autoSpace(bool floatData) const {
    if (floatData) return workingSpace();
    // The 8-bit-image roles, in the order configs use them for sRGB textures (the CG config:
    // texture_paint and color_picking are sRGB Encoded Rec.709; its matte_paint is ACEScct).
    for (const char* r : {"texture_paint", "color_picking", "matte_paint"})
        if (std::string s = role(r); !s.empty()) return s;
    return workingSpace();
}

std::vector<std::string> Config::displays() const {
    if (!impl_) return {kSrgb};
    std::vector<std::string> out;
#if defined(TC_HAS_COLOR)
    for (int i = 0; i < impl_->config->getNumDisplays(); ++i) out.emplace_back(impl_->config->getDisplay(i));
#endif
    return out;
}

std::vector<std::string> Config::views(const std::string& display) const {
    if (!impl_) return display == kSrgb ? std::vector<std::string>{"Standard"} : std::vector<std::string>{};
    std::vector<std::string> out;
#if defined(TC_HAS_COLOR)
    for (int i = 0; i < impl_->config->getNumViews(display.c_str()); ++i) out.emplace_back(impl_->config->getView(display.c_str(), i));
#endif
    return out;
}

std::string Config::defaultDisplay() const {
#if defined(TC_HAS_COLOR)
    if (impl_) return impl_->config->getDefaultDisplay();
#endif
    return kSrgb;
}

std::string Config::defaultView(const std::string& display) const {
#if defined(TC_HAS_COLOR)
    if (impl_) return impl_->config->getDefaultView(display.c_str());
#endif
    return display == kSrgb ? "Standard" : "";
}

namespace {

// The built-in config's names: roles first.
std::string builtinName(const std::string& n) {
    if (n == "scene_linear") return kLinear;
    if (n == "texture_paint" || n == "color_picking" || n == "matte_paint") return kSrgb;
    return n;
}

}  // namespace

Processor Config::processor(const std::string& src, const std::string& dst) const {
    const std::string key = "cs|" + src + "|" + dst;
    {
        std::lock_guard lock(cache_->mutex);
        if (auto it = cache_->processors.find(key); it != cache_->processors.end()) return it->second;
    }
    Processor p;
    if (!impl_) {
        const std::string a = builtinName(src), b = builtinName(dst);
        for (const std::string& n : {a, b})
            if (n != kLinear && n != kSrgb) throw std::runtime_error("no colorspace '" + n + "' in the built-in sRGB config (it has linear and sRGB)");
        if (a != b) {
            auto impl = std::make_shared<Processor::Impl>();
            impl->builtin = a == kSrgb ? Processor::Impl::Builtin::ToLinear : Processor::Impl::Builtin::ToSrgb;
            p = Processor(std::move(impl));
        }
    } else {
#if defined(TC_HAS_COLOR)
        for (const std::string& n : {src, dst})
            if (!impl_->config->getColorSpace(n.c_str()))
                throw std::runtime_error("no colorspace '" + n + "' in the OCIO config " + source_);
        const auto proc = impl_->config->getProcessor(src.c_str(), dst.c_str());
        if (!proc->isNoOp()) {
            auto impl = std::make_shared<Processor::Impl>();
            impl->cpu = proc->getOptimizedCPUProcessor(OCIO::OPTIMIZATION_DEFAULT);
            impl->proc = proc;
            p = Processor(std::move(impl));
        }
#endif
    }
    std::lock_guard lock(cache_->mutex);
    cache_->processors.emplace(key, p);
    return p;
}

Processor Config::displayProcessor(const std::string& display, const std::string& view, bool inverse, const std::string& space) const {
    const std::string key = "dv|" + display + "|" + view + "|" + (inverse ? "inv" : "fwd") + "|" + space;
    {
        std::lock_guard lock(cache_->mutex);
        if (auto it = cache_->processors.find(key); it != cache_->processors.end()) return it->second;
    }
    Processor p;
    if (!impl_) {
        if (display != kSrgb || view != "Standard")
            throw std::runtime_error("no display '" + display + "' / view '" + view + "' in the built-in sRGB config (it has sRGB / Standard)");
        // The display is the sRGB curve from linear: a conversion to or from "sRGB".
        const std::string s = space.empty() ? std::string(kLinear) : space;
        p = inverse ? processor(kSrgb, s) : processor(s, kSrgb);
    } else {
#if defined(TC_HAS_COLOR)
        if (!space.empty() && !impl_->config->getColorSpace(space.c_str()))
            throw std::runtime_error("no colorspace '" + space + "' in the OCIO config " + source_);
        auto t = OCIO::DisplayViewTransform::Create();
        t->setSrc(space.empty() ? OCIO::ROLE_SCENE_LINEAR : space.c_str());
        t->setDisplay(display.c_str());
        t->setView(view.c_str());
        if (inverse) t->setDirection(OCIO::TRANSFORM_DIR_INVERSE);
        try {
            const auto proc = impl_->config->getProcessor(t);
            if (!proc->isNoOp()) {
                auto impl = std::make_shared<Processor::Impl>();
                impl->cpu = proc->getOptimizedCPUProcessor(OCIO::OPTIMIZATION_DEFAULT);
            impl->proc = proc;
                p = Processor(std::move(impl));
            }
        } catch (const OCIO::Exception& e) {
            throw std::runtime_error("display '" + display + "' / view '" + view + "': " + e.what());
        }
#endif
    }
    std::lock_guard lock(cache_->mutex);
    cache_->processors.emplace(key, p);
    return p;
}

std::vector<std::string> Config::looks() const {
    std::vector<std::string> out;
#if defined(TC_HAS_COLOR)
    if (impl_)
        for (int i = 0; i < impl_->config->getNumLooks(); ++i) out.emplace_back(impl_->config->getLookNameByIndex(i));
#endif
    return out;
}

Processor Config::lookProcessor(const std::string& look, bool inverse, const std::string& space) const {
    const std::string key = "look|" + look + "|" + (inverse ? "inv" : "fwd") + "|" + space;
    {
        std::lock_guard lock(cache_->mutex);
        if (auto it = cache_->processors.find(key); it != cache_->processors.end()) return it->second;
    }
    Processor p;
    if (!impl_) throw std::runtime_error("no look '" + look + "': the built-in sRGB config has no looks");
#if defined(TC_HAS_COLOR)
    if (!impl_->config->getLook(look.c_str())) throw std::runtime_error("no look '" + look + "' in the OCIO config " + source_);
    if (!space.empty() && !impl_->config->getColorSpace(space.c_str()))
        throw std::runtime_error("no colorspace '" + space + "' in the OCIO config " + source_);
    const char* s = space.empty() ? OCIO::ROLE_SCENE_LINEAR : space.c_str();
    auto t = OCIO::LookTransform::Create();
    t->setSrc(s);
    t->setDst(s);
    t->setLooks(look.c_str());
    if (inverse) t->setDirection(OCIO::TRANSFORM_DIR_INVERSE);
    try {
        const auto proc = impl_->config->getProcessor(t);
        if (!proc->isNoOp()) {
            auto impl = std::make_shared<Processor::Impl>();
            impl->cpu = proc->getOptimizedCPUProcessor(OCIO::OPTIMIZATION_DEFAULT);
            impl->proc = proc;
            p = Processor(std::move(impl));
        }
    } catch (const OCIO::Exception& e) {
        throw std::runtime_error("look '" + look + "': " + e.what());
    }
#endif
    std::lock_guard lock(cache_->mutex);
    cache_->processors.emplace(key, p);
    return p;
}

namespace {

using M3 = std::array<double, 9>;
M3 mul(const M3& a, const M3& b) {
    M3 r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) r[i * 3 + j] += a[i * 3 + k] * b[k * 3 + j];
    return r;
}
M3 inverse(const M3& m) {
    const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    const double A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const double det = a * A + b * B + c * C;
    if (det == 0.0) throw std::runtime_error("a colour matrix isn't invertible");
    return {A / det, -(b * i - c * h) / det, (b * f - c * e) / det, B / det, (a * i - c * g) / det, -(a * f - c * d) / det,
            C / det, -(a * h - b * g) / det, (a * e - b * d) / det};
}
// Primaries (x, y of r, g, b) and white -> RGB to XYZ (white has Y = 1).
M3 rgbToXyz(const double xy[8]) {
    auto XYZ = [](double x, double y) { return std::array<double, 3>{x / y, 1.0, (1.0 - x - y) / y}; };
    const auto r = XYZ(xy[0], xy[1]), g = XYZ(xy[2], xy[3]), b = XYZ(xy[4], xy[5]), w = XYZ(xy[6], xy[7]);
    const M3 P{r[0], g[0], b[0], r[1], g[1], b[1], r[2], g[2], b[2]};
    const M3 Pi = inverse(P);
    const double s[3] = {Pi[0] * w[0] + Pi[1] * w[1] + Pi[2] * w[2], Pi[3] * w[0] + Pi[4] * w[1] + Pi[5] * w[2],
                         Pi[6] * w[0] + Pi[7] * w[1] + Pi[8] * w[2]};
    M3 m{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) m[i * 3 + j] = P[i * 3 + j] * s[j];
    return m;
}
constexpr double kRec709[8] = {0.64, 0.33, 0.30, 0.60, 0.15, 0.06, 0.3127, 0.3290};
constexpr double kAp0[8] = {0.7347, 0.2653, 0.0, 1.0, 0.0001, -0.0770, 0.32168, 0.33767};
// Bradford adaptation from white (x1, y1) to (x2, y2).
M3 bradford(double x1, double y1, double x2, double y2) {
    const M3 B{0.8951, 0.2664, -0.1614, -0.7502, 1.7135, 0.0367, 0.0389, -0.0685, 1.0296};
    auto cone = [&](double x, double y) {
        const double X = x / y, Z = (1.0 - x - y) / y;
        return std::array<double, 3>{B[0] * X + B[1] + B[2] * Z, B[3] * X + B[4] + B[5] * Z, B[6] * X + B[7] + B[8] * Z};
    };
    const auto s = cone(x1, y1), d = cone(x2, y2);
    const M3 D{d[0] / s[0], 0, 0, 0, d[1] / s[1], 0, 0, 0, d[2] / s[2]};
    return mul(inverse(B), mul(D, B));
}

}  // namespace

const Config::XyzMatrices& Config::xyz() const {
    std::lock_guard lock(cache_->mutex);
    if (cache_->xyz) return *cache_->xyz;
    auto m = std::make_unique<XyzMatrices>();
    const M3 rec709 = rgbToXyz(kRec709);
    m->toXyz = rec709;
    m->note = "linear Rec.709 (the built-in config's working space)";
#if defined(TC_HAS_COLOR)
    if (impl_) {
        m->note = "assumed linear Rec.709 (the config has no aces_interchange role or linear Rec.709 colorspace)";
        // The working space -> `target` as a matrix, by sending the unit vectors through (and a
        // check that it is linear).
        auto probe = [&](const std::string& target, M3& out) {
            try {
                const auto proc = impl_->config->getProcessor(OCIO::ROLE_SCENE_LINEAR, target.c_str())->getDefaultCPUProcessor();
                float v[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0.5f, 0.25f, 0.125f}};
                for (auto& p : v) proc->applyRGB(p);
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) out[i * 3 + j] = v[j][i];
                for (int i = 0; i < 3; ++i) {
                    const double lin = out[i * 3] * 0.5 + out[i * 3 + 1] * 0.25 + out[i * 3 + 2] * 0.125;
                    if (std::fabs(lin - v[3][i]) > 1e-4 * std::max(1.0, std::fabs(lin))) return false;
                }
                return true;
            } catch (const std::exception&) {
                return false;
            }
        };
        M3 w{};
        const char* interchange = impl_->config->hasRole("aces_interchange") ? impl_->config->getColorSpace("aces_interchange")->getName() : nullptr;
        if (interchange && probe(interchange, w)) {
            m->toXyz = mul(bradford(kAp0[6], kAp0[7], kRec709[6], kRec709[7]), mul(rgbToXyz(kAp0), w));
            m->note = std::string("through the aces_interchange role (") + interchange + ", AP0, Bradford D60 -> D65)";
        } else {
            for (const char* name : {"Linear Rec.709 (sRGB)", "lin_rec709", "Utility - Linear - sRGB", "linear"})
                if (impl_->config->getColorSpace(name) && probe(name, w)) {
                    m->toXyz = mul(rec709, w);
                    m->note = std::string("through ") + name;
                    break;
                }
        }
    }
#endif
    m->fromXyz = inverse(m->toXyz);
    cache_->xyz = std::move(m);
    return *cache_->xyz;
}

}  // namespace tc::color
