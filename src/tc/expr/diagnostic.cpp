#include "tc/expr/diagnostic.h"

#include <algorithm>

namespace tc::expr {

void Diagnostics::error(SourceLoc loc, std::string message) {
    if (full()) return;
    items_.push_back({Diagnostic::Severity::Error, loc.line, loc.column, std::move(message)});
    ++errors_;
}

void Diagnostics::warning(SourceLoc loc, std::string message) {
    items_.push_back({Diagnostic::Severity::Warning, loc.line, loc.column, std::move(message)});
}

namespace {

std::string_view sourceLine(std::string_view source, int line) {
    std::size_t start = 0;
    for (int l = 1; l < line; ++l) {
        const std::size_t nl = source.find('\n', start);
        if (nl == std::string_view::npos) return {};
        start = nl + 1;
    }
    std::size_t end = source.find('\n', start);
    if (end == std::string_view::npos) end = source.size();
    std::string_view s = source.substr(start, end - start);
    if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
    return s;
}

}  // namespace

std::string formatDiagnostic(std::string_view source, const Diagnostic& d) {
    std::string out = std::to_string(d.line) + ":" + std::to_string(d.column) + ": " +
                      (d.severity == Diagnostic::Severity::Error ? "error: " : "warning: ") + d.message + "\n";
    const std::string_view text = sourceLine(source, d.line);
    if (d.line < 1 || (text.empty() && d.column > 1)) return out;
    out += "    ";
    out += text;
    out += "\n    ";
    // Keep tabs so the caret lines up with the source as the artist's editor shows it.
    const std::size_t col = static_cast<std::size_t>(std::max(d.column, 1)) - 1;
    for (std::size_t i = 0; i < col; ++i) out += (i < text.size() && text[i] == '\t') ? '\t' : ' ';
    out += "^\n";
    return out;
}

std::string formatDiagnostics(std::string_view source, const Diagnostics& list) {
    std::string out;
    for (const Diagnostic& d : list) out += formatDiagnostic(source, d);
    return out;
}

std::string closestMatch(std::string_view name, const std::vector<std::string>& candidates) {
    // Edit distance with adjacent transpositions ("sni" -> "sin" is one edit), i.e. optimal
    // string alignment. Names are short, so the O(n*m) table is fine.
    auto distance = [](std::string_view a, std::string_view b) {
        const std::size_t n = a.size(), m = b.size();
        std::vector<std::vector<std::size_t>> d(n + 1, std::vector<std::size_t>(m + 1));
        for (std::size_t i = 0; i <= n; ++i) d[i][0] = i;
        for (std::size_t j = 0; j <= m; ++j) d[0][j] = j;
        for (std::size_t i = 1; i <= n; ++i)
            for (std::size_t j = 1; j <= m; ++j) {
                d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + (a[i - 1] != b[j - 1] ? 1u : 0u)});
                if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                    d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
            }
        return d[n][m];
    };
    std::string best;
    std::size_t bestDist = 0;
    // Roughly one typo per three characters. Very short names get no suggestion: every one- or
    // two-letter name is "close" to x or y.
    if (name.size() < 3) return {};
    const std::size_t limit = std::max<std::size_t>(1, name.size() / 3);
    for (const std::string& c : candidates) {
        const std::size_t dist = distance(name, c);
        if (dist <= limit && (best.empty() || dist < bestDist)) {
            best = c;
            bestDist = dist;
        }
    }
    return best;
}

}  // namespace tc::expr
