#pragma once

#include <cstdint>

namespace tc::core {

// How the contributions of an output param (`output` / `measure`) combine: in any order, with
// one result, so pixels can be measured in parallel.
enum class Reduction : std::uint8_t { Sum, Min, Max };

}  // namespace tc::core
