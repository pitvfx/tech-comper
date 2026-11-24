// tc-sample: build a demo graph (Constant -> Multiply -> Translate) from flags and read pixels
// from it through the tiled, cached evaluator. Prints values plus cold/warm timings.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/nodes/constant.h"
#include "tc/nodes/multiply.h"
#include "tc/nodes/translate.h"
#include "tc/render/evaluator.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#endif

namespace {

constexpr const char* kUsage = R"(usage: tc-sample [options] <x> <y> [channel]
       tc-sample [options] --region X1,Y1,X2,Y2

Reads pixels from the demo graph  <source> -> Multiply -> Translate  through the
tiled, cached evaluator (the same path as Evaluator::sample / readRegion).
<source> is a Read of --read PATH, otherwise a Constant.
Coordinates are Nuke style: origin bottom-left of the format, y up.

options:
  --read PATH           Read an image file (EXR, TIFF, PNG, JPEG, ... via OIIO).
                        Frame patterns: plate.####.exr, plate.%04d.exr
  --format W,H          Constant format                  (default 1920,1080)
  --color R,G,B,A       Constant colour                  (default 0.18,0.18,0.18,1)
  --gain G              Multiply gain; 1 = identity      (default 1)
  --translate DX,DY     Integer translation; 0,0 = identity (default 0,0)
  --frame F             Frame number (part of the cache key) (default 1)
  --region X1,Y1,X2,Y2  Print min/max/mean per channel over a half-open region
  --repeat N            Read N times to compare cold vs cached (default 2)
  --threads N           Render threads; 0 = all logical CPUs (default 0)
  -h, --help            Show this help
)";

template <class T, std::size_t N>
bool parseList(const char* text, std::array<T, N>& out) {
    const char* p = text;
    for (std::size_t i = 0; i < N; ++i) {
        char* end = nullptr;
        if constexpr (std::is_integral_v<T>)
            out[i] = static_cast<T>(std::strtol(p, &end, 10));
        else
            out[i] = std::strtof(p, &end);
        if (end == p) return false;
        p = end;
        if (i + 1 < N) {
            if (*p != ',') return false;
            ++p;
        }
    }
    return *p == '\0';
}

int fail(const char* fmt, const char* arg = "") {
    std::fprintf(stderr, "tc-sample: ");
    std::fprintf(stderr, fmt, arg);
    std::fprintf(stderr, "\n\n%s", kUsage);
    return 2;
}

struct Options {
    std::array<int, 2> format{1920, 1080};
    std::array<float, 4> color{0.18f, 0.18f, 0.18f, 1.0f};
    std::array<float, 1> gain{1.0f};
    std::array<int, 2> translate{0, 0};
    std::array<float, 1> frame{1.0f};
    std::array<int, 4> region{};
    bool hasRegion = false;
    std::array<int, 1> repeat{2};
    std::array<int, 1> threads{0};
    const char* read = nullptr;
    std::vector<const char*> positional;
};

}  // namespace

int main(int argc, char** argv) {
    using tc::core::Box2i;
    Options o;

    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto value = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        auto opt = [&](const char* name, auto& dst) -> int {
            const char* v = value();
            if (!v) return fail("missing value for %s", name);
            if (!parseList(v, dst)) return fail("bad value for %s", name);
            return 0;
        };
        int err = 0;
        if (!std::strcmp(a, "-h") || !std::strcmp(a, "--help")) {
            std::printf("%s", kUsage);
            return 0;
        } else if (!std::strcmp(a, "--format")) err = opt(a, o.format);
        else if (!std::strcmp(a, "--color")) err = opt(a, o.color);
        else if (!std::strcmp(a, "--gain")) err = opt(a, o.gain);
        else if (!std::strcmp(a, "--translate")) err = opt(a, o.translate);
        else if (!std::strcmp(a, "--frame")) err = opt(a, o.frame);
        else if (!std::strcmp(a, "--repeat")) err = opt(a, o.repeat);
        else if (!std::strcmp(a, "--threads")) err = opt(a, o.threads);
        else if (!std::strcmp(a, "--region")) { err = opt(a, o.region); o.hasRegion = true; }
        else if (!std::strcmp(a, "--read")) {
            o.read = value();
            if (!o.read) return fail("missing value for --read");
        }
        else if (a[0] == '-' && a[1] == '-') return fail("unknown option %s", a);
        else o.positional.push_back(a);
        if (err) return err;
    }

    // --- Request region ---
    Box2i roi;
    const char* channelFilter = nullptr;
    if (o.hasRegion) {
        if (!o.positional.empty()) return fail("--region takes no positional arguments");
        roi = {o.region[0], o.region[1], o.region[2], o.region[3]};
        if (roi.empty()) return fail("--region is empty (need X1<X2, Y1<Y2)");
    } else {
        if (o.positional.size() < 2 || o.positional.size() > 3) return fail("expected <x> <y> [channel]");
        std::array<int, 1> x{}, y{};
        if (!parseList(o.positional[0], x) || !parseList(o.positional[1], y))
            return fail("x and y must be integers");
        roi = {x[0], y[0], x[0] + 1, y[0] + 1};
        if (o.positional.size() == 3) channelFilter = o.positional[2];
    }
    if (o.format[0] <= 0 || o.format[1] <= 0) return fail("--format must be positive");
    if (o.repeat[0] < 1) return fail("--repeat must be >= 1");

    // --- Graph ---
    const tc::graph::RenderContext ctx{o.frame[0]};
    tc::graph::Graph g;
    const tc::graph::Node* source = nullptr;
    char sourceDesc[512];

    if (o.read) {
#ifdef TC_HAVE_IO
        auto& read = g.create<tc::io::Read>(o.read);
        const auto hdr = read.header(ctx.frame);
        if (!hdr->error.empty()) {
            std::fprintf(stderr, "tc-sample: %s\n", hdr->error.c_str());
            return 1;
        }
        std::snprintf(sourceDesc, sizeof sourceDesc, "Read %s (format %dx%d)", hdr->path.c_str(), hdr->format.width(),
                      hdr->format.height());
        source = &read;
#else
        return fail("built without TC_ENABLE_IO; --read is unavailable");
#endif
    } else {
        source = &g.create<tc::nodes::Constant>(Box2i{0, 0, o.format[0], o.format[1]}, o.color);
        std::snprintf(sourceDesc, sizeof sourceDesc, "Constant %dx%d (%g,%g,%g,%g)", o.format[0], o.format[1],
                      o.color[0], o.color[1], o.color[2], o.color[3]);
    }

    auto& multiply = g.create<tc::nodes::Multiply>(o.gain[0]);
    auto& translate = g.create<tc::nodes::Translate>(o.translate[0], o.translate[1]);
    multiply.setInput(0, source);
    translate.setInput(0, &multiply);

    const Box2i rod = translate.getRegionOfDefinition(ctx);
    const tc::image::ChannelSet channels = translate.getChannels(ctx);
    if (channelFilter && !channels.contains(channelFilter)) {
        std::fprintf(stderr, "tc-sample: unknown channel '%s'. Available:", channelFilter);
        for (const auto& c : channels) std::fprintf(stderr, " %s", c.c_str());
        std::fprintf(stderr, "\n");
        return 1;
    }

    std::printf("graph   %s -> Multiply x%g%s -> Translate (%d,%d)%s\n", sourceDesc, o.gain[0],
                multiply.isIdentity(ctx) ? " [identity]" : "", o.translate[0], o.translate[1],
                translate.isIdentity(ctx) ? " [identity]" : "");
    std::printf("chans  ");
    for (const auto& c : channels) std::printf(" %s", c.c_str());
    std::printf("\n");
    std::printf("RoD     [%d,%d) x [%d,%d)   frame %g\n", rod.x1, rod.x2, rod.y1, rod.y2, o.frame[0]);
    std::printf("request [%d,%d) x [%d,%d)   %lld px%s\n\n", roi.x1, roi.x2, roi.y1, roi.y2,
                static_cast<long long>(roi.area()), roi.intersect(rod).empty() ? "   (outside RoD -> zeros)" : "");

    // --- Evaluate, repeatedly, to show cache effect ---
    tc::render::TileCache cache(std::size_t{1} << 30);
    if (o.threads[0] < 0) return fail("--threads must be >= 0");
    tc::render::Evaluator ev(cache, {o.threads[0]});
    std::printf("threads %d\n", ev.threads());
    tc::image::ImageBuffer result;
    for (int r = 0; r < o.repeat[0]; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        result = ev.readRegion(&translate, ctx, roi);
        const std::chrono::duration<double, std::milli> ms = std::chrono::steady_clock::now() - t0;
        std::printf("read %d  %9.3f ms   cache: %zu tiles, %.1f MB%s\n", r + 1, ms.count(), cache.size(),
                    double(cache.bytesUsed()) / (1 << 20), r == 0 ? "  (cold)" : "  (cached)");
    }
    std::printf("\n");

    // --- Output (result channels == `channels`, same order) ---
    if (!o.hasRegion) {
        for (int c = 0; c < result.channelCount(); ++c) {
            const std::string& name = channels[static_cast<std::size_t>(c)];
            if (channelFilter && name != channelFilter) continue;
            std::printf("%-12s %g\n", name.c_str(), result.at(c, roi.x1, roi.y1));
        }
        return 0;
    }

    std::printf("%-12s %12s %12s %12s\n", "channel", "min", "max", "mean");
    for (int c = 0; c < result.channelCount(); ++c) {
        float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
        double sum = 0.0;
        for (int y = roi.y1; y < roi.y2; ++y) {
            const float* row = result.row(c, y);
            for (int x = 0; x < roi.width(); ++x) {
                lo = std::min(lo, row[x]);
                hi = std::max(hi, row[x]);
                sum += row[x];
            }
        }
        std::printf("%-12s %12g %12g %12g\n", channels[static_cast<std::size_t>(c)].c_str(), lo, hi,
                    sum / double(roi.area()));
    }
    return 0;
}
