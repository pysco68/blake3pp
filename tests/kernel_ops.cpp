// Exercises the kernel dispatch seam directly: hash_many is the API the
// SIMD variants (M2) implement with lanes-as-inputs, so its scalar semantics
// are pinned down here as the oracle every variant must match.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <blake3pp/core.hpp>
#include <blake3pp/kernel.hpp>
#include <doctest/doctest.h>

#include "kernel/kernel.hpp"

namespace {

// doctest stringifies a `const char*` as its ADDRESS, not its text, so
// arch names must reach CAPTURE/MESSAGE as a string_view to be readable.
//
// blake3pp::to_string(arch) returns const char* on purpose. Generic code,
// such as CLI11's default-value printer found by ADL, needs implicit
// conversion to std::string, which std::string_view does not provide.
[[nodiscard]] std::string_view arch_name(blake3pp::arch a) noexcept {
  return blake3pp::to_string(a);
}

using namespace blake3pp::kern;

TEST_SUITE("kernel_ops") {

TEST_CASE("arch introspection invariants") {
  const auto compiled = blake3pp::compiled_arches();
  REQUIRE(!compiled.empty());
  CHECK(compiled.back() == blake3pp::arch::scalar);  // fallback always in

  const auto avail = blake3pp::available_arches();
  REQUIRE(!avail.empty());
  CHECK(avail.front() == blake3pp::best_available());
  CHECK(blake3pp::is_available(blake3pp::arch::auto_detect));

  for (const auto a : avail) {
    CAPTURE(arch_name(a));
    CHECK(blake3pp::is_available(a));
    CHECK(std::find(compiled.begin(), compiled.end(), a) != compiled.end());
  }
  // Anything compiled but not available must be a CPU limitation, and
  // resolve() must still hand back a usable table for it.
  for (const auto a : compiled) {
    CHECK(blake3pp::detail::resolve(a) != nullptr);
  }

  // Requesting a variant that is not compiled in (or not runnable) must
  // fall back to a usable table, never fail: on x86 that is neon, on ARM
  // the avx tiers.
  for (const auto a : blake3pp::all_arches()) {
    CAPTURE(arch_name(a));
    const auto* ops = blake3pp::detail::resolve(a);
    REQUIRE(ops != nullptr);
    blake3pp::hasher h{a};
    h.update("fallback check");
    CHECK(h.finalize() ==
          blake3pp::hash(std::string_view{"fallback check"}));
  }

  // Name round trips, and unknown names are rejected.
  for (const auto a : blake3pp::all_arches()) {
    CHECK(blake3pp::arch_from_string(arch_name(a)) == a);
  }
  CHECK(!blake3pp::arch_from_string("bogus").has_value());
  CHECK(!blake3pp::arch_from_string("").has_value());

  // Build-configuration introspection reports coherent values.
  CHECK(!blake3pp::version().empty());
  const std::string_view simd = blake3pp::simd_provider();
  CHECK((simd == "std::simd" || simd == "std::experimental::simd" ||
         simd == "xsimd" || simd == "xvec" ||
         simd == "none (scalar only)" || simd == "none (kernels pin their own)"));
  const std::string_view exec = blake3pp::execution_provider();
  CHECK((exec == "std::execution" || exec == "beman.execution" ||
         exec == "stdexec"));
}

// The order all_arches() and the dispatch preference come from, checked
// against arch.def itself rather than a copy of today's ranks.
TEST_CASE("all_arches() holds every arch.def row once, by ascending rank") {
  struct row {
    blake3pp::arch a;
    unsigned rank;
  };
  constexpr row rows[] = {
#define BLAKE3PP_ARCH(enumerator, name, rank) {blake3pp::arch::enumerator, rank},
#include <blake3pp/detail/arch.def>
#undef BLAKE3PP_ARCH
  };
  const auto rank_of = [&](blake3pp::arch a) {
    const auto* r = std::find_if(std::begin(rows), std::end(rows),
                                 [a](const row& x) { return x.a == a; });
    REQUIRE(r != std::end(rows));
    return r->rank;
  };

  const auto all = blake3pp::all_arches();
  REQUIRE(all.size() == std::size(rows));
  CHECK(all.front() == blake3pp::arch::auto_detect);
  CHECK(all.back() == blake3pp::arch::scalar);
  for (std::size_t i = 1; i < all.size(); ++i) {
    CAPTURE(arch_name(all[i]));
    CHECK(rank_of(all[i - 1]) < rank_of(all[i]));
  }

  // The compiled list keeps the same order.
  const auto compiled = blake3pp::compiled_arches();
  for (std::size_t i = 1; i < compiled.size(); ++i) {
    CAPTURE(arch_name(compiled[i]));
    CHECK(rank_of(compiled[i - 1]) < rank_of(compiled[i]));
  }
}

TEST_CASE("scalar table is populated") {
  CHECK(scalar::ops.variant == blake3pp::arch::scalar);
  CHECK(scalar::ops.simd_degree == 1u);
  CHECK(scalar::ops.compress_in_place != nullptr);
  CHECK(scalar::ops.compress_xof != nullptr);
  CHECK(scalar::ops.hash_many != nullptr);
}

TEST_CASE("compress_xof's first 32 bytes agree with compress_in_place") {
  std::uint8_t block[block_len];
  for (std::size_t i = 0; i < block_len; ++i) {
    block[i] = static_cast<std::uint8_t>(i * 3 + 1);
  }
  std::array<std::uint32_t, 8> cv = iv;
  std::uint8_t wide[64];
  scalar::ops.compress_xof(cv.data(), block, block_len, 42, flag_root, wide);
  scalar::ops.compress_in_place(cv.data(), block, block_len, 42, flag_root);
  for (std::size_t w = 0; w < 8; ++w) {
    // Decode the spec-mandated little-endian bytes explicitly: the old
    // memcpy-into-uint32 read them NATIVE, an endianness bug the s390x
    // lane exposed. The bug was in the TEST, not the kernel (the
    // official-vector suite already proved the kernel's byte stream).
    const std::uint32_t word =
        static_cast<std::uint32_t>(wide[4 * w]) |
        (static_cast<std::uint32_t>(wide[4 * w + 1]) << 8) |
        (static_cast<std::uint32_t>(wide[4 * w + 2]) << 16) |
        (static_cast<std::uint32_t>(wide[4 * w + 3]) << 24);
    CHECK(word == cv[w]);
  }
}

// Every built-in variant through the public checker: the oracle
// comparisons a table of the caller's gets, so the library's own variants
// and a user's kernel are held to one standard. The checker covers
// xof_many and hash_many at every count up to two batches, both call
// shapes, counters across 2^32, and inputs at every address offset from a
// 64-byte boundary (RISC-V lets an implementation refuse a misaligned
// vector access, as the SpacemiT X60 does).
TEST_CASE("every built-in variant passes check_kernel") {
  for (const auto a : blake3pp::all_arches()) {
    if (a == blake3pp::arch::auto_detect || !blake3pp::is_available(a)) {
      continue;
    }
    CAPTURE(arch_name(a));
    const blake3pp::kernel_ops& k = blake3pp::builtin_kernel(a);
    CHECK(k.variant == a);
    const blake3pp::kernel_check result = blake3pp::check_kernel(k);
    CHECK_MESSAGE(result.passed, result.failure);
    CHECK(result.failure.empty());
  }
}

TEST_CASE("builtin_kernel resolves as hasher(arch) does") {
  CHECK(&blake3pp::builtin_kernel() == blake3pp::detail::resolve(
                                           blake3pp::arch::auto_detect));
  CHECK(blake3pp::builtin_kernel().variant == blake3pp::best_available());
  CHECK(&blake3pp::builtin_kernel(blake3pp::arch::scalar) == &scalar::ops);
  CHECK(blake3pp::max_simd_degree() == max_simd_degree);
}

namespace broken {

// The scalar kernel with one fault each: what check_kernel exists to catch.
const blake3pp::kernel_ops& base() {
  return blake3pp::builtin_kernel(blake3pp::arch::scalar);
}

void hash_many_ignores_step(const std::uint8_t* const* inputs, std::size_t n,
                            std::size_t blocks, const std::uint32_t key[8],
                            std::uint64_t counter, bool, std::uint32_t flags,
                            std::uint32_t start, std::uint32_t end,
                            std::uint8_t* out) noexcept {
  base().hash_many(inputs, n, blocks, key, counter, false, flags, start, end,
                   out);
}

void hash_many_drops_last(const std::uint8_t* const* inputs, std::size_t n,
                          std::size_t blocks, const std::uint32_t key[8],
                          std::uint64_t counter, bool step, std::uint32_t flags,
                          std::uint32_t start, std::uint32_t end,
                          std::uint8_t* out) noexcept {
  // Right up to one full batch, wrong past it: a remainder path's bug.
  const std::size_t take = n > base().simd_degree ? n - 1 : n;
  base().hash_many(inputs, take, blocks, key, counter, step, flags, start, end,
                   out);
}

void hash_many_overwrites(const std::uint8_t* const* inputs, std::size_t n,
                          std::size_t blocks, const std::uint32_t key[8],
                          std::uint64_t counter, bool step, std::uint32_t flags,
                          std::uint32_t start, std::uint32_t end,
                          std::uint8_t* out) noexcept {
  base().hash_many(inputs, n, blocks, key, counter, step, flags, start, end,
                   out);
  out[n * 32] = 0;  // one byte past the last CV
}

void xof_many_low_counter(const std::uint32_t cv[8],
                          const std::uint8_t block[64], std::uint32_t len,
                          std::uint64_t counter, std::uint32_t flags,
                          std::uint8_t* out, std::size_t n) noexcept {
  // The high word of the counter dropped: right below 2^32 only.
  for (std::size_t i = 0; i < n; ++i) {
    base().compress_xof(cv, block, len,
                        static_cast<std::uint32_t>(counter + i), flags,
                        out + i * 64);
  }
}

void compress_ignores_flags(std::uint32_t cv[8], const std::uint8_t block[64],
                            std::uint32_t len, std::uint64_t counter,
                            std::uint32_t) noexcept {
  base().compress_in_place(cv, block, len, counter, 0);
}

void compress_overwrites(std::uint32_t cv[8], const std::uint8_t block[64],
                         std::uint32_t len, std::uint64_t counter,
                         std::uint32_t flags) noexcept {
  base().compress_in_place(cv, block, len, counter, flags);
  cv[8] = 0;  // one word past the chaining value
}

void hash_many_wrong_for_context(const std::uint8_t* const* inputs,
                                 std::size_t n, std::size_t blocks,
                                 const std::uint32_t key[8],
                                 std::uint64_t counter, bool step,
                                 std::uint32_t flags, std::uint32_t start,
                                 std::uint32_t end, std::uint8_t* out) noexcept {
  // Right in every mode but key derivation's first stage.
  base().hash_many(inputs, n, blocks, key, counter, step, flags, start, end,
                   out);
  if ((flags & blake3pp::kernel_flags::derive_key_context) != 0 && n > 0) {
    out[0] ^= 1;
  }
}

}  // namespace broken

TEST_CASE("check_kernel names the first fault of a broken table") {
  const auto expect_failure = [](const blake3pp::kernel_ops& k,
                                 std::string_view mentions) {
    const blake3pp::kernel_check result = blake3pp::check_kernel(k);
    CHECK_FALSE(result.passed);
    CHECK_FALSE(static_cast<bool>(result));
    CAPTURE(result.failure);
    CHECK(result.failure.find(mentions) != std::string::npos);
  };
  blake3pp::kernel_ops k = broken::base();

  SUBCASE("a null function") {
    k.xof_many = nullptr;
    expect_failure(k, "xof_many is null");
  }
  SUBCASE("a SIMD degree of zero") {
    k.simd_degree = 0;
    expect_failure(k, "simd_degree 0");
  }
  SUBCASE("auto_detect as the variant") {
    k.variant = blake3pp::arch::auto_detect;
    expect_failure(k, "auto_detect");
  }
  SUBCASE("a SIMD degree that is not a power of two") {
    k.simd_degree = 3;
    expect_failure(k, "not a power of two");
  }
  SUBCASE("compress_in_place writing past the chaining value") {
    k.compress_in_place = &broken::compress_overwrites;
    expect_failure(k, "compress_in_place");
  }
  SUBCASE("hash_many wrong in the context mode only") {
    k.hash_many = &broken::hash_many_wrong_for_context;
    expect_failure(k, "hash_many");
  }
  SUBCASE("a SIMD degree past the build's ceiling") {
    k.simd_degree = blake3pp::max_simd_degree() + 1;
    expect_failure(k, "simd_degree");
  }
  SUBCASE("compress_in_place ignoring its flags") {
    k.compress_in_place = &broken::compress_ignores_flags;
    expect_failure(k, "compress_in_place");
  }
  SUBCASE("xof_many dropping the counter's high word") {
    k.xof_many = &broken::xof_many_low_counter;
    expect_failure(k, "xof_many");
  }
  SUBCASE("hash_many ignoring increment_counter") {
    k.hash_many = &broken::hash_many_ignores_step;
    expect_failure(k, "stepping");
  }
  SUBCASE("hash_many losing an input past one batch") {
    k.hash_many = &broken::hash_many_drops_last;
    expect_failure(k, "hash_many");
  }
  SUBCASE("hash_many writing past its output") {
    k.hash_many = &broken::hash_many_overwrites;
    expect_failure(k, "hash_many");
  }
}

// The entry points that take a table check its shape and refuse a
// malformed one, rather than calling through a null pointer or
// overrunning a batch buffer sized for max_simd_degree().
TEST_CASE("a malformed table is refused where it enters") {
  blake3pp::kernel_ops k = blake3pp::builtin_kernel(blake3pp::arch::scalar);
  const std::array<std::byte, blake3pp::key_size> key{};
  SUBCASE("a null function") { k.hash_many = nullptr; }
  SUBCASE("auto_detect as the variant") {
    k.variant = blake3pp::arch::auto_detect;
  }
  SUBCASE("a SIMD degree that is not a power of two") { k.simd_degree = 3; }
  SUBCASE("a SIMD degree past the ceiling") {
    k.simd_degree = blake3pp::max_simd_degree() * 2;
  }
  CHECK_THROWS_AS(blake3pp::hasher{k}, std::invalid_argument);
  CHECK_THROWS_AS((void)blake3pp::hasher::keyed(key, k),
                  std::invalid_argument);
  CHECK_THROWS_AS((void)blake3pp::hasher::derive_key("ctx", k),
                  std::invalid_argument);
}

TEST_CASE("a hasher runs on a table of the caller's") {
  // A copy of a built-in table is a table of the caller's: the hasher
  // runs on it and reports its variant.
  const blake3pp::kernel_ops k = blake3pp::builtin_kernel();
  blake3pp::hasher mine{k};
  blake3pp::hasher builtin;
  mine.update("abc");
  builtin.update("abc");
  CHECK(mine.finalize() == builtin.finalize());
  CHECK(mine.selected_arch() == k.variant);
  CHECK(blake3pp::detail::kernels(mine) == &k);
}

TEST_CASE("hash_many matches a per-input compress loop") {
  // Four "chunks" of 2 blocks each, deterministic contents.
  constexpr std::size_t num_inputs = 4;
  constexpr std::size_t blocks = 2;
  std::vector<std::uint8_t> data(num_inputs * blocks * block_len);
  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<std::uint8_t>((i * 7 + 3) % 251);
  }
  const std::uint8_t* inputs[num_inputs];
  for (std::size_t i = 0; i < num_inputs; ++i) {
    inputs[i] = data.data() + i * blocks * block_len;
  }

  constexpr std::uint64_t counter = 17;
  std::uint8_t out[num_inputs * out_len];
  scalar::ops.hash_many(inputs, num_inputs, blocks, iv.data(), counter,
                        /*increment_counter=*/true, 0, flag_chunk_start,
                        flag_chunk_end, out);

  for (std::size_t i = 0; i < num_inputs; ++i) {
    CAPTURE(i);
    std::array<std::uint32_t, 8> cv = iv;
    for (std::size_t b = 0; b < blocks; ++b) {
      std::uint32_t flags = 0;
      if (b == 0) flags |= flag_chunk_start;
      if (b == blocks - 1) flags |= flag_chunk_end;
      scalar::ops.compress_in_place(cv.data(), inputs[i] + b * block_len,
                                    static_cast<std::uint32_t>(block_len),
                                    counter + i, flags);
    }
    std::uint8_t expected[out_len];
    for (std::size_t w = 0; w < 8; ++w) {
      for (std::size_t byte = 0; byte < 4; ++byte) {
        expected[4 * w + byte] = static_cast<std::uint8_t>(cv[w] >> (8 * byte));
      }
    }
    CHECK(std::memcmp(out + i * out_len, expected, out_len) == 0);
  }
}

}  // TEST_SUITE

}  // namespace
