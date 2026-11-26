#include "tc/color/color.h"

#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <stdexcept>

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

struct Processor::Impl {
    enum class Builtin { None, ToLinear, ToSrgb } builtin = Builtin::None;
#if defined(TC_HAS_COLOR)
    OCIO::ConstCPUProcessorRcPtr cpu;
#endif
};

void Processor::apply(float* r, float* g, float* b, std::size_t n) const {
    if (!impl_ || n == 0) return;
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

struct Config::Impl {
#if defined(TC_HAS_COLOR)
    OCIO::ConstConfigRcPtr config;
#endif
};

struct Config::Cache {
    std::mutex mutex;
    std::map<std::string, Processor> processors;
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
            p = Processor(std::move(impl));
        }
#endif
    }
    std::lock_guard lock(cache_->mutex);
    cache_->processors.emplace(key, p);
    return p;
}

Processor Config::displayProcessor(const std::string& display, const std::string& view) const {
    const std::string key = "dv|" + display + "|" + view;
    {
        std::lock_guard lock(cache_->mutex);
        if (auto it = cache_->processors.find(key); it != cache_->processors.end()) return it->second;
    }
    Processor p;
    if (!impl_) {
        if (display != kSrgb || view != "Standard")
            throw std::runtime_error("no display '" + display + "' / view '" + view + "' in the built-in sRGB config (it has sRGB / Standard)");
        auto impl = std::make_shared<Processor::Impl>();
        impl->builtin = Processor::Impl::Builtin::ToSrgb;
        p = Processor(std::move(impl));
    } else {
#if defined(TC_HAS_COLOR)
        auto t = OCIO::DisplayViewTransform::Create();
        t->setSrc(OCIO::ROLE_SCENE_LINEAR);
        t->setDisplay(display.c_str());
        t->setView(view.c_str());
        try {
            const auto proc = impl_->config->getProcessor(t);
            if (!proc->isNoOp()) {
                auto impl = std::make_shared<Processor::Impl>();
                impl->cpu = proc->getOptimizedCPUProcessor(OCIO::OPTIMIZATION_DEFAULT);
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

}  // namespace tc::color
