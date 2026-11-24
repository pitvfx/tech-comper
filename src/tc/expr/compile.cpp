#include "tc/expr/compile.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <limits>
#include <stdexcept>

#include "tc/expr/lower.h"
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
        if (v->size() == 1 && e.type.components() > 1) v->assign(static_cast<std::size_t>(e.type.components()), (*v)[0]);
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
bool callsWrite(const Stmt* s) {
    if (!s) return false;
    if (s->kind == StmtKind::ExprStmt && s->value && s->value->kind == ExprKind::Call && s->value->name == "write") return true;
    for (const Stmt* c : s->body)
        if (callsWrite(c)) return true;
    return callsWrite(s->thenStmt) || callsWrite(s->elseStmt) || callsWrite(s->initStmt) || callsWrite(s->stepStmt) ||
           callsWrite(s->loopBody);
}

std::vector<ParamInfo> foldParams(const Ast& ast, int firstUniform, Diagnostics& diags) {
    std::vector<ParamInfo> out;
    for (std::size_t k = 0; k < ast.params.size(); ++k) {
        const ParamDecl& d = ast.params[k];
        ParamInfo p{std::string(d.name), d.type, d.arrayLength, {}, firstUniform + static_cast<int>(k), d.nameLoc};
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
        out.push_back(std::move(p));
    }
    return out;
}

}  // namespace

#if defined(TC_HAS_JIT)
namespace {

// Exact identity of a compiled kernel: the IR is a pure function of the source and the host
// interface. A string, not a hash: a collision would silently run the wrong kernel.
std::string kernelKey(std::string_view source, const HostInterface& host) {
    std::string key = "v3|inputs=";  // the kind and the script's own inputs follow from the source
    for (const std::string& in : host.inputs) key += in + ",";
    for (const UniformDecl& u : host.uniforms)
        key += "|" + u.name + ":" + typeName(u.type) + "[" + std::to_string(u.arrayLength) + "]";
    key += "|";
    key += source;
    return key;
}

}  // namespace
#endif

CompileResult compile(std::string_view source, const HostInterface& host, const CompileOptions& options) {
    CompileResult r;
    Ast ast = parse(source, r.diagnostics);
    // Type errors in a program with syntax errors are mostly noise; report the syntax first.
    if (r.diagnostics.hasErrors()) return r;
    // The script's params are uniforms after the host's: the rest of the pipeline sees no difference.
    HostInterface full = host;
    full.kind = callsWrite(ast.root) ? KernelKind::Splat : KernelKind::Gather;
    for (const InputDecl& d : ast.inputs) full.inputs.emplace_back(d.name);
    for (const ParamDecl& d : ast.params) full.uniforms.push_back({std::string(d.name), d.type, d.arrayLength, true});
    check(ast, full, r.diagnostics);
    if (r.diagnostics.hasErrors()) return r;
    std::vector<ParamInfo> params = foldParams(ast, static_cast<int>(host.uniforms.size()), r.diagnostics);
    if (r.diagnostics.hasErrors()) return r;

    auto p = std::make_shared<Program>();
    p->host = full;
    p->params = std::move(params);
    p->function = lower(ast, full);
    analyzeUniformity(p->function);
    p->access = analyzeAccess(p->function, full.numInputs());
    p->interp = prepareInterpreter(p->function, full);
    for (const ir::Inst& I : p->function.insts)
        if (I.op == ir::Op::Splat && I.operands.size() > 4) p->splatUsesDepth = true;
#if defined(TC_HAS_JIT)
    if (options.jit) {
        try {
            p->jit = jitCompile(p->function, kernelKey(source, host));
        } catch (const std::exception& e) {
            r.diagnostics.warning({1, 1}, std::string("couldn't compile to machine code, so this runs interpreted (slower): ") + e.what());
        }
    }
#else
    (void)options;
#endif
    r.program = std::move(p);
    return r;
}

void execute(const Program& program, const ExecContext& ctx, const core::Box2i& box, image::ImageBuffer& out,
             Backend backend) {
    if (box.empty()) return;
    if (program.host.kind != KernelKind::Gather) throw std::invalid_argument("execute: a splat kernel needs executeSplat()");
    if (backend == Backend::Jit && !program.jit) throw std::runtime_error("execute: this program has no machine code");
    const KernelCall call(program.interp.samples, program.interp.uniforms, ctx, box, program.function.outputs, &out);
    if (backend != Backend::Interpreter && program.jit) program.jit->fn(&call.args());
    else interpret(program.interp, call.args());
}

void executeSplat(const Program& program, const ExecContext& ctx, const core::Box2i& box, const SplatTarget& target,
                  Backend backend) {
    if (box.empty()) return;
    if (program.host.kind != KernelKind::Splat) throw std::invalid_argument("executeSplat: not a splat kernel");
    for (double* p : target.planes)
        if (!p && !target.box.empty()) throw std::invalid_argument("executeSplat: the target needs 5 planes");
    if (backend == Backend::Jit && !program.jit) throw std::runtime_error("executeSplat: this program has no machine code");
    KernelCall call(program.interp.samples, program.interp.uniforms, ctx, box, {}, nullptr, &target);
    auto run = [&] {
        if (backend != Backend::Interpreter && program.jit) program.jit->fn(&call.args());
        else interpret(program.interp, call.args());
    };
    if (program.splatUsesDepth) {
        if (!target.zNear) throw std::invalid_argument("executeSplat: depth-tested splats need a zNear plane");
        std::fill(target.zNear, target.zNear + target.box.area(), std::numeric_limits<double>::infinity());
        call.setSplatPass(0);
        run();
    }
    call.setSplatPass(1);
    run();
}

}  // namespace tc::expr
