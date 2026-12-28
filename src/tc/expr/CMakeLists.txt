# Expression DSL: lexer -> parser -> AST -> sema -> typed SSA IR -> interpreter / LLVM ORC JIT.
set(_expr_sources
  diagnostic.cpp types.cpp lexer.cpp ast.cpp parser.cpp sema.cpp ir.cpp lower.cpp analysis.cpp
  kernel_args.cpp filters.cpp camera.cpp noise.cpp own_math.cpp color_math.cpp path.cpp matrix.cpp interpreter.cpp compile.cpp output_frames.cpp fuse.cpp)
if(TC_ENABLE_JIT)
  list(APPEND _expr_sources jit.cpp)
endif()

tc_add_module(expr SOURCES ${_expr_sources} DEPS tc::image tc::color)

# The interpreter and the filter weights define the DSL's arithmetic: a*b + c must stay two
# roundings, as in the JIT's code, so compilers must not contract it into an FMA (-march=native
# enables FMA). MSVC doesn't contract without /fp:fast.
if(NOT MSVC)
  target_compile_options(tc_expr PRIVATE -ffp-contract=off)
endif()

if(TC_ENABLE_JIT)
  # LLVM is private to tc_expr: no LLVM types in tc/expr headers. SYSTEM: LLVM's headers don't
  # build cleanly with our warning flags.
  target_include_directories(tc_expr SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
  separate_arguments(_llvm_defs NATIVE_COMMAND "${LLVM_DEFINITIONS}")
  target_compile_definitions(tc_expr PRIVATE ${_llvm_defs})
  if(LLVM_LINK_LLVM_DYLIB AND TARGET LLVM)
    target_link_libraries(tc_expr PRIVATE LLVM)  # the shared libLLVM: much faster links
  else()
    llvm_map_components_to_libnames(_llvm_libs core orcjit native passes)
    target_link_libraries(tc_expr PRIVATE ${_llvm_libs})
  endif()
  target_compile_definitions(tc_expr PUBLIC TC_HAS_JIT=1)
endif()
