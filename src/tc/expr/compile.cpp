#include "tc/expr/compile.h"

#include "tc/expr/lower.h"
#include "tc/expr/parser.h"
#include "tc/expr/sema.h"

namespace tc::expr {

CompileResult compile(std::string_view source, const HostInterface& host) {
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
    r.program = std::move(p);
    return r;
}

}  // namespace tc::expr
