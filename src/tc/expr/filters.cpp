#include "tc/expr/filters.h"

namespace tc::expr {

std::optional<Filter> parseFilter(std::string_view name) {
    for (std::size_t i = 1; i < std::size(kFilterNames); ++i)
        if (kFilterNames[i] == name) return static_cast<Filter>(i);
    return std::nullopt;
}

}  // namespace tc::expr
