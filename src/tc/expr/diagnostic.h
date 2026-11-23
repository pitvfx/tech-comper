#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace tc::expr {

// Position in the expression source. Line and column are 1-based; column counts bytes.
struct SourceLoc {
    int line = 0;
    int column = 0;
};

// A compile error or warning shown to the artist. Line and column are 1-based.
struct Diagnostic {
    enum class Severity { Error, Warning };
    Severity severity = Severity::Error;
    int line = 0;
    int column = 0;
    std::string message;
};

// Diagnostics of one compile, in the order they were found.
class Diagnostics {
public:
    // Further errors are dropped after this many (one mistake often causes a cascade).
    static constexpr int kMaxErrors = 20;

    void error(SourceLoc loc, std::string message);
    void warning(SourceLoc loc, std::string message);

    bool hasErrors() const { return errors_ > 0; }
    int errorCount() const { return errors_; }
    bool full() const { return errors_ >= kMaxErrors; }

    const std::vector<Diagnostic>& items() const { return items_; }
    std::size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }
    const Diagnostic& operator[](std::size_t i) const { return items_[i]; }
    auto begin() const { return items_.begin(); }
    auto end() const { return items_.end(); }

private:
    std::vector<Diagnostic> items_;
    int errors_ = 0;
};

// Artist-facing text: "line:col: error: message", the source line, and a caret under the column.
std::string formatDiagnostic(std::string_view source, const Diagnostic& d);
std::string formatDiagnostics(std::string_view source, const Diagnostics& list);

// The closest candidate by edit distance, or "" if none is close enough to be a likely typo.
// Used for "did you mean ...?" suggestions.
std::string closestMatch(std::string_view name, const std::vector<std::string>& candidates);

}  // namespace tc::expr
