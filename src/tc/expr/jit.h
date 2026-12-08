#pragma once

#include <memory>
#include <string>

#include "tc/expr/ir.h"
#include "tc/expr/kernel_args.h"

// LLVM ORC JIT backend for expression kernels. Present when built with TC_ENABLE_JIT (then
// TC_HAS_JIT is defined); otherwise kernels run on the interpreter. No LLVM types appear here:
// LLVM is private to tc_expr.
//
// Generated code computes exactly what the interpreter computes (same operations, same order, no
// FMA contraction or fast-math, the same defined results for edge cases), so the two backends
// produce identical pixels.
namespace tc::expr {

#if defined(TC_HAS_JIT)
inline constexpr bool kJitAvailable = true;
#else
inline constexpr bool kJitAvailable = false;
#endif

using KernelFn = void (*)(const KernelArgs*);

// A compiled kernel. The machine code lives as long as the process (kernels are never unloaded
// yet), so the function pointer stays valid.
struct JitKernel {
    KernelFn fn = nullptr;
    double compileMs = 0.0;  // code generation + optimisation + machine code, for this kernel
};

#if defined(TC_HAS_JIT)

// Compiles `f`, or returns the kernel compiled earlier for the same `key` (the program's source and
// host interface: equal keys must mean equal IR). Thread-safe. Throws std::runtime_error if LLVM
// fails.
std::shared_ptr<const JitKernel> jitCompile(const ir::Function& f, const std::string& key);

// The generated LLVM IR of `f`, before or after LLVM's optimisation, for tests and debugging.
std::string jitDumpIR(const ir::Function& f, bool optimized = false);

// SPMD (2026-12-08): gather kernels run 8 pixels per iteration in vector registers when every
// lane takes the same branches (else those 8 pixels run the scalar code), the same bits. Auto
// (default): kernels whose vectorised math outweighs their per-lane work (reads, calls) and
// whose loops branch uniformly; Always: every kernel the vector body can run (tests); Off: none
// (A/B). Applies to kernels compiled after the call; the cache keeps the kinds apart. The
// environment's TC_SPMD=off|always sets the start value.
enum class SpmdMode { Off, Auto, Always };
void jitSetSpmd(SpmdMode mode);
SpmdMode jitSpmd();

struct JitStats {
    int compiles = 0;   // kernels compiled
    int cacheHits = 0;  // jitCompile calls answered from the cache
};
JitStats jitStats();

namespace detail {
// Builds `int add(int, int)` in LLVM IR, compiles it with the same JIT that compiles kernels, and
// calls it: a check that LLVM's native target and ORC work in this process.
int jitSmokeAdd(int a, int b);
}  // namespace detail

#endif

}  // namespace tc::expr
