// Catch2's main, with the engine set up for tests.
#include <catch2/catch_session.hpp>

#include "tc/expr/jit.h"

int main(int argc, char** argv) {
#if defined(TC_HAS_JIT)
    // No disk cache of compiled kernels: tests and compile benchmarks compile what they check
    // (the disk cache's own tests choose a directory).
    tc::expr::jitSetDiskCache("");
#endif
    return Catch::Session().run(argc, argv);
}
