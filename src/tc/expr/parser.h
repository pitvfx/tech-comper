#pragma once

#include <string_view>

#include "tc/expr/ast.h"
#include "tc/expr/diagnostic.h"

namespace tc::expr {

// Parses a kernel body (a list of statements) into an Ast. Syntax errors go to diags; the parser
// skips to the next ';' or '}' after each and keeps going, so one compile reports several.
// ast.root is always set (possibly to a partial program). `source` must outlive the Ast.
Ast parse(std::string_view source, Diagnostics& diags);

}  // namespace tc::expr
