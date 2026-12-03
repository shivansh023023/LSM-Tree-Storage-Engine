#pragma once

#include <cstddef>

namespace lsm {

// User keys must also be non-empty.
inline constexpr std::size_t kMaxKeySize = std::size_t{64} << 10;
inline constexpr std::size_t kMaxValueSize = std::size_t{64} << 20;

}  // namespace lsm
