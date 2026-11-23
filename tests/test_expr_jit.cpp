#include <catch2/catch_test_macros.hpp>

#include "tc/expr/jit.h"

#if defined(TC_HAS_JIT)

TEST_CASE("JIT: LLVM compiles and runs code in this process", "[expr][jit]") {
    CHECK(tc::expr::detail::jitSmokeAdd(2, 3) == 5);
    CHECK(tc::expr::detail::jitSmokeAdd(-7, 7) == 0);  // second call reuses the compiled function
}

#endif
