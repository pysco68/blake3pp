// The public kernel seam (<blake3pp/kernel.hpp>): the shape check every
// entry point that takes a table runs, the built-in tables, and
// check_kernel(), which compares a table against the scalar kernel.

#include <blake3pp/kernel.hpp>

#include <blake3pp/core.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/kernel.hpp"

namespace blake3pp {
namespace {

// Why a table is malformed, or empty when it is not.
std::string shape_fault(const kernel_ops& k) {
  if (k.compress_in_place == nullptr) {
    return "compress_in_place is null";
  }
  if (k.compress_xof == nullptr) {
    return "compress_xof is null";
  }
  if (k.xof_many == nullptr) {
    return "xof_many is null";
  }
  if (k.hash_many == nullptr) {
    return "hash_many is null";
  }
  if (k.variant == arch::auto_detect) {
    return "variant is auto_detect, which names no instruction set";
  }
  if (k.simd_degree < 1 || k.simd_degree > kern::max_simd_degree) {
    return "simd_degree " + std::to_string(k.simd_degree) +
           " is outside [1, " + std::to_string(kern::max_simd_degree) + "]";
  }
  if (!std::has_single_bit(k.simd_degree)) {
    return "simd_degree " + std::to_string(k.simd_degree) +
           " is not a power of two";
  }
  return {};
}

std::string hex(std::uint64_t v) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string s;
  do {
    s.insert(s.begin(), digits[v % 16]);
    v /= 16;
  } while (v != 0);
  return "0x" + s;
}

// Deterministic, not periodic in any power of two below 251.
std::vector<std::uint8_t> pattern(std::size_t n, unsigned seed) {
  std::vector<std::uint8_t> v(n);
  for (std::size_t i = 0; i < n; ++i) {
    v[i] = static_cast<std::uint8_t>((i * 31 + seed * 7 + 3) % 251);
  }
  return v;
}

// Output buffers carry this many guard bytes past the end, filled with a
// marker, so a kernel that writes past its output is caught too; a
// chaining value carries guard_words.
constexpr std::size_t guard = 64;
constexpr std::uint8_t marker = 0xee;
constexpr std::size_t guard_words = guard / 4;
constexpr std::uint32_t marker_word = 0xeeeeeeeeu;

// A chaining value with its guard words.
using guarded_cv = std::array<std::uint32_t, 8 + guard_words>;

guarded_cv guarded(const std::array<std::uint32_t, 8>& cv) {
  guarded_cv g;
  g.fill(marker_word);
  std::copy(cv.begin(), cv.end(), g.begin());
  return g;
}

class checker {
 public:
  explicit checker(const kernel_ops& k) : k_(k) {}

  kernel_check run() {
    if (std::string fault = shape_fault(k_); !fault.empty()) {
      return {.passed = false, .failure = "table: " + std::move(fault)};
    }
    compress();
    if (!failure_.empty()) return result();
    xof_many();
    if (!failure_.empty()) return result();
    hash_many();
    if (!failure_.empty()) return result();
    offsets();
    if (!failure_.empty()) return result();
    messages();
    return result();
  }

 private:
  const kernel_ops& k_;
  const kernel_ops& ref_ = kern::scalar::ops;
  std::string failure_;

  kernel_check result() const {
    return {.passed = failure_.empty(), .failure = failure_};
  }

  void fail(std::string what) {
    if (failure_.empty()) {
      failure_ = std::move(what);
    }
  }

  // The keys the kernels see: the IV, and one that is not.
  static const std::array<std::array<std::uint32_t, 8>, 2>& keys() {
    static const std::array<std::array<std::uint32_t, 8>, 2> k = {
        kernel_iv,
        std::array<std::uint32_t, 8>{0x03020100u, 0x07060504u, 0x0b0a0908u,
                                     0x0f0e0d0cu, 0x13121110u, 0x17161514u,
                                     0x1b1a1918u, 0x1f1e1d1cu}};
    return k;
  }

  // Counters on both sides of the 32-bit boundary, whose high word only a
  // 64-bit counter path gets right.
  static constexpr std::array<std::uint64_t, 5> counters = {
      0, 1, 0xffffffffull, 0x100000000ull, 0x123456789abull};

  // Flag sets for a single compression: each flag appears, in the
  // combinations the library forms.
  static constexpr std::array<std::uint32_t, 9> flag_sets = {
      0,
      kernel_flags::chunk_start,
      kernel_flags::chunk_end,
      kernel_flags::chunk_start | kernel_flags::chunk_end |
          kernel_flags::root,
      kernel_flags::parent,
      kernel_flags::parent | kernel_flags::root,
      kernel_flags::keyed_hash | kernel_flags::chunk_start,
      kernel_flags::derive_key_context | kernel_flags::chunk_start |
          kernel_flags::chunk_end | kernel_flags::root,
      kernel_flags::derive_key_material | kernel_flags::parent};

  static std::string case_name(std::string_view fn, std::uint32_t len,
                               std::uint64_t counter, std::uint32_t flags,
                               std::size_t key) {
    return std::string(fn) + ": len " + std::to_string(len) + ", counter " +
           hex(counter) + ", flags " + hex(flags) +
           (key == 0 ? ", key iv" : ", key not iv");
  }

  void compress() {
    const auto bytes = pattern(block_size, 1);
    for (std::uint32_t len = 0; len <= block_size; ++len) {
      // The bytes past len are zero, as the library passes them.
      std::array<std::uint8_t, block_size> block{};
      std::copy_n(bytes.begin(), len, block.begin());
      for (const std::uint64_t counter : counters) {
        for (const std::uint32_t flags : flag_sets) {
          for (std::size_t key = 0; key < keys().size(); ++key) {
            guarded_cv want = guarded(keys()[key]);
            guarded_cv got = guarded(keys()[key]);
            ref_.compress_in_place(want.data(), block.data(), len, counter,
                                   flags);
            k_.compress_in_place(got.data(), block.data(), len, counter,
                                 flags);
            if (got != want) {
              return fail(case_name("compress_in_place", len, counter, flags,
                                    key) +
                          ": the chaining value differs");
            }
            std::vector<std::uint8_t> want_out(64 + guard, marker);
            std::vector<std::uint8_t> got_out(64 + guard, marker);
            ref_.compress_xof(keys()[key].data(), block.data(), len, counter,
                              flags, want_out.data());
            k_.compress_xof(keys()[key].data(), block.data(), len, counter,
                            flags, got_out.data());
            if (got_out != want_out) {
              return fail(case_name("compress_xof", len, counter, flags, key) +
                          ": the output differs");
            }
          }
        }
      }
    }
  }

  void xof_many() {
    const auto bytes = pattern(block_size, 2);
    const std::size_t most = 4 * k_.simd_degree + 3;
    for (const std::uint32_t len : {std::uint32_t{0}, std::uint32_t{1},
                                    std::uint32_t{block_size}}) {
      std::array<std::uint8_t, block_size> block{};
      std::copy_n(bytes.begin(), len, block.begin());
      // From 0, and across 2^32 within one call.
      for (const std::uint64_t counter :
           {std::uint64_t{0}, std::uint64_t{0xffffffffull - 2}}) {
        for (const std::uint32_t flags :
             {kernel_flags::root,
              kernel_flags::root | kernel_flags::chunk_start |
                  kernel_flags::chunk_end,
              kernel_flags::root | kernel_flags::parent |
                  kernel_flags::keyed_hash}) {
          for (std::size_t n = 1; n <= most; ++n) {
            std::vector<std::uint8_t> want(n * 64 + guard, marker);
            std::vector<std::uint8_t> got(n * 64 + guard, marker);
            for (std::size_t t = 0; t < n; ++t) {
              ref_.compress_xof(keys()[1].data(), block.data(), len,
                                counter + t, flags, want.data() + t * 64);
            }
            k_.xof_many(keys()[1].data(), block.data(), len, counter, flags,
                        got.data(), n);
            if (got != want) {
              return fail("xof_many: " + std::to_string(n) + " blocks, len " +
                          std::to_string(len) + ", counter " + hex(counter) +
                          ", flags " + hex(flags) +
                          ": the output differs from compress_xof per block");
            }
          }
        }
      }
    }
  }

  // One hash_many call compared with the scalar kernel's.
  bool hash_many_case(std::span<const std::uint8_t* const> inputs,
                      std::size_t blocks, std::size_t key,
                      std::uint64_t counter, bool step, std::uint32_t flags,
                      std::uint32_t start, std::uint32_t end,
                      std::string_view shape) {
    const std::size_t n = inputs.size();
    std::vector<std::uint8_t> want(n * 32 + guard, marker);
    std::vector<std::uint8_t> got(n * 32 + guard, marker);
    ref_.hash_many(inputs.data(), n, blocks, keys()[key].data(), counter, step,
                   flags, start, end, want.data());
    k_.hash_many(inputs.data(), n, blocks, keys()[key].data(), counter, step,
                 flags, start, end, got.data());
    if (got == want) {
      return true;
    }
    fail("hash_many: " + std::string(shape) + ", " + std::to_string(n) +
         " inputs of " + std::to_string(blocks) + " blocks, counter " +
         hex(counter) + (step ? " stepping" : " fixed") + ", flags " +
         hex(flags) + "/" + hex(start) + "/" + hex(end) +
         (key == 0 ? ", key iv" : ", key not iv") + ": the output differs");
    return false;
  }

  void hash_many() {
    constexpr std::size_t chunk_blocks = chunk_size / block_size;
    const std::size_t most = 2 * kern::max_simd_degree;
    const auto data = pattern(most * chunk_size, 3);
    std::vector<const std::uint8_t*> inputs(most);
    std::vector<const std::uint8_t*> parent_inputs(most);
    for (std::size_t n = 1; n <= most; ++n) {
      for (std::size_t i = 0; i < n; ++i) {
        inputs[i] = data.data() + i * chunk_size;
      }
      // Parent blocks packed end to end in a buffer of exactly their size,
      // as the library lays CVs out, so that a sanitizer build sees a read
      // past the last one.
      const std::vector<std::uint8_t> parents(data.data(),
                                              data.data() + n * block_size);
      for (std::size_t i = 0; i < n; ++i) {
        parent_inputs[i] = parents.data() + i * block_size;
      }
      const std::span<const std::uint8_t* const> in(inputs.data(), n);
      const std::span<const std::uint8_t* const> parent_in(
          parent_inputs.data(), n);
      for (std::size_t key = 0; key < keys().size(); ++key) {
        // The chunk shape, with each mode's base flag, from 0 and across
        // 2^32.
        for (const std::uint32_t base :
             {std::uint32_t{0}, kernel_flags::keyed_hash,
              kernel_flags::derive_key_context,
              kernel_flags::derive_key_material}) {
          for (const std::uint64_t counter :
               {std::uint64_t{0}, std::uint64_t{0xffffffffull - 3}}) {
            if (!hash_many_case(in, chunk_blocks, key, counter, true, base,
                                kernel_flags::chunk_start,
                                kernel_flags::chunk_end, "chunk shape")) {
              return;
            }
          }
          // The parent shape: one block of two CVs each, counter 0.
          if (!hash_many_case(parent_in, 1, key, 0, false,
                              kernel_flags::parent | base, 0, 0,
                              "parent shape")) {
            return;
          }
        }
        // Beyond the library's shapes: a fixed counter that is not 0, and
        // a block count between one and a chunk.
        if (!hash_many_case(in, 3, key, 0x100000005ull, false, 0,
                            kernel_flags::chunk_start, 0, "general") ||
            !hash_many_case(in, 3, key, 9, true, 0, 0,
                            kernel_flags::chunk_end, "general")) {
          return;
        }
      }
    }
  }

  // Inputs at every address offset from a 64-byte boundary: the callers'
  // buffers carry no alignment.
  void offsets() {
    constexpr std::size_t chunk_blocks = chunk_size / block_size;
    const std::size_t n = std::min<std::size_t>(k_.simd_degree + 1,
                                                2 * kern::max_simd_degree);
    const std::size_t stride = chunk_size + 1;
    std::vector<std::uint8_t> storage = pattern(64 + n * stride + 64, 4);
    const auto addr = reinterpret_cast<std::uintptr_t>(storage.data());
    const std::uint8_t* const base = storage.data() + (64 - addr % 64) % 64;
    std::vector<const std::uint8_t*> inputs(n);
    for (std::size_t offset = 1; offset < 64; ++offset) {
      for (std::size_t i = 0; i < n; ++i) {
        inputs[i] = base + offset + i * stride;
      }
      for (const std::size_t blocks : {std::size_t{1}, chunk_blocks}) {
        if (!hash_many_case(inputs, blocks, 0, 3, true, 0,
                            kernel_flags::chunk_start, kernel_flags::chunk_end,
                            "input offset " + std::to_string(offset))) {
          return;
        }
      }
      guarded_cv want = guarded(kernel_iv);
      guarded_cv got = guarded(kernel_iv);
      constexpr auto full = static_cast<std::uint32_t>(block_size);
      ref_.compress_in_place(want.data(), inputs[0], full, 9,
                             kernel_flags::chunk_start);
      k_.compress_in_place(got.data(), inputs[0], full, 9,
                           kernel_flags::chunk_start);
      if (got != want) {
        return fail("compress_in_place: input offset " +
                    std::to_string(offset) + ": the chaining value differs");
      }
    }
  }

  // Whole messages through a hasher, in one update and in pieces, against
  // the same through the scalar kernel: the tree code's use of the table,
  // which no single-function case covers.
  void messages() {
    const std::size_t leaf = 2 * k_.simd_degree * chunk_size;
    std::vector<std::size_t> sizes = {0,         1,          block_size - 1,
                                      block_size, block_size + 1,
                                      chunk_size - 1, chunk_size,
                                      chunk_size + 1, 2 * chunk_size,
                                      leaf - 1,  leaf,       leaf + 1,
                                      4 * leaf + chunk_size + 7,
                                      (1u << 20) + 13};
    const auto data = pattern(sizes.back(), 5);
    std::array<std::byte, key_size> key;
    for (std::size_t i = 0; i < key.size(); ++i) {
      key[i] = static_cast<std::byte>(i * 9 + 1);
    }
    constexpr std::string_view context = "blake3pp check_kernel 2026-10-26";
    for (const std::size_t size : sizes) {
      const std::span<const std::byte> msg(
          reinterpret_cast<const std::byte*>(data.data()), size);
      for (int mode = 0; mode < 3; ++mode) {
        const auto make = [&](const kernel_ops& t) {
          switch (mode) {
            case 1: return hasher::keyed(key, t);
            case 2: return hasher::derive_key(context, t);
            default: return hasher{t};
          }
        };
        for (const bool pieces : {false, true}) {
          hasher want = make(ref_);
          hasher got = make(k_);
          if (pieces) {
            // Pieces that straddle every chunk and leaf boundary.
            for (std::size_t at = 0; at < size; at += 4097) {
              const auto part =
                  msg.subspan(at, std::min<std::size_t>(4097, size - at));
              want.update(part);
              got.update(part);
            }
          } else {
            want.update(msg);
            got.update(msg);
          }
          std::array<std::byte, 1000> want_out;
          std::array<std::byte, 1000> got_out;
          want.finalize_xof().fill(want_out);
          got.finalize_xof().fill(got_out);
          if (got_out != want_out) {
            static constexpr std::array<std::string_view, 3> modes = {
                "plain", "keyed", "derive_key"};
            return fail("hasher: " + std::to_string(size) + "-byte message, " +
                        std::string(modes[static_cast<std::size_t>(mode)]) +
                        (pieces ? ", in 4097-byte updates" : ", one update") +
                        ": the hash or its extended output differs");
          }
        }
      }
    }
    // A context string of many chunks: key derivation's first stage, which
    // reaches hash_many in the context mode only when the context is long.
    std::string long_context(4 * leaf + chunk_size + 3, '\0');
    for (std::size_t i = 0; i < long_context.size(); ++i) {
      long_context[i] = static_cast<char>('a' + i % 26);
    }
    hasher want = hasher::derive_key(long_context, ref_);
    hasher got = hasher::derive_key(long_context, k_);
    want.update("material");
    got.update("material");
    if (got.finalize() != want.finalize()) {
      fail("hasher: derive_key with a " +
           std::to_string(long_context.size()) +
           "-byte context: the derived key differs");
    }
  }
};

}  // namespace

namespace detail {

const kernel_ops* checked_kernels(const kernel_ops& k, const char* who) {
  if (std::string fault = shape_fault(k); !fault.empty()) {
    throw std::invalid_argument(std::string("blake3pp::") + who +
                                ": the kernel table's " + fault);
  }
  return &k;
}

}  // namespace detail

std::size_t max_simd_degree() noexcept { return kern::max_simd_degree; }

const kernel_ops& builtin_kernel(arch a) noexcept {
  return *detail::resolve(a);
}

kernel_check check_kernel(const kernel_ops& k) { return checker(k).run(); }

}  // namespace blake3pp
