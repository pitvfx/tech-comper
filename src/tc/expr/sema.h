#pragma once

#include "tc/expr/ast.h"
#include "tc/expr/diagnostic.h"
#include "tc/expr/host.h"

namespace tc::expr {

// Resolves names and types the AST in place, reporting errors to diags. Afterwards (if there were
// no errors) every expression has a concrete type, operands of each operation have exactly the
// types the operation needs (sema inserts Convert nodes for implicit widening and splats),
// constructors are Construct/Convert nodes, input reads are Sample nodes, compound assignments
// and ++/-- are plain `=` assignments, and ast.varTypes lists every local variable.
//
// Rules (artist-facing summary):
// - Implicit conversions only widen: int -> float -> double, and vecN -> dvecN. Narrowing needs a
//   constructor: float(d), int(px), vec4(dv, a).
// - Real literals take the type of the other operand (d > 0.0 compares doubles for a double d);
//   with an int operand, or on their own, they are float.
// - Conditions must be bool. Every path must return a vec4 (the rgba output).
void check(Ast& ast, const HostInterface& host, Diagnostics& diags);

}  // namespace tc::expr
