#include "tc/core/parse_double.h"

#include <cerrno>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <string>

namespace tc::core {

namespace {

bool numberChar(char c) {
    return (c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-';
}

}  // namespace

DoubleParse parseDouble(const char* first, const char* last, double& value) {
    if (first == last || *first == '+' || *first == ' ' || *first == '\t' || *first == '\n' || *first == '\r')
        return {first, std::errc::invalid_argument};
    const char* end = first;
    while (end < last && numberChar(*end)) ++end;
    // strtod needs a terminated copy of the characters, with the locale's decimal point: the input
    // always has '.', and the app's locale (Qt sets it from the environment) may have a comma.
    std::string text(first, end);
    const std::lconv* lc = std::localeconv();
    if (lc && lc->decimal_point && lc->decimal_point[0] != '\0' && lc->decimal_point[0] != '.' && lc->decimal_point[1] == '\0')
        for (char& c : text)
            if (c == '.') c = lc->decimal_point[0];
    char* parsedEnd = nullptr;
    errno = 0;
    const double v = std::strtod(text.c_str(), &parsedEnd);
    if (parsedEnd == text.c_str()) return {first, std::errc::invalid_argument};
    if (errno == ERANGE && std::isinf(v)) return {first, std::errc::result_out_of_range};
    value = v;
    // The consumed length is the same in any locale (the decimal point is one character).
    return {first + (parsedEnd - text.c_str()), std::errc{}};
}

}  // namespace tc::core
