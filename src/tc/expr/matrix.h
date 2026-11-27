#pragma once

#include <cstdint>

// inverse() of the DSL: a row-major n x n matrix (n = 3 or 4) inverted in place as the adjugate
// times 1 / determinant, in the fixed order of matrix.cpp (part of the language: the interpreter
// and the JIT both call these, so they agree bit for bit). A singular matrix gives infinities or
// NaN (1 / 0), as the arithmetic says.
namespace tc::expr {

void inverseF(float* m, std::int32_t n);
void inverseD(double* m, std::int32_t n);

}  // namespace tc::expr
