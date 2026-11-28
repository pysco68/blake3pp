#pragma once

// The dispatch boundary between arch-agnostic code and per-architecture
// kernels. kernel.cpp is compiled once per variant (see
// cmake/ArchKernels.cmake) with -DBLAKE3PP_ARCH_NS=<name> and that variant's
// -m flags; each compilation exports exactly one symbol table,
// blake3pp::kern::<name>::ops.
//
// Everything that crosses this boundary is flat: byte pointers and uint32
// words. SIMD vector types must never appear here; their ABI (width,
// registers) changes with the -m flags of the defining TU, so passing one
// across TUs compiled with different flags is undefined behavior in practice.

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include <blake3pp/dispatch.hpp>  // arch: each table names its variant
#include <blake3pp/kernel.hpp>

namespace blake3pp::kern {

inline constexpr std::uint32_t block_len = 64;
inline constexpr std::size_t chunk_len = 1024;
inline constexpr std::size_t out_len = 32;

// Upper bound on any variant's simd_degree in THIS build, 16 u32 lanes for
// AVX-512. It sizes the caller-side staging buffers for hash_many batches,
// and with them the subtree sweep's (core/subtree.hpp).
//
// The build system defines it from BLAKE3PP_MAX_SIMD_DEGREE on
// blake3pp::features, which the kernel objects link and the library
// propagates, so every TU in a build agrees on the value. A target whose
// widest kernel is narrower lowers it and pays smaller buffers, and each
// kernel TU static_asserts its own degree against it.
//
// Not an inline variable. With internal linkage each TU owns its copy,
// and the code whose layout depends on it (core/subtree.hpp) takes it as
// a template argument, so a TU compiled with another value gets other
// functions, not another definition of the same ones.
#if defined(BLAKE3PP_MAX_SIMD_DEGREE)
constexpr std::size_t max_simd_degree = BLAKE3PP_MAX_SIMD_DEGREE;
#else
constexpr std::size_t max_simd_degree = 16;
#endif

// Callers hand hash_many up to TWO batches worth of inputs at once (the
// subtree leaf granularity); bounds the batch-shaped staging buffers.
constexpr std::size_t max_batch_inputs = 2 * max_simd_degree;

// BLAKE3 IV (identical to BLAKE2s / SHA-256's first eight constants) and
// the domain-separation flags, under the names the kernels use.
inline constexpr const std::array<std::uint32_t, 8>& iv = kernel_iv;
inline constexpr std::uint32_t flag_chunk_start = kernel_flags::chunk_start;
inline constexpr std::uint32_t flag_chunk_end = kernel_flags::chunk_end;
inline constexpr std::uint32_t flag_parent = kernel_flags::parent;
inline constexpr std::uint32_t flag_root = kernel_flags::root;
inline constexpr std::uint32_t flag_keyed_hash = kernel_flags::keyed_hash;
inline constexpr std::uint32_t flag_derive_key_context =
    kernel_flags::derive_key_context;
inline constexpr std::uint32_t flag_derive_key_material =
    kernel_flags::derive_key_material;

// The kernel ABI is flat, std::uint8_t* as a C interface would be, while
// the library's own surface is std::byte. These return the same address
// as the other type. Reading and writing through it is valid because
// std::uint8_t is unsigned char, which may access any object's bytes; an
// implementation could make it a distinct type, which the assertion
// rules out.
static_assert(std::is_same_v<std::uint8_t, unsigned char>,
              "the kernel ABI reads std::byte storage through std::uint8_t");
[[nodiscard]] inline const std::uint8_t* kernel_bytes(
    const std::byte* p) noexcept {
  return reinterpret_cast<const std::uint8_t*>(p);
}
[[nodiscard]] inline std::uint8_t* kernel_bytes(std::byte* p) noexcept {
  return reinterpret_cast<std::uint8_t*>(p);
}

// Per-variant entry points. POD, constexpr-initialized in each kernel TU:
// no heap, no vtable, no dynamic registration. One predicted indirect call
// per >=1 KiB of work; everything behind it inlines under the variant's own
// flags. The table's definition is public (<blake3pp/kernel.hpp>); the
// kernels and their callers keep this spelling.
using kernel_ops = blake3pp::kernel_ops;

// Per-variant tables are declared where they are consumed: dispatch.cpp
// expands the build-generated blake3pp_kernel_registry.inc into extern
// declarations for every registered variant, so no hand-maintained list
// exists here. Only the always-present scalar oracle is declared for
// direct use (tests pin its semantics as the reference for every variant).
namespace scalar {
extern const kernel_ops ops;
}

}  // namespace blake3pp::kern

namespace blake3pp::detail {
// The table, if it is one the library accepts (kernel_ops' shape rule);
// std::invalid_argument naming `who` otherwise.
[[nodiscard]] const kernel_ops* checked_kernels(const kernel_ops& k,
                                                const char* who);

}  // namespace blake3pp::detail
