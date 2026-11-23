#include "tc/expr/compile.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "tc/expr/lower.h"
#include "tc/expr/parser.h"
#include "tc/expr/sema.h"

namespace tc::expr {

#if defined(TC_HAS_JIT)
namespace {

// Exact identity of a compiled kernel: the IR is a pure function of the source and the host
// interface. A string, not a hash: a collision would silently run the wrong kernel.
std::string kernelKey(std::string_view source, const HostInterface& host) {
    std::string key = std::string(host.kind == KernelKind::Splat ? "v1|splat" : "v1|gather") + "|inputs=" + std::to_string(host.numInputs);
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
    check(ast, host, r.diagnostics);
    if (r.diagnostics.hasErrors()) return r;

    auto p = std::make_shared<Program>();
    p->host = host;
    p->function = lower(ast, host);
    analyzeUniformity(p->function);
    p->access = analyzeAccess(p->function, host.numInputs);
    p->interp = prepareInterpreter(p->function, host);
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
    if (out.channelCount() < 4) throw std::invalid_argument("execute: the output needs 4 channels (rgba)");
    if (backend == Backend::Jit && !program.jit) throw std::runtime_error("execute: this program has no machine code");
    const KernelCall call(program.interp.samples, program.interp.uniforms, ctx, box, &out);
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
    KernelCall call(program.interp.samples, program.interp.uniforms, ctx, box, nullptr, &target);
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
