// tc-render: run a script (Expression node) on named input files over a frame range and write
// the results, through the tiled, cached, threaded evaluator.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "tc/color/color.h"
#include "tc/graph/graph.h"
#include "tc/io/chan.h"
#include "tc/io/channel_names.h"
#include "tc/io/read.h"
#include "tc/io/write.h"
#include "tc/nodes/expression.h"
#include "tc/scene/scene_file.h"
#include "tc/render/evaluator.h"

namespace {

constexpr const char* kUsage = R"(usage: tc-render --script FILE | --expr SCRIPT  --out PATTERN  [options]
       tc-render --scene FILE.tcs [--node NAME]  [--out PATTERN]  [options]

Runs a script on its inputs for each frame and writes the result (all its channels, or
--channels) to PATTERN, e.g. out.####.exr. Inputs are the names the script declares
(`input plate;`); each one is given a file with --input (optional inputs may be left out;
an input array, `input plates[];`, takes one --input plates=PATH per element, in order).

A scene's Write nodes write with their own path, frames, channels and settings; --out,
--frames, --channels and --half override them.

options:
  --scene FILE            A scene saved by the app (.tcs), with its files and knobs. Without
                          --node and --out it renders every Write node in the scene; otherwise
                          --node NAME (default: the node the scene's viewer showed)
  --node NAME             The Write or Expression to render from --scene (a name, or the
                          node's id as the scene file saves it: 16 hex digits)
  --script FILE           The script, from a file (e.g. myscript.tcx)
  --expr SCRIPT           The script, inline
  --input NAME=PATH       A file for the script's input NAME (frame patterns: plate.####.exr,
                          plate.%04d.exr). Repeat for each input.
  --out PATTERN           Where to write: out.####.exr (EXR keeps every channel as float)
  --ocio PATH             The OCIO config (a file or ocio://...; default the scene's, else $OCIO, else OCIO's
                          built-in CG config)
  --input-colorspace NAME=SPACE
                          The colorspace of input NAME's files (default automatic: float files
                          are the working space, 8/16-bit files sRGB)
  --out-colorspace SPACE  The colorspace to write --out in (default automatic: as it is for
                          EXR/TIFF, sRGB for 8/16-bit formats)
  --frames A[-B]          Frame or range                               (default 1)
  --param NAME=V[,V..]    Set a param (knob) to a constant
  --key NAME@F=V[,V..]    Key a param at frame F (repeat for more keys)
  --keys-file NAMES=PATH  Keys from a column file (frame, then values; '#' comments; Nuke .chan
                          exports work): the values go to the listed params in order, as many
                          as each has components, e.g. camPos,camRot,focal=shot.chan; a camera
                          param takes tx ty tz rx ry rz, and focal if there is one more column
  --interp MODE           Interpolation of keys: smooth, linear, constant (default smooth)
  --format W,H            The image size for scripts without inputs; with inputs, the first
                          input's file format is used (and written as the display window)
  --channels A,B,...      Channels to write (default: all), e.g. rgba.red,rgba.green,depth.Z
  --half                  Write 16-bit half floats instead of 32-bit
  --frame-window A,B      Frames relative to the current one that computed-frame reads may use
  --threads N             Render threads; 0 = all logical CPUs        (default 0)
  --cache-mb N            Tile cache budget in MB                      (default 4096)
  -h, --help              Show this help

example:
  tc-render --script grade.tcx --input plate=/shots/a/plate.####.exr --param gain=1.5 \
            --frames 1001-1010 --out /tmp/graded.####.exr
)";

int fail(const std::string& msg) {
    std::fprintf(stderr, "tc-render: %s\n\n%s", msg.c_str(), kUsage);
    return 2;
}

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

std::vector<std::string> splitComma(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string item; std::getline(ss, item, ',');)
        if (!item.empty()) out.push_back(item);
    return out;
}

struct KeysFile {
    std::vector<std::string> params;
    std::string path;
};

struct ParamSet {
    std::string name;
    std::string text;  // the value as written: a colorspace param takes it as a name
    bool key = false;
    double frame = 0.0;
    std::vector<double> values;
};

}  // namespace

int main(int argc, char** argv) {
    using tc::core::Box2i;
    std::string script, scriptName = "<--expr>", outPattern, scenePath, nodeName;
    std::vector<std::pair<std::string, std::string>> inputs;
    std::vector<ParamSet> params;
    std::vector<KeysFile> keyFiles;
    tc::graph::Interp interp = tc::graph::Interp::Smooth;
    int first = 1, last = 1, threads = 0, cacheMb = 4096;
    Box2i format;
    bool haveWindow = false;
    int windowA = 0, windowB = 0;
    tc::io::WriteOptions writeOptions;
    bool haveFrames = false, haveChannels = false, haveOutColorspace = false;
    std::string ocioPath;
    std::vector<std::pair<std::string, std::string>> inputColorspaces;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "-h" || a == "--help") {
            std::printf("%s", kUsage);
            return 0;
        }
        if (a == "--half") {
            writeOptions.half = true;
            continue;
        }
        const char* v = value();
        if (!v) return fail("missing value for " + a);
        const std::string sv = v;
        if (a == "--script") {
            std::ifstream f(v);
            if (!f) return fail("can't read " + sv);
            std::stringstream ss;
            ss << f.rdbuf();
            script = ss.str();
            scriptName = sv;
        } else if (a == "--expr") {
            script = sv;
        } else if (a == "--scene") {
            scenePath = sv;
        } else if (a == "--node") {
            nodeName = sv;
        } else if (a == "--input") {
            const auto eq = sv.find('=');
            if (eq == std::string::npos || eq == 0) return fail("--input takes NAME=PATH, got " + sv);
            inputs.emplace_back(sv.substr(0, eq), sv.substr(eq + 1));
        } else if (a == "--out") {
            outPattern = sv;
        } else if (a == "--ocio") {
            ocioPath = sv;
        } else if (a == "--input-colorspace") {
            const auto eq = sv.find('=');
            if (eq == std::string::npos || eq == 0) return fail("--input-colorspace takes NAME=SPACE, got " + sv);
            inputColorspaces.emplace_back(sv.substr(0, eq), sv.substr(eq + 1));
        } else if (a == "--out-colorspace") {
            writeOptions.colorspace = sv;
            haveOutColorspace = true;
        } else if (a == "--frames") {
            haveFrames = true;
            const auto dash = sv.find('-', 1);  // a leading '-' is a negative frame
            char* end = nullptr;
            first = int(std::strtol(sv.c_str(), &end, 10));
            if (dash == std::string::npos) {
                if (*end) return fail("bad --frames " + sv);
                last = first;
            } else {
                last = int(std::strtol(sv.c_str() + dash + 1, &end, 10));
                if (*end || last < first) return fail("bad --frames " + sv + " (want A-B with A <= B)");
            }
        } else if (a == "--param" || a == "--key") {
            const auto eq = sv.find('=');
            if (eq == std::string::npos) return fail("expected NAME=V[,V...] or NAME@F=V[,V...], got " + sv);
            ParamSet p;
            p.key = a == "--key";
            std::string lhs = sv.substr(0, eq);
            if (p.key) {
                const auto at = lhs.find('@');
                if (at == std::string::npos) return fail("--key needs NAME@FRAME=..., got " + sv);
                char* end = nullptr;
                p.frame = std::strtod(lhs.c_str() + at + 1, &end);
                if (end == lhs.c_str() + at + 1 || *end) return fail("bad frame in " + sv);
                lhs.resize(at);
            }
            p.name = lhs;
            p.text = sv.c_str() + eq + 1;
            if (!parseNumbers(sv.c_str() + eq + 1, p.values) && p.key) return fail("bad values in " + sv);
            params.push_back(std::move(p));
        } else if (a == "--keys-file") {
            const auto eq = sv.find('=');
            if (eq == std::string::npos || eq == 0) return fail("--keys-file takes NAME[,NAME...]=PATH, got " + sv);
            keyFiles.push_back({splitComma(sv.substr(0, eq)), sv.substr(eq + 1)});
        } else if (a == "--interp") {
            if (sv == "smooth") interp = tc::graph::Interp::Smooth;
            else if (sv == "linear") interp = tc::graph::Interp::Linear;
            else if (sv == "constant") interp = tc::graph::Interp::Constant;
            else return fail("--interp takes smooth, linear or constant, not " + sv);
        } else if (a == "--format") {
            std::vector<double> wh;
            if (!parseNumbers(v, wh) || wh.size() != 2 || wh[0] < 1 || wh[1] < 1) return fail("--format takes W,H");
            format = {0, 0, int(wh[0]), int(wh[1])};
        } else if (a == "--channels") {
            writeOptions.channels = splitComma(sv);
            haveChannels = true;
        } else if (a == "--frame-window") {
            std::vector<double> ab;
            if (!parseNumbers(v, ab) || ab.size() != 2) return fail("--frame-window takes A,B");
            haveWindow = true;
            windowA = int(ab[0]);
            windowB = int(ab[1]);
        } else if (a == "--threads") {
            threads = std::atoi(v);
            if (threads < 0) return fail("--threads must be >= 0");
        } else if (a == "--cache-mb") {
            cacheMb = std::atoi(v);
            if (cacheMb < 64) return fail("--cache-mb must be >= 64");
        } else {
            return fail("unknown option " + a);
        }
    }
    if (!scenePath.empty() && (!script.empty() || !inputs.empty()))
        return fail("--scene renders a node of a saved scene: don't combine it with --script, --expr or --input");
    if (scenePath.empty() && script.empty()) return fail("give a script with --script FILE or --expr, or a scene with --scene");
    if (outPattern.empty() && scenePath.empty()) return fail("give an output with --out PATTERN");
    if (!ocioPath.empty()) {
        std::string error;
        auto config = tc::color::Config::load(ocioPath, error);
        if (!config) return fail("--ocio " + ocioPath + ": " + error);
        tc::color::Config::setCurrent(std::move(config));
    }
    auto printConfig = [] {
        const auto config = tc::color::Config::current();
        const std::string why = tc::color::Config::fallbackReason();
        std::printf("colour  %s (working space %s)%s\n", config->source().c_str(), config->workingSpace().c_str(),
                    why.empty() ? "" : (" - " + why).c_str());
    };
    if (scenePath.empty()) printConfig();

    tc::graph::Graph g;
    std::vector<tc::io::Read*> reads;
    tc::nodes::Expression* target = nullptr;
    if (!scenePath.empty()) {
        // --- Graph: a saved scene; render its Writes, or one Expression ---
        const auto loaded = tc::scene::loadFile(scenePath, g);
        if (!loaded.ok) {
            std::fprintf(stderr, "tc-render: %s: %s\n", scenePath.c_str(), loaded.error.c_str());
            return 1;
        }
        for (const std::string& w : loaded.warnings) std::fprintf(stderr, "tc-render: warning: %s: %s\n", scenePath.c_str(), w.c_str());
        // The scene's OCIO config, unless --ocio gave one (it wins). One that can't be loaded
        // stops the render: images in the wrong colours aren't worth writing.
        if (ocioPath.empty() && !g.ocio().empty()) {
            std::string error;
            auto config = tc::scene::sceneConfig(g, scenePath, error);
            if (!config) {
                std::fprintf(stderr, "tc-render: %s: %s\n", scenePath.c_str(), error.c_str());
                return 1;
            }
            tc::color::Config::setCurrent(std::move(config));
        }
        printConfig();
        // --node: a name, or a node id (16 hex digits, as the scene file saves it; kept through renames).
        auto findNode = [&](const std::string& key) -> tc::graph::Node* {
            if (tc::graph::Node* n = g.find(key)) return n;
            return key.size() == 16 ? g.findById(tc::scene::parseId(key)) : nullptr;
        };
        std::vector<tc::io::Write*> writes;
        if (!nodeName.empty()) {
            if (auto* w = dynamic_cast<tc::io::Write*>(findNode(nodeName))) writes.push_back(w);
        } else if (outPattern.empty()) {
            for (tc::graph::Node* n : g.nodes())
                if (auto* w = dynamic_cast<tc::io::Write*>(n)) writes.push_back(w);
            if (writes.empty()) return fail("the scene has no Write nodes: give --node NAME and --out PATTERN");
        }
        if (!writes.empty()) {
            if (!params.empty() || !keyFiles.empty() || haveWindow || format.width() > 0)
                return fail("--param, --key, --keys-file, --frame-window and --format set an Expression; a Write renders the scene as saved");
            for (tc::graph::Node* n : g.nodes())
                if (auto* r = dynamic_cast<tc::io::Read*>(n)) reads.push_back(r);
            // Overrides from the command line.
            for (tc::io::Write* w : writes) {
                if (!outPattern.empty()) w->setPath(outPattern);
                if (haveFrames) w->setFrameRange(first, last);
                if (haveChannels) w->setChannels(writeOptions.channels);
                if (writeOptions.half) w->setHalf(true);
            }
            tc::render::TileCache cache(static_cast<std::size_t>(cacheMb) << 20);
            tc::render::Evaluator ev(cache, {threads});
            const auto start = std::chrono::steady_clock::now();
            int frames = 0;
            for (const tc::io::Write* w : writes) {
                const tc::core::Box2i fmt = w->options(w->firstFrame()).format;
                std::printf("write   %s:%s -> %s   frames %d-%d   format %dx%d   threads %d\n", scenePath.c_str(), w->name().c_str(),
                            w->path().c_str(), w->firstFrame(), w->lastFrame(), fmt.width(), fmt.height(), ev.threads());
                for (int f = w->firstFrame(); f <= w->lastFrame(); ++f) {
                    for (tc::io::Read* r : reads) {
                        const auto hdr = r->header(f);
                        if (!r->path().empty() && !hdr->error.empty())
                            std::fprintf(stderr, "tc-render: warning: frame %d: %s (reads 0)\n", f, hdr->error.c_str());
                    }
                    const auto t0 = std::chrono::steady_clock::now();
                    std::string err;
                    try {
                        err = w->render(ev, f);
                    } catch (const std::exception& e) {
                        err = e.what();
                    }
                    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    if (!err.empty()) {
                        std::fprintf(stderr, "tc-render: frame %d: %s\n", f, err.c_str());
                        return 1;
                    }
                    std::printf("frame %d  %8.1f ms  -> %s\n", f, ms, tc::io::resolveFramePath(w->path(), f).c_str());
                    std::fflush(stdout);
                    ++frames;
                }
            }
            const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            std::printf("done    %d frame(s) in %.2f s\n", frames, total);
            return 0;
        }
        if (outPattern.empty()) return fail("give an output with --out PATTERN");
        const std::string want = nodeName.empty() ? loaded.ui.viewed : nodeName;
        target = dynamic_cast<tc::nodes::Expression*>(findNode(want));
        if (!target) {
            std::string names;
            for (const tc::graph::Node* n : g.nodes())
                if (dynamic_cast<const tc::nodes::Expression*>(n) || dynamic_cast<const tc::io::Write*>(n)) names += (names.empty() ? "" : ", ") + n->name();
            return fail(want.empty() ? "which node? give --node NAME (Writes and Expressions in the scene: " + names + ")"
                                     : "the scene has no Write or Expression named '" + want + "' (it has: " + names + ")");
        }
        for (tc::graph::Node* n : g.nodes())
            if (auto* r = dynamic_cast<tc::io::Read*>(n)) reads.push_back(r);
        scriptName = scenePath + ":" + target->name();
        for (const auto& d : target->diagnostics())
            std::fprintf(stderr, "%s:%d:%d: %s: %s\n", scriptName.c_str(), d.line, d.column,
                         d.severity == tc::expr::Diagnostic::Severity::Error ? "error" : "warning", d.message.c_str());
        if (!target->ok()) return 1;
    } else {
        // --- Graph: one Read per input, the script ---
        target = &g.create<tc::nodes::Expression>();
        const auto& diags = target->setSource(script);
        for (const auto& d : diags)
            std::fprintf(stderr, "%s:%d:%d: %s: %s\n", scriptName.c_str(), d.line, d.column,
                         d.severity == tc::expr::Diagnostic::Severity::Error ? "error" : "warning", d.message.c_str());
        if (!target->ok()) return 1;
    }
    tc::nodes::Expression& expr = *target;
    if (haveWindow) expr.setFrameWindow(windowA, windowB);
    for (const auto& [name, path] : inputs) {
        auto& read = g.create<tc::io::Read>(path);
        for (const auto& [n, space] : inputColorspaces)
            if (n == name) read.setColorspace(space);
        try {
            // An input array's name adds the next element: --input plates=a.exr --input plates=b.exr.
            const auto* array = expr.program() ? expr.program()->inputArray(name) : nullptr;
            if (array) expr.setInput(name + "[" + std::to_string(array->length) + "]", &read);
            else expr.setInput(name, &read);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "tc-render: %s\n", e.what());
            return 1;
        }
        reads.push_back(&read);
    }
    if (const auto missing = expr.missingInputs(); !missing.empty()) {
        std::string names;
        for (const std::string& n : missing) names += (names.empty() ? "'" : ", '") + n + "'";
        std::fprintf(stderr, "tc-render: the script needs %s%s; inputs that may stay unconnected are declared `optional input NAME;`\n",
                     names.c_str(), scenePath.empty() ? " (--input NAME=PATH)" : " connected in the scene");
        return 1;
    }
    try {
        for (const ParamSet& p : params) {
            if (const tc::graph::Knob* k = expr.knob(p.name); k && k->kind() == tc::graph::KnobKind::Text && !p.key) {
                expr.setParamText(p.name, p.text);  // a colorspace param: --param src=ACEScg
                continue;
            }
            if (p.key) expr.setParamKey(p.name, p.frame, p.values, interp);
            else expr.setParam(p.name, p.values);
        }
        for (const KeysFile& kf : keyFiles) {
            tc::io::ChanTable table;
            if (const std::string err = tc::io::readChanFile(kf.path, table); !err.empty()) {
                std::fprintf(stderr, "tc-render: %s\n", err.c_str());
                return 1;
            }
            // How many columns each param takes: its components; a camera takes tx ty tz rx ry rz
            // (a Nuke .chan row), plus focal when the file has one column more (one camera only).
            auto isCamera = [](const tc::graph::Knob& k) { return k.hints().typeName == "camera"; };
            std::vector<std::size_t> width;
            std::size_t need = 0, cameras = 0;
            for (const std::string& name : kf.params) {
                const tc::graph::Knob* k = expr.knob(name);
                if (!k) throw std::invalid_argument("--keys-file: the script has no param '" + name + "'");
                width.push_back(isCamera(*k) ? 6 : static_cast<std::size_t>(k->components()));
                cameras += isCamera(*k) ? 1 : 0;
                need += width.back();
            }
            if (cameras == 1 && table.values.front().size() == need + 1) {
                for (std::size_t i = 0; i < kf.params.size(); ++i)
                    if (isCamera(*expr.knob(kf.params[i]))) ++width[i];
                ++need;
            }
            if (table.values.front().size() != need)
                throw std::invalid_argument("--keys-file " + kf.path + ": the params need " + std::to_string(need) + " values per row, the file has " +
                                            std::to_string(table.values.front().size()));
            for (std::size_t r = 0; r < table.frames.size(); ++r) {
                std::size_t col = 0;
                for (std::size_t p = 0; p < kf.params.size(); ++p) {
                    tc::graph::Knob& k = *expr.knob(kf.params[p]);
                    if (isCamera(k)) {
                        for (std::size_t i = 0; i < width[p]; ++i) k.setKey(table.frames[r], int(i), table.values[r][col + i], interp);
                        expr.notifyChanged();
                    } else {
                        expr.setParamKey(kf.params[p], table.frames[r], std::vector<double>(table.values[r].begin() + std::ptrdiff_t(col),
                                                                                            table.values[r].begin() + std::ptrdiff_t(col + width[p])), interp);
                    }
                    col += width[p];
                }
            }
            std::printf("keys    %zu rows from %s\n", table.frames.size(), kf.path.c_str());
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "tc-render: %s\n", e.what());
        return 1;
    }

    // The image size: --format, else a first-input Read's file format, else the node's own format
    // (scenes keep it), else its image at the first frame.
    if (const auto* read = expr.inputCount() > 0 ? dynamic_cast<const tc::io::Read*>(expr.input(0)) : nullptr) {
        const auto hdr = read->header(first);
        if (!hdr->error.empty()) {
            std::fprintf(stderr, "tc-render: %s\n", hdr->error.c_str());
            return 1;
        }
        if (format.empty()) format = hdr->format;
    }
    if (format.empty()) format = expr.format();
    if (format.empty()) {
        const tc::core::Box2i rod = expr.getRegionOfDefinition(tc::graph::RenderContext{double(first)});
        if (!rod.empty()) format = {0, 0, std::max(rod.x2, 1), std::max(rod.y2, 1)};
    }
    if (format.empty()) return fail("the script has no inputs: give its image size with --format W,H");
    if (expr.format().empty() || !expr.inputCount()) expr.setFormat(format);
    writeOptions.format = format;
    if (!haveOutColorspace) writeOptions.colorspace = tc::io::autoWriteColorspace(outPattern);
    for (const auto& [n, space] : inputColorspaces)
        if (std::none_of(inputs.begin(), inputs.end(), [&](const auto& in) { return in.first == n; }))
            return fail("--input-colorspace " + n + "=" + space + ": no --input " + n);

    // --- Render ---
    tc::render::TileCache cache(static_cast<std::size_t>(cacheMb) << 20);
    tc::render::Evaluator ev(cache, {threads});
    std::printf("script  %s (%s), %d input(s), %d param(s)\n", scriptName.c_str(), expr.isScatter() ? "scatter" : "gather",
                expr.inputCount(), int(expr.knobs().size()));
    std::printf("format  %dx%d   frames %d-%d   threads %d\n", format.width(), format.height(), first, last, ev.threads());
    const auto start = std::chrono::steady_clock::now();
    // Frames one after the other: overlapping frame f + 1's render with frame f's write was
    // measured slower (12 1080p frames, 2 inputs: 3.25 s vs 3.0 s): both use every core.
    for (int f = first; f <= last; ++f) {
        for (tc::io::Read* r : reads) {
            const auto hdr = r->header(f);
            if (!hdr->error.empty()) std::fprintf(stderr, "tc-render: warning: frame %d: %s (reads 0)\n", f, hdr->error.c_str());
        }
        const auto t0 = std::chrono::steady_clock::now();
        std::string err;
        try {
            err = tc::io::writeFrame(ev, expr, f, outPattern, writeOptions);
        } catch (const std::exception& e) {
            err = e.what();
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!err.empty()) {
            std::fprintf(stderr, "tc-render: frame %d: %s\n", f, err.c_str());
            return 1;
        }
        std::printf("frame %d  %8.1f ms  -> %s\n", f, ms, tc::io::resolveFramePath(outPattern, f).c_str());
        std::fflush(stdout);
    }
    const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("done    %d frame(s) in %.2f s\n", last - first + 1, total);
    return 0;
}
