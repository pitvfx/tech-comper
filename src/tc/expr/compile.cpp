#include "tc/expr/compile.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <limits>
#include <mutex>
#include <stdexcept>

#include "tc/expr/camera.h"
#include "tc/expr/circle.h"
#include "tc/expr/lower.h"
#include "tc/image/tile.h"
#include "tc/expr/parser.h"
#include "tc/expr/sema.h"

namespace tc::expr {

namespace {

// A param's default as numbers, from its typed (sema) expression: literals, unary +/-/!,
// conversions and constructors of them. std::nullopt if it uses anything else.
std::optional<std::vector<double>> fold(const Expr& e) {
    auto toKind = [](double v, Scalar k) {
        switch (k) {
        case Scalar::Bool: return v != 0.0 ? 1.0 : 0.0;
        case Scalar::Int:  // as int() in the language: truncate, saturate, NaN -> 0
            if (std::isnan(v)) return 0.0;
            return std::trunc(std::clamp(v, -2147483648.0, 2147483647.0));
        case Scalar::Float: return static_cast<double>(static_cast<float>(v));
        default: return v;
        }
    };
    switch (e.kind) {
    case ExprKind::IntLit: return std::vector<double>{static_cast<double>(e.intValue)};
    case ExprKind::RealLit: return std::vector<double>{toKind(e.realValue, e.type.scalar)};
    case ExprKind::BoolLit: return std::vector<double>{e.boolValue ? 1.0 : 0.0};
    case ExprKind::Unary: {
        auto v = fold(*e.operands[0]);
        if (!v) return std::nullopt;
        for (double& c : *v) {
            if (e.unaryOp == UnaryOp::Not) c = c != 0.0 ? 0.0 : 1.0;
            else if (e.unaryOp == UnaryOp::Neg && e.type.scalar == Scalar::Int)  // wraps, as int arithmetic does
                c = static_cast<double>(static_cast<std::int32_t>(0u - static_cast<std::uint32_t>(static_cast<std::int64_t>(c))));
            else if (e.unaryOp == UnaryOp::Neg) c = -c;
        }
        return v;
    }
    case ExprKind::Convert: {
        auto v = fold(*e.operands[0]);
        if (!v) return std::nullopt;
        if (v->size() == 1 && e.type.components() > 1) {
            const double one = (*v)[0];  // a copy: assign() with a reference into the vector read 0 with libc++
            v->assign(static_cast<std::size_t>(e.type.components()), one);
        }
        for (double& c : *v) c = toKind(c, e.type.scalar);
        return v;
    }
    case ExprKind::Construct: {
        std::vector<double> out;
        for (const Expr* o : e.operands) {
            auto v = fold(*o);
            if (!v) return std::nullopt;
            out.insert(out.end(), v->begin(), v->end());
        }
        for (double& c : out) c = toKind(c, e.type.scalar);
        return out;
    }
    default: return std::nullopt;
    }
}

// Does the code write pixels with write(...) anywhere? Then it is a scatter kernel.
// The script calls write() (also inside a function it defines): it is a scatter.
bool callsWrite(const Ast& ast, const Stmt* s) {
    if (!s) return false;
    if (s->kind == StmtKind::ExprStmt && s->value && s->value->kind == ExprKind::Call && s->value->name == "write") return true;
    if (s->kind == StmtKind::FuncDef) return callsWrite(ast, ast.functions[static_cast<std::size_t>(s->func)].body);
    for (const Stmt* c : s->body)
        if (callsWrite(ast, c)) return true;
    return callsWrite(ast, s->thenStmt) || callsWrite(ast, s->elseStmt) || callsWrite(ast, s->initStmt) || callsWrite(ast, s->stepStmt) ||
           callsWrite(ast, s->loopBody);
}

std::vector<ParamInfo> foldParams(const Ast& ast, int firstUniform, Diagnostics& diags) {
    std::vector<ParamInfo> out;
    int uniform = firstUniform;
    for (std::size_t k = 0; k < ast.params.size(); ++k) {
        const ParamDecl& d = ast.params[k];
        ParamInfo p;  // by name, not position: the struct grows
        p.name = std::string(d.name);
        p.type = d.type;
        p.arrayLength = d.arrayLength;
        p.uniform = uniform;
        p.loc = d.nameLoc;
        p.hasRange = d.hasRange;
        p.rangeLo = d.hasRange ? d.rangeLo : 0.0;
        p.rangeHi = d.hasRange ? d.rangeHi : 1.0;
        p.label = d.label;
        p.color = d.color;
        p.hidden = d.hidden;
        p.tooltip = d.tooltip;
        if (d.choice) {
            p.choices = d.choices;
            p.hasRange = true;  // the slider-less range the panel's menu and Python check against
            p.rangeLo = 0.0;
            p.rangeHi = static_cast<double>(d.choices.size() - 1);
        }
        if (d.camera) {
            p.camera = true;
            p.defaults.assign(kCameraDefaults.begin(), kCameraDefaults.end());
            uniform += static_cast<int>(std::size(kCameraMembers));
            out.push_back(std::move(p));
            continue;
        }
        if (d.circle) {
            p.circle = true;
            p.defaults.assign(kCircleDefaults.begin(), kCircleDefaults.end());
            // circle(center, radius[, rotation]): each a constant (sema typed them); a number fills a vec2.
            if (d.init && d.init->kind == ExprKind::Call) {
                bool ok = d.init->operands.size() >= 2 && d.init->operands.size() <= 3;
                for (std::size_t m = 0; ok && m < d.init->operands.size(); ++m) {
                    auto v = fold(*d.init->operands[m]);
                    const std::size_t want = static_cast<std::size_t>(kCircleMemberSize[m]);
                    if (v && v->size() == 1 && want == 2) v->push_back((*v)[0]);
                    if (!v || v->size() != want) {
                        ok = false;
                        break;
                    }
                    std::copy(v->begin(), v->end(), p.defaults.begin() + kCircleMemberFirst[m]);
                }
                if (!ok)
                    diags.error(d.init->loc, "the default of '" + p.name + "' is circle(center, radius[, rotation]) of constants, "
                                             "like circle(vec2(960, 540), vec2(200), 0.0)");
            }
            uniform += static_cast<int>(std::size(kCircleMembers));
            out.push_back(std::move(p));
            continue;
        }
        if (d.path) {  // a path knob: no uniform, no points by default
            p.path = true;
            p.uniform = -1;
            out.push_back(std::move(p));
            continue;
        }
        if (d.colorspace) {  // a text knob: no uniform
            p.colorspace = true;
            p.display = d.display;
            p.channel = d.channel;
            p.channelFrom = std::string(d.channelFrom);
            p.uniform = -1;
            if (d.init && d.init->kind == ExprKind::StringLit) p.defaultText = d.init->text;
            if (d.channel && p.defaultText.empty()) p.defaultText = "rgba.alpha";
            out.push_back(std::move(p));
            continue;
        }
        ++uniform;
        const std::size_t n = static_cast<std::size_t>(d.type.components()) * static_cast<std::size_t>(std::max(d.arrayLength, 1));
        p.defaults.assign(n, 0.0);
        if (d.init) {
            auto v = fold(*d.init);
            if (!v || v->size() != n)
                diags.error(d.init->loc, "the default of '" + p.name + "' must be a constant: numbers, true/false, or a "
                                         "constructor of them like vec2(1.0, 0.5)");
            else
                p.defaults = std::move(*v);
        }
        if (d.choice) {
            if (!d.choiceDefault.empty() || d.choiceDefaultLoc.line > 0) {
                const auto it = std::find(d.choices.begin(), d.choices.end(), d.choiceDefault);
                if (it == d.choices.end()) {
                    std::string list;
                    for (const std::string& o : d.choices) list += (list.empty() ? "\"" : ", \"") + o + "\"";
                    diags.error(d.choiceDefaultLoc, "\"" + d.choiceDefault + "\" isn't one of the options of '" + p.name + "': " + list);
                } else {
                    p.defaults.assign(1, static_cast<double>(it - d.choices.begin()));
                }
            } else if (p.defaults.size() == 1 && (p.defaults[0] < 0.0 || p.defaults[0] > p.rangeHi)) {
                diags.error(d.init->loc, "the default of '" + p.name + "' is an option's index, 0 to " + std::to_string(d.choices.size() - 1) +
                                             ", or its text in quotes");
            }
        }
        out.push_back(std::move(p));
    }
    return out;
}

}  // namespace

namespace {

// Exact identity of a compiled kernel: the IR is a pure function of the source and the host
// interface. A string, not a hash: a collision would silently run the wrong kernel.
std::string kernelKey(std::string_view source, const HostInterface& host) {
    std::string key = "v3|inputs=";  // the kind and the script's own inputs follow from the source
    for (const std::string& in : host.inputs) key += in + ",";
    for (const auto& [name, length] : host.inputArrayLengths) key += "|array " + name + "=" + std::to_string(length);
    for (const UniformDecl& u : host.uniforms)
        key += "|" + u.name + ":" + typeName(u.type) + "[" + std::to_string(u.arrayLength) + "]";
    key += "|";
    key += source;
    return key;
}

}  // namespace

// The most local array memory a kernel may use per pixel (see compile()).
constexpr std::size_t kMaxLocalArrayBytes = 256 * 1024;

CompileResult compile(std::string_view source, const HostInterface& host, const CompileOptions& options) {
    CompileResult r;
    Ast ast = parse(source, r.diagnostics);
    const std::vector<std::string> structNames = ast.structNames();
    const StructNames structScope(&structNames);  // typeName() spells struct names (messages, signatures)
    // Type errors in a program with syntax errors are mostly noise; report the syntax first.
    if (r.diagnostics.hasErrors()) return r;
    // The script's params are uniforms after the host's: the rest of the pipeline sees no difference.
    HostInterface full = host;
    full.kind = callsWrite(ast, ast.root) ? KernelKind::Splat : KernelKind::Gather;
    std::vector<bool> optional(host.inputs.size(), true);  // the host's own inputs: its business
    std::vector<Program::InputArray> arrays;
    for (const InputDecl& d : ast.inputs) {
        if (!d.array) {
            if (d.feedback) full.feedback = full.numInputs();
            full.inputs.emplace_back(d.name);
            optional.push_back(d.optional);
            continue;
        }
        const auto len = host.inputArrayLengths.find(std::string(d.name));
        const int length = len == host.inputArrayLengths.end() ? 0 : std::max(len->second, 0);
        const auto* array = &arrays.emplace_back(Program::InputArray{std::string(d.name), full.numInputs(), length, d.optional});
        for (int k = 0; k < array->length; ++k) {
            full.inputs.push_back(std::string(d.name) + "[" + std::to_string(k) + "]");
            optional.push_back(true);  // holes read 0; an empty required array is reported by the node
        }
    }
    for (const ParamDecl& d : ast.params) {
        if (d.camera)  // what the node derives from the camera knob: cam.rotation, cam.position, ...
            for (std::size_t m = 0; m < std::size(kCameraMembers); ++m)
                full.uniforms.push_back({cameraMemberName(d.name, m), cameraMemberType(m), 0, true});
        else if (d.circle)  // c.center, c.radius, c.rotation: the knob's components
            for (std::size_t m = 0; m < std::size(kCircleMembers); ++m)
                full.uniforms.push_back({circleMemberName(d.name, m), circleMemberType(m), 0, true});
        else if (!d.colorspace && !d.path)  // colorspace params are text, paths points: the node resolves them per call
            full.uniforms.push_back({std::string(d.name), d.type, d.arrayLength, true});
    }
    const int firstOutput = static_cast<int>(full.uniforms.size());
    for (const OutputDecl& d : ast.outputParams) full.uniforms.push_back({std::string(d.name), d.type, 0, false});
    // `level@(f)` of an output: a hidden uniform per frame formula, or for computed frames a table
    // over the output's `frames N` (sema reports a computed frame without one).
    for (const Expr& e : ast.exprs) {
        if (e.kind != ExprKind::AtFrame) continue;
        const auto d = std::find_if(ast.outputParams.begin(), ast.outputParams.end(), [&](const OutputDecl& o) { return o.name == e.name; });
        if (d == ast.outputParams.end()) continue;
        OutputRead read;
        read.output = static_cast<int>(d - ast.outputParams.begin());
        read.at = FrameFormula::from(*e.operands[0], ast);
        if (!read.at && !d->frames) continue;
        if (std::any_of(ast.outputReads.begin(), ast.outputReads.end(),
                        [&](const OutputRead& r) { return r.output == read.output && r.at == read.at; }))
            continue;
        const std::string name(d->name);
        read.uniform = static_cast<int>(full.uniforms.size());
        if (read.at) {
            full.uniforms.push_back({name + "@at" + std::to_string(ast.outputReads.size()), d->type, 0, false});
        } else {
            full.uniforms.push_back({name + "@frames", d->type, 2 * kMaxOutputFrames + 1, false});
            read.firstUniform = static_cast<int>(full.uniforms.size());
            full.uniforms.push_back({name + "@first", Type::intType(), 0, false});
        }
        ast.outputReads.push_back(std::move(read));
    }
    // `gain@(f)`: per-frame tables of those params, plus the first frame of the tables. The names
    // can't be written in a script ('@'), so they never clash.
    std::vector<std::string> atParams;
    for (const Expr& e : ast.exprs)
        if (e.kind == ExprKind::AtFrame && std::find(atParams.begin(), atParams.end(), e.name) == atParams.end())
            for (const ParamDecl& d : ast.params)
                if (d.name == e.name && d.arrayLength == 0) atParams.emplace_back(e.name);
    const int frame0Uniform = static_cast<int>(full.uniforms.size());
    if (!atParams.empty()) {
        full.uniforms.push_back({"@frame0", Type::intType(), 0, false});
        for (const std::string& n : atParams) {
            const auto d = std::find_if(ast.params.begin(), ast.params.end(), [&](const ParamDecl& p) { return p.name == n; });
            if (d->camera)
                for (std::size_t m = 0; m < std::size(kCameraMembers); ++m)
                    full.uniforms.push_back({cameraMemberName(n, m) + "@frames", cameraMemberType(m), kMaxParamFrames, false});
            else if (d->circle)
                for (std::size_t m = 0; m < std::size(kCircleMembers); ++m)
                    full.uniforms.push_back({circleMemberName(n, m) + "@frames", circleMemberType(m), kMaxParamFrames, false});
            else
                full.uniforms.push_back({n + "@frames", d->type, kMaxParamFrames, false});
        }
    }
    // connected(name) / connected(plates[i]): a hidden int uniform per input asked about.
    // A name that is no script input (a function's input parameter) asks about every input.
    std::vector<Program::ConnectedUniform> connected;
    std::vector<std::pair<std::string, bool>> asked;  // name, with an index
    for (const Expr& e : ast.exprs) {
        if (e.kind != ExprKind::Call || e.name != "connected" || e.operands.size() != 1) continue;
        const Expr* a = e.operands[0];
        const bool isArray = a->kind == ExprKind::Index && a->operands[0]->kind == ExprKind::Name;
        const std::string name(isArray ? a->operands[0]->name : a->kind == ExprKind::Name ? a->name : std::string_view());
        if (name.empty() || name.find('@') != std::string::npos) continue;
        if (full.feedback >= 0 && name == full.inputs[static_cast<std::size_t>(full.feedback)]) continue;  // sema reports it
        const bool known = name == "in" || std::find(full.inputs.begin(), full.inputs.end(), name) != full.inputs.end() ||
                           std::any_of(arrays.begin(), arrays.end(), [&](const Program::InputArray& x) { return x.name == name; });
        if (known) {
            asked.emplace_back(name, isArray);
            continue;
        }
        for (std::size_t i = 0; i < full.inputs.size(); ++i)
            if (static_cast<int>(i) != full.feedback && std::none_of(arrays.begin(), arrays.end(), [&](const Program::InputArray& x) { return int(i) >= x.first && int(i) < x.first + x.length; }))
                asked.emplace_back(full.inputs[i], false);
        for (const Program::InputArray& x : arrays) asked.emplace_back(x.name, true);
    }
    for (const auto& [name, isArray] : asked) {
        const std::string slot = name == "in" ? (!full.hasFirstInput() ? std::string() : full.inputs[0]) : name;
        const std::string uname = slot + "@connected";
        if (std::any_of(full.uniforms.begin(), full.uniforms.end(), [&](const UniformDecl& u) { return u.name == uname; })) continue;
        const auto array = std::find_if(arrays.begin(), arrays.end(), [&](const Program::InputArray& x) { return x.name == name; });
        if (isArray && array != arrays.end()) {
            connected.push_back({static_cast<int>(full.uniforms.size()), array->first, array->length, true});
            full.uniforms.push_back({uname, Type::intType(), array->length + 2, false});
            continue;
        }
        const auto it = std::find(full.inputs.begin(), full.inputs.end(), slot);
        if (isArray || it == full.inputs.end()) continue;  // sema reports it
        connected.push_back({static_cast<int>(full.uniforms.size()), static_cast<int>(it - full.inputs.begin()), 1, false});
        full.uniforms.push_back({uname, Type::intType(), 0, false});
    }
    check(ast, full, r.diagnostics);
    if (r.diagnostics.hasErrors()) return r;
    std::vector<ParamInfo> params = foldParams(ast, static_cast<int>(host.uniforms.size()), r.diagnostics);
    if (r.diagnostics.hasErrors()) return r;

    auto p = std::make_shared<Program>();
    p->host = full;
    p->params = std::move(params);
    for (std::size_t k = 0, slot = 0; k < ast.outputParams.size(); ++k) {
        const OutputDecl& d = ast.outputParams[k];
        OutputInfo o;
        o.name = std::string(d.name);
        o.type = d.type;
        o.reduction = d.reduction;
        o.uniform = firstOutput + static_cast<int>(k);
        o.firstSlot = static_cast<int>(slot);
        o.label = d.label;
        o.tooltip = d.tooltip;
        o.hidden = d.hidden;
        if (d.frames && d.frames->kind == ExprKind::IntLit) o.framesConstant = static_cast<int>(d.frames->intValue);
        else if (d.frames) o.framesParam = std::string(d.frames->name);
        o.loc = d.nameLoc;
        slot += static_cast<std::size_t>(d.type.components());
        p->outputParams.push_back(std::move(o));
    }
    p->outputReads = ast.outputReads;
    p->inputOptional = std::move(optional);
    p->inputArrays = std::move(arrays);
    for (const InputDecl& d : ast.inputs)
        if (!d.label.empty() || !d.tooltip.empty()) p->inputHints.push_back({std::string(d.name), d.label, d.tooltip});
    p->connected = std::move(connected);
    p->colorSites = ast.colorSites;
    p->paths = ast.pathSites;
    p->usesColorMatrix = ast.usesColorMatrix;
    if (!atParams.empty()) {
        ParamFrames& pf = p->paramFrames;
        pf.frame0Uniform = frame0Uniform;
        int table = frame0Uniform + 1;
        for (std::size_t k = 0; k < atParams.size(); ++k) {
            const auto it = std::find_if(p->params.begin(), p->params.end(), [&](const ParamInfo& q) { return q.name == atParams[k]; });
            pf.params.push_back(static_cast<int>(it - p->params.begin()));
            pf.tableUniforms.push_back(table);
            table += it->camera ? static_cast<int>(std::size(kCameraMembers)) : it->circle ? static_cast<int>(std::size(kCircleMembers)) : 1;
        }
        pf.minOffset = ast.paramFrames.minOffset;
        pf.maxOffset = ast.paramFrames.maxOffset;
        pf.exact = ast.paramFrames.exact;
        pf.computed = ast.paramFrames.computed;
        pf.computedAt = ast.paramFrames.computedAt;
    }
    for (const FuncDecl& f : ast.functions) {
        std::string sig = typeName(f.returnType) + " " + std::string(f.name) + "(";
        for (std::size_t i = 0; i < f.params.size(); ++i)
            sig += (i ? ", " : "") + (f.params[i].input ? std::string("input") : typeName(f.params[i].type)) + " " + std::string(f.params[i].name) +
                   (f.params[i].arrayLength > 0 ? "[" + std::to_string(f.params[i].arrayLength) + "]"
                    : f.params[i].inputArray    ? std::string("[]")
                                                : std::string());
        p->functions.emplace_back(std::string(f.name), sig + ")");
    }
    // Analyses of a kernel's IR and its interpreter code; false: reported errors.
    auto finishKernel = [&](Program& k) {
        {  // local arrays are per-pixel stack memory in the JIT: keep them well inside any thread's stack
            // (Windows gives std::threads 1 MB)
            std::size_t bytes = 0, largest = 0;
            std::int32_t which = -1;
            for (std::size_t i = 0; i < k.function.arrays.size(); ++i) {
                const ir::LocalArray& a = k.function.arrays[i];
                const std::size_t n = static_cast<std::size_t>(a.length) * static_cast<std::size_t>(a.type.components()) * (a.type.scalar == Scalar::Double ? 8u : 4u);
                bytes += n;
                if (n > largest) largest = n, which = static_cast<std::int32_t>(i);
            }
            if (bytes > kMaxLocalArrayBytes) {
                SourceLoc at{1, 1};  // the largest array's declaration
                for (const ir::Inst& I : k.function.insts)
                    if (I.op == ir::Op::Store && I.imm == which) {
                        at = I.loc;
                        break;
                    }
                r.diagnostics.error(at, "local arrays need " + std::to_string((bytes + 1023) / 1024) + " KB per pixel (every call of a function holding one "
                                        "has its own); at most " + std::to_string(kMaxLocalArrayBytes / 1024) + " KB");
                return false;
            }
        }
        analyzeUniformity(k.function);
        analyzeRanges(k.function);
        analyzeHoisting(k.function);
        k.access = analyzeAccess(k.function, full.numInputs());
        // Frames from int uniforms are knobs the node reads per frame: host uniforms aren't.
        for (InputAccess& a : k.access)
            for (const InputAccess::FrameRef& r : a.frameRefs)
                if (!full.uniforms[static_cast<std::size_t>(r.uniform)].param) a.framesBounded = false;
        k.frameRadius.resize(static_cast<std::size_t>(full.numInputs()));
        for (std::size_t i = 0; i < ast.inputFrameRadius.size() && i < k.frameRadius.size(); ++i)
            if (const Expr* fr = ast.inputFrameRadius[i]) {
                if (fr->kind == ExprKind::IntLit) k.frameRadius[i].constant = static_cast<int>(fr->intValue);
                else k.frameRadius[i].param = fr->name;
            }
        for (const ir::Inst& I : k.function.insts)
            if (I.op == ir::Op::Builtin && (I.imm == int(BuiltinVar::FormatWidth) || I.imm == int(BuiltinVar::FormatHeight))) k.usesFormat = true;
        k.interp = prepareInterpreter(k.function, k.host);
        return true;
    };
    auto machineCode = [&](Program& k) {
#if defined(TC_HAS_JIT)
        if (!options.jit) return;
        try {
            k.jit = jitCompile(k.function, k.key);
        } catch (const std::exception& e) {
            r.diagnostics.warning({1, 1}, std::string("couldn't compile to machine code, so this runs interpreted (slower): ") + e.what());
        }
#else
        (void)k;
        (void)options;
#endif
    };
    if (ast.measure) {
        auto m = std::make_shared<Program>(*p);
        m->host.kind = KernelKind::Measure;
        m->function = lowerMeasure(ast, full);
        if (!finishKernel(*m)) return r;
        m->key = kernelKey(source, host) + "|measure";
        if (!r.diagnostics.hasErrors()) machineCode(*m);
        p->measure = std::move(m);
    }
    p->function = lower(ast, full);
    if (!finishKernel(*p)) return r;
    if (full.feedback >= 0) {
        // Its own output at earlier frames only: frame N reads N - k, N - k reads N - 2k, ... back
        // to the start. Anything else would be a cycle (or a frame it can't tell).
        p->feedback = full.feedback;
        for (const InputDecl& d : ast.inputs)
            if (d.feedback) {
                if (d.startName.empty()) p->feedbackStart.constant = static_cast<int>(std::clamp<std::int64_t>(d.start, INT32_MIN / 2, INT32_MAX / 2));
                else p->feedbackStart.param = std::string(d.startName);
            }
        const std::string& name = full.inputs[static_cast<std::size_t>(full.feedback)];
        for (const ir::Inst& I : p->function.insts) {
            if (I.op != ir::Op::Sample || p->function.samples[static_cast<std::size_t>(I.imm)].input != full.feedback) continue;
            const std::optional<int> df = I.operands.size() > 2 ? exactFrameOffset(p->function, I.operands[2]) : std::optional<int>(0);
            if (!df)
                r.diagnostics.error(I.loc, "reads of " + name + " need a fixed earlier frame: " + name + "(x, y, frame - 1)");
            else if (*df >= 0)
                r.diagnostics.error(I.loc, name + " is this node's own output, so it can only be read at earlier frames: " + name +
                                               "(x, y, frame - 1)" + (*df == 0 ? std::string() : " (this reads frame + " + std::to_string(*df) + ")"));
        }
        if (r.diagnostics.hasErrors()) return r;
    }
    p->key = kernelKey(source, host);
    for (const ir::Inst& I : p->function.insts)
        if (I.op == ir::Op::Splat && (I.imm & ir::kSplatDepth)) p->splatUsesDepth = true;
    p->splatMovesPixel = ast.splatUsesOut;
    machineCode(*p);
    r.program = std::move(p);
    return r;
}

std::optional<core::Box2i> readOffsets(const Program& program, int input, const UniformValues& uniforms, int frame, int width,
                                       int height) {
    if (input < 0 || static_cast<std::size_t>(input) >= program.access.size()) return std::nullopt;
    const InputAccess& a = program.access[static_cast<std::size_t>(input)];
    if (!a.read || !a.sitesBounded) return std::nullopt;
    // Scalar and vector uniforms as a kernel call converts them (int, float or double components;
    // bounds read ints and the components of real knobs).
    const std::vector<UniformDecl>& decls = program.host.uniforms;
    std::vector<std::vector<double>> storage(decls.size());
    std::vector<const void*> ptrs(decls.size(), nullptr);
    std::vector<std::int32_t> lens(decls.size(), 0);
    for (std::size_t u = 0; u < decls.size(); ++u) {
        const Type& t = decls[u].type;
        const std::size_t comps = static_cast<std::size_t>(t.components());
        if (decls[u].arrayLength > 0 || comps > 4 || u >= uniforms.size() || uniforms[u].size() < comps) continue;
        std::vector<double>& dst = storage[u];
        dst.assign(comps, 0.0);
        for (std::size_t i = 0; i < comps; ++i) {
            const double v = uniforms[u][i];
            if (t.scalar == Scalar::Int || t.scalar == Scalar::Bool) reinterpret_cast<std::int32_t*>(dst.data())[i] = static_cast<std::int32_t>(v);
            else if (t.scalar == Scalar::Float) reinterpret_cast<float*>(dst.data())[i] = static_cast<float>(v);
            else dst[i] = v;
        }
        ptrs[u] = dst.data();
        lens[u] = 1;
    }
    const ir::BoundContext bc{frame, width, height, ptrs.data(), lens.data(), ptrs.size()};
    std::optional<core::Box2i> r;
    for (const ir::SampleRef& s : program.function.samples) {
        if (s.input != input) continue;
        const auto x1 = ir::evaluate(s.bounds, s.dxLo, bc), x2 = ir::evaluate(s.bounds, s.dxHi, bc);
        const auto y1 = ir::evaluate(s.bounds, s.dyLo, bc), y2 = ir::evaluate(s.bounds, s.dyHi, bc);
        if (!x1 || !x2 || !y1 || !y2) return std::nullopt;
        const core::Box2i b{int(*x1), int(*y1), int(*x2) + 1, int(*y2) + 1};
        r = r ? core::Box2i{std::min(r->x1, b.x1), std::min(r->y1, b.y1), std::max(r->x2, b.x2), std::max(r->y2, b.y2)} : b;
    }
    return r;
}

void execute(const Program& program, const ExecContext& ctx, const core::Box2i& box, image::ImageBuffer& out,
             Backend backend, int step) {
    if (box.empty()) return;
    if (program.host.kind != KernelKind::Gather) throw std::invalid_argument("execute: a splat kernel needs executeSplat()");
    if (backend == Backend::Jit && !program.jit) throw std::runtime_error("execute: this program has no machine code");
    const KernelCall call(program.interp.samples, program.interp.uniforms, ctx, box, program.function.outputs, &out, nullptr, step);
    const bool jit = backend != Backend::Interpreter && program.jit;
    if (jit) program.jit->fn(&call.args());
    else interpret(program.interp, call.args());
    for (const core::Box2i& e : call.edges()) {  // a split call's bands around its interior
        const KernelArgs a = call.edgeArgs(e);
        if (jit) program.jit->fn(&a);
        else interpret(program.interp, a);
    }
}

void executeMeasure(const Program& measure, const ExecContext& ctx, const core::Box2i& box, std::span<core::MeasureSlot> slots, Backend backend) {
    if (box.empty()) return;
    if (measure.host.kind != KernelKind::Measure) throw std::invalid_argument("executeMeasure: not a measure kernel");
    if (slots.size() < static_cast<std::size_t>(measure.measureSlots())) throw std::invalid_argument("executeMeasure: too few slots");
    if (backend == Backend::Jit && !measure.jit) throw std::runtime_error("executeMeasure: this program has no machine code");
    // Without an output buffer the call never splits: a split would change the order of the sums.
    const KernelCall call(measure.interp.samples, measure.interp.uniforms, ctx, box, {}, nullptr);
    KernelArgs a = call.args();
    a.measure = slots.data();
    if (backend != Backend::Interpreter && measure.jit) measure.jit->fn(&a);
    else interpret(measure.interp, a);
}

void executeSplat(const Program& program, const ExecContext& ctx, const core::Box2i& box, const SplatTarget& target,
                  Backend backend, const ParallelFor& parallel, const std::function<void()>& checkpoint) {
    if (box.empty()) return;
    if (program.host.kind != KernelKind::Splat) throw std::invalid_argument("executeSplat: not a splat kernel");
    const std::size_t numValues = program.function.outputs.size();
    if (target.numValues != static_cast<int>(numValues) || target.planes.size() != numValues + target.passPlanes.size() ||
        static_cast<int>(target.planes.size()) > kMaxSplatChannels)
        throw std::invalid_argument("executeSplat: the target needs a plane per output channel, then one per pass channel");
    const bool local = static_cast<bool>(target.resolve);
    for (double* p : target.planes)
        if (!p && !target.box.empty() && !local) throw std::invalid_argument("executeSplat: a target plane is missing");
    if (!target.weight && !target.box.empty() && !local) throw std::invalid_argument("executeSplat: the target needs a weight plane");
    if (backend == Backend::Jit && !program.jit) throw std::runtime_error("executeSplat: this program has no machine code");
    if (program.splatUsesDepth && !target.zNear && !local)
        throw std::invalid_argument("executeSplat: depth-tested splats need a zNear plane");
    auto runCall = [&](const KernelCall& call) {
        if (backend != Backend::Interpreter && program.jit) program.jit->fn(&call.args());
        else interpret(program.interp, call.args());
    };

    if ((parallel || local) && !target.box.empty()) {
        // Output bins of the target: the unit of replay work (finer than tiles, because one chunk of
        // source rows often lands in a single row of tiles).
        const int gx1 = image::floorDiv(target.box.x1, kSplatBin), gy1 = image::floorDiv(target.box.y1, kSplatBin);
        const int gx2 = image::floorDiv(target.box.x2 - 1, kSplatBin), gy2 = image::floorDiv(target.box.y2 - 1, kSplatBin);
        const int tilesX = gx2 - gx1 + 1, tilesY = gy2 - gy1 + 1, numTiles = tilesX * tilesY;
        if (program.splatUsesDepth && !local)
            std::fill(target.zNear, target.zNear + target.box.area(), std::numeric_limits<double>::infinity());
        struct Band {
            SplatRecorder rec;
            std::vector<std::uint32_t> binStart;  // [numTiles + 1]: bin b holds index[binStart[b] .. binStart[b + 1])
            std::vector<std::uint32_t> index;     // record indices grouped by bin, in record order
            std::size_t bytes() const {
                return rec.records.capacity() * sizeof(SplatRecord) + rec.recordsD.capacity() * sizeof(SplatRecordD) +
                       rec.bins.capacity() * sizeof(SplatBins) + rec.full.capacity() * sizeof(SplatRecordFull) +
                       rec.values.capacity() * sizeof(double) + rec.binCounts.capacity() * sizeof(std::uint32_t) +
                       (binStart.capacity() + index.capacity()) * sizeof(std::uint32_t);
            }
        };
        // Empty box: JIT code never accumulates inline, every write() calls out (the recorder);
        // the pass channels are still read from it.
        SplatTarget none;
        none.numValues = target.numValues;
        none.planes.assign(target.planes.size(), nullptr);
        none.passPlanes = target.passPlanes;
        none.passBox = target.passBox;
        none.passStride = target.passStride;
        auto recordRows = [&](Band& band, int pass, int y1, int y2) {
            KernelCall call(program.interp.samples, program.interp.uniforms, ctx, core::Box2i{box.x1, y1, box.x2, y2}, {}, nullptr, &none);
            call.setSplatPass(pass);
            band.rec.target = target.box;
            band.rec.binSize = kSplatBin;
            band.rec.gx1 = gx1;
            band.rec.gy1 = gy1;
            band.rec.binsX = tilesX;
            band.rec.binCounts.assign(static_cast<std::size_t>(numTiles), 0);
            band.rec.full.clear();
            band.rec.values.clear();
            band.rec.layout = ir::splatRecordLayout(program.function);
            band.rec.begin(static_cast<std::size_t>(box.width()) * kSplatBandRows);  // one write per pixel; grows if needed
            if (target.planes.size() > 4)
                band.rec.values.reserve(static_cast<std::size_t>(box.width()) * kSplatBandRows * target.planes.size());
            call.setRecorder(&band.rec);
            runCall(call);
            // Counting sort of the records into bins (stable: record order kept per bin); the
            // recorder already counted each bin.
            const std::size_t numRecs = band.rec.size();
            band.binStart.assign(static_cast<std::size_t>(numTiles) + 1, 0);
            for (int t = 0; t < numTiles; ++t)
                band.binStart[static_cast<std::size_t>(t) + 1] = band.binStart[static_cast<std::size_t>(t)] + band.rec.binCounts[static_cast<std::size_t>(t)];
            band.index.resize(band.binStart.back());
            std::vector<std::uint32_t> fill(band.binStart.begin(), band.binStart.end() - 1);
            const std::vector<SplatRecorder::Bins>& bins = band.rec.bins;
            for (std::size_t i = 0; i < numRecs; ++i) {
                const SplatRecorder::Bins& r = bins[i];
                for (int by = r.by1; by <= r.by2; ++by)
                    for (int bx = r.bx1; bx <= r.bx2; ++bx) band.index[fill[static_cast<std::size_t>(by * tilesX + bx)]++] = static_cast<std::uint32_t>(i);
            }
        };
        auto replayBand = [](const KernelArgs& a, const Band& band, int t) {
            const std::uint32_t k0 = band.binStart[static_cast<std::size_t>(t)], k1 = band.binStart[static_cast<std::size_t>(t) + 1];
            if (k0 >= k1) return;
            if (band.rec.layout == 0)
                replaySplats(&a, band.rec.records.data(), band.rec.full.data(), band.index.data() + k0, k1 - k0, band.rec.values.data());
            else
                replaySplats(&a, band.rec.recordsD.data(), band.rec.full.data(), band.index.data() + k0, k1 - k0, band.rec.values.data());
        };
        auto binBox = [&](int t) {
            const int tx = gx1 + t % tilesX, ty = gy1 + t / tilesX;
            return core::Box2i{tx * kSplatBin, ty * kSplatBin, (tx + 1) * kSplatBin, (ty + 1) * kSplatBin}.intersect(target.box);
        };
        if (local) {
            // Every band of the source recorded (records kept until the end), then each block
            // replayed from zero into a buffer that stays in cache, and resolved from it: the
            // accumulators never go to memory (2026-12-10). Records don't depend on the pass, so
            // depth-tested kernels record once and replay both passes.
            const ParallelFor run = parallel ? parallel : ParallelFor([&checkpoint](int n, const std::function<void(int)>& body) {
                for (int i = 0; i < n; ++i) {
                    if (checkpoint) checkpoint();
                    body(i);
                }
            });
            const int numBands = (box.height() + kSplatBandRows - 1) / kSplatBandRows;
            // Bands come from a pool kept across renders (fresh record buffers are ~100 MB of page
            // faults per 2K render: 12 threads, 2K translate 54.6 -> 48.7 ms), holding at most
            // kSplatPoolBytes; larger renders free the rest.
            static std::mutex poolMutex;
            static std::vector<Band> pool;
            std::vector<Band> bands;
            {
                std::lock_guard<std::mutex> lock(poolMutex);
                while (!pool.empty() && bands.size() < static_cast<std::size_t>(numBands)) {
                    bands.push_back(std::move(pool.back()));
                    pool.pop_back();
                }
            }
            bands.resize(static_cast<std::size_t>(numBands));
            struct GiveBack {
                std::vector<Band>& bands;
                ~GiveBack() {
                    std::lock_guard<std::mutex> lock(poolMutex);
                    std::size_t bytes = 0;
                    for (const Band& b : pool) bytes += b.bytes();
                    for (Band& b : bands) {
                        bytes += b.bytes();
                        if (bytes > kSplatPoolBytes) break;
                        pool.push_back(std::move(b));
                    }
                }
            } giveBack{bands};
            run(numBands, [&](int bi) {
                const int y1 = box.y1 + bi * kSplatBandRows;
                recordRows(bands[static_cast<std::size_t>(bi)], 1, y1, std::min(y1 + kSplatBandRows, box.y2));
            });
            const std::size_t nch = target.planes.size();
            const bool depth = program.splatUsesDepth;
            // Planes kBinPlane doubles apart, not kSplatBin^2: 32 KB apart, a pixel's channels
            // would share their low 12 address bits (4K aliasing, as renderScatter's planes).
            constexpr std::size_t kBinPlane = std::size_t(kSplatBin) * kSplatBin + 72;
            const std::size_t numPlanes = nch + 1 + (depth ? 1 : 0);
            run(numTiles, [&](int t) {
                const core::Box2i tile = binBox(t);
                thread_local std::vector<double> buf;
                if (buf.size() < kBinPlane * numPlanes) buf.resize(kBinPlane * numPlanes);
                const std::size_t used = static_cast<std::size_t>(tile.height()) * kSplatBin;
                double* planes[kMaxSplatChannels];
                for (std::size_t c = 0; c <= nch; ++c) {
                    if (c < nch) planes[c] = buf.data() + c * kBinPlane;
                    std::fill(buf.data() + c * kBinPlane, buf.data() + c * kBinPlane + used, 0.0);
                }
                double* const weight = buf.data() + nch * kBinPlane;
                double* const zNear = depth ? buf.data() + (nch + 1) * kBinPlane : nullptr;
                if (zNear) std::fill(zNear, zNear + used, std::numeric_limits<double>::infinity());
                KernelArgs a{};
                a.accum = planes;
                a.weightAcc = weight;
                a.numValues = target.numValues;
                a.numPass = static_cast<std::int32_t>(target.passPlanes.size());
                a.accStride = kSplatBin;
                a.accX1 = tile.x1;
                a.accY1 = tile.y1;
                a.accX2 = tile.x2;
                a.accY2 = tile.y2;
                a.zNear = zNear;
                a.depthTolerance = target.depthTolerance;
                for (int pass = depth ? 0 : 1; pass <= 1; ++pass) {
                    a.splatPass = pass;
                    for (const Band& band : bands) replayBand(a, band, t);
                }
                target.resolve(SplatTarget::Block{tile, planes, weight, zNear, kSplatBin});
            });
            return;
        }
        // Accumulators over the target. Two sets of bands, reused by every chunk (fresh buffers per
        // chunk cost ~40 MB of page faults): chunk k + 1 records into one while chunk k replays
        // from the other, in one parallel loop (2026-11-29: the barrier between the phases left
        // threads idle). Replays still run chunk after chunk, so every accumulator sees its
        // writes in source order.
        const int maxBands = (kSplatChunkRows + kSplatBandRows - 1) / kSplatBandRows;
        std::vector<Band> sets[2] = {std::vector<Band>(std::size_t(maxBands)), std::vector<Band>(std::size_t(maxBands))};
        const int numChunks = (box.height() + kSplatChunkRows - 1) / kSplatChunkRows;
        auto bandsOf = [&](int chunk) {
            const int cy = box.y1 + chunk * kSplatChunkRows, cy2 = std::min(cy + kSplatChunkRows, box.y2);
            return (cy2 - cy + kSplatBandRows - 1) / kSplatBandRows;
        };
        auto record = [&](int pass, int chunk, int bi) {
            const int cy = box.y1 + chunk * kSplatChunkRows, cy2 = std::min(cy + kSplatChunkRows, box.y2);
            const int y1 = cy + bi * kSplatBandRows;
            recordRows(sets[chunk & 1][static_cast<std::size_t>(bi)], pass, y1, std::min(y1 + kSplatBandRows, cy2));
        };
        auto replay = [&](int pass, int chunk, int t) {
            const std::vector<Band>& bands = sets[chunk & 1];
            const int numBands = bandsOf(chunk);
            // Bins this chunk doesn't touch: nothing to do (no KernelArgs to set up).
            bool any = false;
            for (int bi = 0; bi < numBands && !any; ++bi) {
                const Band& band = bands[static_cast<std::size_t>(bi)];
                any = band.binStart[static_cast<std::size_t>(t)] != band.binStart[static_cast<std::size_t>(t) + 1];
            }
            if (!any) return;
            const core::Box2i tile = binBox(t);
            // The target as seen from this tile: taps outside it are dropped.
            KernelArgs a{};
            const std::int64_t origin = std::int64_t(tile.y1 - target.box.y1) * target.stride + (tile.x1 - target.box.x1);
            double* planes[kMaxSplatChannels];
            for (std::size_t c = 0; c < target.planes.size(); ++c) planes[c] = target.planes[c] + origin;
            a.accum = planes;
            a.weightAcc = target.weight + origin;
            a.numValues = target.numValues;
            a.numPass = static_cast<std::int32_t>(target.passPlanes.size());
            a.accStride = target.stride;
            a.accX1 = tile.x1;
            a.accY1 = tile.y1;
            a.accX2 = tile.x2;
            a.accY2 = tile.y2;
            a.zNear = target.zNear ? target.zNear + origin : nullptr;
            a.depthTolerance = target.depthTolerance;
            a.splatPass = pass;
            for (int bi = 0; bi < numBands; ++bi) replayBand(a, bands[static_cast<std::size_t>(bi)], t);
        };
        for (int pass = program.splatUsesDepth ? 0 : 1; pass <= 1; ++pass) {
            parallel(bandsOf(0), [&](int bi) { record(pass, 0, bi); });
            for (int chunk = 0; chunk < numChunks; ++chunk) {
                const int next = chunk + 1 < numChunks ? bandsOf(chunk + 1) : 0;
                parallel(next + numTiles, [&](int i) {
                    if (i < next) record(pass, chunk + 1, i);
                    else replay(pass, chunk, i - next);
                });
            }
        }
        return;
    }

    // Serial: bands of source rows in order (the accumulation order of one call over the box),
    // so a cancel can stop between them (2026-11-29: one call over a 4K source couldn't stop).
    auto pass = [&](int p) {
        for (int y = box.y1; y < box.y2; y += kSplatChunkRows) {
            if (checkpoint) checkpoint();
            KernelCall call(program.interp.samples, program.interp.uniforms, ctx, core::Box2i{box.x1, y, box.x2, std::min(y + kSplatChunkRows, box.y2)},
                            {}, nullptr, &target);
            call.setSplatPass(p);
            runCall(call);
        }
    };
    if (program.splatUsesDepth) {
        std::fill(target.zNear, target.zNear + target.box.area(), std::numeric_limits<double>::infinity());
        pass(0);
    }
    pass(1);
}

}  // namespace tc::expr
