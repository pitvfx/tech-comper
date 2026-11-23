#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "tc/expr/analysis.h"
#include "tc/expr/diagnostic.h"
#include "tc/expr/host.h"
#include "tc/expr/interpreter.h"
#include "tc/expr/ir.h"

namespace tc::expr {

// A compiled kernel. Immutable and thread-safe: share it between tiles and threads.
struct Program {
    HostInterface host;
    ir::Function function;
    std::vector<InputAccess> access;  // per input
    InterpCode interp;
};

struct CompileResult {
    std::shared_ptr<const Program> program;  // null if there were errors
    Diagnostics diagnostics;                 // errors and warnings, in source order of discovery
    bool ok() const { return program != nullptr; }
};

// Source -> tokens -> AST -> checked AST -> SSA IR (+ uniformity and access analysis) -> interpreter code.
CompileResult compile(std::string_view source, const HostInterface& host);

}  // namespace tc::expr
