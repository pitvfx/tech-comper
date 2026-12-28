// tc-sample: run a script (Script node) on an optional Read, from flags, and read pixels
// through the tiled, cached evaluator. Prints values plus cold/warm timings.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

#include "tc/graph/graph.h"
#include "tc/graph/measure.h"
#include "tc/nodes/script.h"
#include "tc/render/evaluator.h"
#ifdef TC_HAVE_IO
#include "tc/io/read.h"
#endif

namespace {

constexpr const char* kUsage = R"(usage: tc-sample [options] <x> <y> [channel]
       tc-sample [options] --region X1,Y1,X2,Y2

Runs a script on   [Read] -> Script   and reads pixels through the tiled,
cached evaluator (the same path as Evaluator::sample / readRegion).
Coordinates are Nuke style: origin bottom-left of the format, y up.

options:
  --read PATH           The script's first input: an image file (EXR, TIFF, PNG, JPEG, ... via OIIO).
                        Frame patterns: plate.####.exr, plate.%04d.exr
  --expr SCRIPT         The script (default: input src; out = src(x, y); with --read,
                        else a grey)
  --expr-file PATH      The script, from a file
  --format W,H          The image without --read             (default 1920,1080)
  --param NAME=V[,V..]  Set a param (knob) to a constant
  --key NAME@F=V[,V..]  Key a param at frame F (repeat for more keys)
  --interp MODE         Interpolation of keys: smooth, linear, constant (default smooth)
  --frame F             Frame number (part of the cache key) (default 1)
  --region X1,Y1,X2,Y2  Print min/max/mean per channel over a half-open region
  --repeat N            Read N times to compare cold vs cached (default 2)
  --threads N           Render threads; 0 = all logical CPUs (default 0)
  -h, --help            Show this help

example:
  tc-sample --expr 'param float gain = 1.0; out = vec4(0.18) * gain;' \
            --key gain@1=1 --key gain@11=3 --interp linear --frame 6 100 100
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

// "1.5,2,-3" -> numbers; false on anything else.
bool parseNumbers(const char* text, std::vector<double>& out) {
    out.clear();
    const char* p = text;
    for (;;) {
        char* end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p) return false;
        out.push_back(v);
        p = end;
        if (*p == '\0') return true;
        if (*p != ',') return false;
        ++p;
    }
}

int fail(const char* fmt, const char* arg = "") {
    std::fprintf(stderr, "tc-sample: ");
    std::fprintf(stderr, fmt, arg);
    std::fprintf(stderr, "\n\n%s", kUsage);
    return 2;
}

struct ParamSet {
    std::string name;
    std::string text;  // the value as written: a colorspace param takes it as a name
    bool key = false;
    double frame = 0.0;
    std::vector<double> values;
};

struct Options {
    std::array<int, 2> format{1920, 1080};
    std::array<float, 1> frame{1.0f};
    std::array<int, 4> region{};
    bool hasRegion = false;
    std::array<int, 1> repeat{2};
    std::array<int, 1> threads{0};
    const char* read = nullptr;
    std::string script;
    bool hasScript = false;
    tc::graph::Interp interp = tc::graph::Interp::Smooth;
    std::vector<ParamSet> params;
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
        else if (!std::strcmp(a, "--frame")) err = opt(a, o.frame);
        else if (!std::strcmp(a, "--repeat")) err = opt(a, o.repeat);
        else if (!std::strcmp(a, "--threads")) err = opt(a, o.threads);
        else if (!std::strcmp(a, "--region")) { err = opt(a, o.region); o.hasRegion = true; }
        else if (!std::strcmp(a, "--read")) {
            o.read = value();
            if (!o.read) return fail("missing value for --read");
        } else if (!std::strcmp(a, "--expr")) {
            const char* v = value();
            if (!v) return fail("missing value for --expr");
            o.script = v;
            o.hasScript = true;
        } else if (!std::strcmp(a, "--expr-file")) {
            const char* v = value();
            if (!v) return fail("missing value for --expr-file");
            std::ifstream f(v);
            if (!f) return fail("can't read %s", v);
            std::stringstream ss;
            ss << f.rdbuf();
            o.script = ss.str();
            o.hasScript = true;
        } else if (!std::strcmp(a, "--interp")) {
            const char* v = value();
            if (!v) return fail("missing value for --interp");
            if (!std::strcmp(v, "smooth")) o.interp = tc::graph::Interp::Smooth;
            else if (!std::strcmp(v, "linear")) o.interp = tc::graph::Interp::Linear;
            else if (!std::strcmp(v, "constant")) o.interp = tc::graph::Interp::Constant;
            else return fail("--interp takes smooth, linear or constant, not %s", v);
        } else if (!std::strcmp(a, "--param") || !std::strcmp(a, "--key")) {
            const bool key = a[2] == 'k';
            const char* v = value();
            if (!v) return fail("missing value for %s", a);
            const char* eq = std::strchr(v, '=');
            if (!eq) return fail("expected NAME=V[,V...] or NAME@F=V[,V...], got %s", v);
            ParamSet p;
            p.key = key;
            std::string lhs(v, eq);
            if (key) {
                const auto at = lhs.find('@');
                if (at == std::string::npos) return fail("--key needs NAME@FRAME=..., got %s", v);
                char* end = nullptr;
                p.frame = std::strtod(lhs.c_str() + at + 1, &end);
                if (end == lhs.c_str() + at + 1 || *end) return fail("bad frame in %s", v);
                lhs.resize(at);
            }
            p.name = lhs;
            p.text = eq + 1;
            if (!parseNumbers(eq + 1, p.values) && p.key) return fail("bad values in %s", v);
            o.params.push_back(std::move(p));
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
    char sourceDesc[512] = "";

    if (o.read) {
#ifdef TC_HAVE_IO
        auto& read = g.create<tc::io::Read>(o.read);
        const auto hdr = read.header(ctx.frame);
        if (!hdr->error.empty()) {
            std::fprintf(stderr, "tc-sample: %s\n", hdr->error.c_str());
            return 1;
        }
        std::snprintf(sourceDesc, sizeof sourceDesc, "Read %s (format %dx%d) -> ", hdr->path.c_str(), hdr->format.width(),
                      hdr->format.height());
        source = &read;
#else
        return fail("built without TC_ENABLE_IO; --read is unavailable");
#endif
    }
    if (!o.hasScript) o.script = o.read ? "input src;\nout = src(x, y);" : "out = vec4(0.18, 0.18, 0.18, 1.0);";

    auto& expr = g.create<tc::nodes::Script>();
    expr.setFormat(Box2i{0, 0, o.format[0], o.format[1]});
    const auto& diags = expr.setSource(o.script);
    for (const auto& d : diags)
        std::fprintf(stderr, "%d:%d: %s: %s\n", d.line, d.column,
                     d.severity == tc::expr::Diagnostic::Severity::Error ? "error" : "warning", d.message.c_str());
    if (!expr.ok()) return 1;
    if (source) {
        if (expr.inputCount() == 0) {
            std::fprintf(stderr, "tc-sample: the script declares no input to read %s into; add one, e.g. 'input src;'\n", o.read);
            return 1;
        }
        expr.setInput(0, source);  // --read feeds the first declared input
    }
    try {
        for (const ParamSet& p : o.params) {
            if (const tc::graph::Knob* k = expr.knob(p.name); k && k->kind() == tc::graph::KnobKind::Text && !p.key) {
                expr.setParamText(p.name, p.text);  // a colorspace param: --param src=ACEScg
                continue;
            }
            if (p.key) expr.setParamKey(p.name, p.frame, p.values, o.interp);
            else expr.setParam(p.name, p.values);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "tc-sample: %s\n", e.what());
        return 1;
    }

    const Box2i rod = expr.getRegionOfDefinition(ctx);
    const tc::image::ChannelSet channels = expr.getChannels(ctx);
    if (channelFilter && !channels.contains(channelFilter)) {
        std::fprintf(stderr, "tc-sample: unknown channel '%s'. Available:", channelFilter);
        for (const auto& c : channels) std::fprintf(stderr, " %s", c.c_str());
        std::fprintf(stderr, "\n");
        return 1;
    }

    std::printf("graph   %sScript (%s)\n", sourceDesc, expr.isScatter() ? "scatter" : "gather");
    for (const auto& k : expr.knobs()) {
        std::printf("param   %s =", k->name().c_str());
        for (int c = 0; c < k->components() && c < 8; ++c) std::printf(" %g", k->value(ctx.frame, c));
        std::printf("%s%s\n", k->components() > 8 ? " ..." : "", k->animated() ? "   (animated)" : "");
    }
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
    // A render that can't be done (a measurement without its file, a colorspace param) throws.
    std::shared_ptr<const tc::graph::MeasureValues> values;
    try {
        for (int r = 0; r < o.repeat[0]; ++r) {
            const auto t0 = std::chrono::steady_clock::now();
            result = ev.readRegion(&expr, ctx, roi);
            const std::chrono::duration<double, std::milli> ms = std::chrono::steady_clock::now() - t0;
            std::printf("read %d  %9.3f ms   cache: %zu tiles, %.1f MB%s\n", r + 1, ms.count(), cache.size(),
                        double(cache.bytesUsed()) / (1 << 20), r == 0 ? "  (cold)" : "  (cached)");
        }
        values = ev.measure(expr, ctx);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "tc-sample: %s\n", e.what());
        return 1;
    }
    std::printf("\n");

    // --- What the script measured over its whole image ---
    if (const tc::graph::Measurable* m = expr.measurable()) {
        for (const tc::graph::NodeOutput& out : m->outputs()) {
            std::printf("output  %s =", out.name.c_str());
            for (int c = 0; c < out.components; ++c) std::printf(out.integer ? " %.0f" : " %g", values->at(std::size_t(out.first + c)));
            std::printf("\n");
        }
        std::printf("\n");
    }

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
