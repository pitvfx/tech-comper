#include "tc/expr/compile.h"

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
    std::string key = "v1|inputs=" + std::to_string(host.numInputs);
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
    if (out.channelCount() < 4) throw std::invalid_argument("execute: the output needs 4 channels (rgba)");
    if (backend == Backend::Jit && !program.jit) throw std::runtime_error("execute: this program has no machine code");
    const KernelCall call(program.interp.samples, program.interp.uniforms, ctx, box, out);
    if (backend != Backend::Interpreter && program.jit) program.jit->fn(&call.args());
    else interpret(program.interp, call.args());
}

}  // namespace tc::expr
