#pragma once

#include <string>

namespace tc::expr {

// A compile error or warning shown to the artist. Line and column are 1-based.
struct Diagnostic {
    enum class Severity { Error, Warning };
    Severity severity = Severity::Error;
    int line = 0;
    int column = 0;
    std::string message;
};

}  // namespace tc::expr
