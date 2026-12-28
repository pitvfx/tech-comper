#pragma once

#include "tc/expr/ast.h"
#include "tc/expr/host.h"
#include "tc/expr/ir.h"

namespace tc::expr {

// Lowers a type-checked AST (check() reported no errors) to SSA form, following Braun et al.
// 2013, "Simple and Efficient Construction of Static Single Assignment Form": variables are
// renamed on the fly, phis are placed only where values merge, and trivial phis are removed.
//
// - Constants, built-ins (x, y, ...) and non-array uniforms are defined once, in the entry block.
// - && and || short-circuit (branches + phi); ?: is a Select (the language has no side effects).
// - Unreachable code (after return/break/continue) is dropped. Blocks are numbered in reverse
//   post-order, so every block comes after its dominators.
// - Evaluation order follows the source exactly (a + b + c is (a + b) + c, and t += v is
//   t = t + v), which the interpreter and JIT keep: results match C++ written the same way.
ir::Function lower(const Ast& ast, const HostInterface& host);
// The `measure` block (ast.measure) as a kernel of its own (host.kind Measure): no outputs, its
// only effects are Op::Reduce into the outputs' slots.
ir::Function lowerMeasure(const Ast& ast, const HostInterface& host);

}  // namespace tc::expr
