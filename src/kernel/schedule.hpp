#pragma once

// BLAKE3's message schedule as the kernels index it. Instead of physically
// permuting the 16 message words between rounds, a round reads them
// through the accumulated permutation: msg_schedule[r][i] is the original
// word round r reads at position i. With vectors this saves 16
// register-to-register moves per round. Shared by every kernel
// translation unit, so no BLAKE3PP_ARCH_NS here.

#include <array>
#include <cstddef>
#include <cstdint>

namespace blake3pp::kern {

// The permutation applied between rounds (spec section 2.2).
inline constexpr std::uint8_t msg_perm[16] = {2, 6,  3,  10, 7, 0,  4,  13,
                                              1, 11, 12, 5,  9, 14, 15, 8};

consteval std::array<std::array<std::uint8_t, 16>, 7> make_msg_schedule() {
  std::array<std::array<std::uint8_t, 16>, 7> s{};
  for (std::uint8_t i = 0; i < 16; ++i) {
    s[0][i] = i;
  }
  for (std::size_t r = 1; r < 7; ++r) {
    for (std::size_t i = 0; i < 16; ++i) {
      s[r][i] = s[r - 1][msg_perm[i]];
    }
  }
  return s;
}

inline constexpr auto msg_schedule = make_msg_schedule();

}  // namespace blake3pp::kern
