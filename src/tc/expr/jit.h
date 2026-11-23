#pragma once

// LLVM ORC JIT backend for expression kernels. Present when built with TC_ENABLE_JIT (then
// TC_HAS_JIT is defined); otherwise kernels run on the interpreter. No LLVM types appear here:
// LLVM is private to tc_expr.

namespace tc::expr {

#if defined(TC_HAS_JIT)
inline constexpr bool kJitAvailable = true;
#else
inline constexpr bool kJitAvailable = false;
#endif

#if defined(TC_HAS_JIT)
namespace detail {
// Builds `int add(int, int)` in LLVM IR, compiles it with the same JIT that compiles kernels, and
// calls it: a check that LLVM's native target and ORC work in this process.
int jitSmokeAdd(int a, int b);
}  // namespace detail
#endif

}  // namespace tc::expr
