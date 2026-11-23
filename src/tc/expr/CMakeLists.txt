# Expression DSL: lexer -> parser -> AST -> sema -> typed SSA IR -> interpreter (LLVM ORC JIT later).
tc_add_module(expr
  SOURCES diagnostic.cpp types.cpp lexer.cpp ast.cpp parser.cpp sema.cpp ir.cpp lower.cpp analysis.cpp
  DEPS tc::image)
