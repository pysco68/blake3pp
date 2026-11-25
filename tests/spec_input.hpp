#pragma once

// The BLAKE3 specification's test input: the repeating byte pattern
// 0, 1, ..., 250, which the official test vectors hash at their lengths.

#include <cstddef>
#include <vector>

namespace b3test {

[[nodiscard]] inline std::vector<std::byte> make_input(std::size_t len) {
  std::vector<std::byte> v(len);
  for (std::size_t i = 0; i < len; ++i) {
    v[i] = static_cast<std::byte>(i % 251);
  }
  return v;
}

}  // namespace b3test
