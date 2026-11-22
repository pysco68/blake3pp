#pragma once

// The OS's signed offset types, for the positions and sizes the library
// holds as std::uint64_t.

#include <cassert>
#include <concepts>
#include <cstdint>

#include <blake3pp/detail/drivers/driver.hpp>

namespace blake3pp::detail::io_impl {

// v as the OS's offset type Off. Every value that reaches an OS call is a
// position below a file's size, a size that require_file_bytes() accepted
// where it entered the library, or the position after writes the OS has
// already accepted (a write of unknown length), so the bound is a
// precondition.
template <std::signed_integral Off>
[[nodiscard]] constexpr Off os_offset(std::uint64_t v) noexcept {
  static_assert(sizeof(Off) >= sizeof(std::int64_t),
                "a file offset type narrower than 64 bits: a 32-bit off_t "
                "needs _FILE_OFFSET_BITS=64");
  assert(v <= max_file_bytes);
  return static_cast<Off>(v);
}

}  // namespace blake3pp::detail::io_impl
