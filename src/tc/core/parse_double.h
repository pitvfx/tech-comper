// A double parser with std::from_chars' contract for the cases the project uses. Apple's libc++
// has no floating-point from_chars before macOS 15 (the call is deleted: found in CI on macOS 14),
// so this uses strtod on the number's characters instead.
#pragma once

#include <system_error>

namespace tc::core {

struct DoubleParse {
    const char* ptr;  // one past the parsed number, or the start when nothing parsed
    std::errc ec;     // errc{} on success; invalid_argument or result_out_of_range otherwise
};

// Parses the longest number at [first, last), as std::from_chars(first, last, value) does for the
// general format: no leading '+' or whitespace, no hex, no inf/nan (the characters scanned are
// digits, '.', e, E, + and -). Overflow (to infinity) is result_out_of_range and leaves value unchanged.
// Underflow to zero or a subnormal is accepted (libc++'s from_chars reports it as out of range).
// Independent of the C locale: a locale with a decimal comma reads "0.5" as 0.5 too.
DoubleParse parseDouble(const char* first, const char* last, double& value);

}  // namespace tc::core
