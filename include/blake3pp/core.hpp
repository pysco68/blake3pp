#pragma once

/// @file
/// The sequential core: the digest value type, the incremental hasher in
/// its three modes (plain, keyed, derive_key), extended output, and the
/// one-shot functions. Standard library only; allocates only in the
/// std::string-returning conveniences, and in the message of a broken
/// precondition on its way to being thrown.

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <version>

#if defined(__cpp_lib_format)
#include <format>
#endif

#include <blake3pp/dispatch.hpp>

namespace blake3pp {

/// The BLAKE3 chunk granularity in bytes; subtree offloading
/// (hasher::push_subtree_cv, <blake3pp/parallel.hpp>) is expressed in
/// units of this.
inline constexpr std::size_t chunk_size = 1024;
/// The compression block in bytes: the granularity of extended output
/// (each block of the XOF stream is one compression with its own counter).
inline constexpr std::size_t block_size = 64;
/// The default digest length in bytes; extended output continues past it.
inline constexpr std::size_t digest_size = 32;
/// The key length of keyed mode in bytes (hasher::keyed, keyed_hash,
/// hash_file_options::key take exactly this many).
inline constexpr std::size_t key_size = 32;

/// Writes the lowercase hex of any byte sequence into a caller's buffer.
///
/// Neither allocates nor NUL-terminates.
/// @param bytes  The bytes to encode (extended output, a key, a digest).
/// @param out    Receives 2 * `bytes.size()` characters; must be that large.
/// @throws std::length_error if it is not, rather than writing past its
///         end. The lengths reaching this come from files and wires.
void to_hex(std::span<const std::byte> bytes, std::span<char> out);
/// Returns the lowercase hex of any byte sequence as a string.
/// @param bytes  The bytes to encode.
/// @return 2 * `bytes.size()` lowercase hex characters.
[[nodiscard]] std::string to_hex(std::span<const std::byte> bytes);

namespace detail {

// The deepest a BLAKE3 tree gets: a message of at most 2^64 bytes is at
// most 2^54 chunks, so a stack of chaining values, one per level, never
// holds more than 54.
inline constexpr std::size_t max_cv_stack_depth = 54;

// One chunk (up to 1024 bytes) in flight. The final block of a chunk is kept
// buffered rather than compressed eagerly. Its flags (CHUNK_END, possibly
// ROOT) are known only once more input has arrived, or has not.
struct chunk_state {
  std::array<std::uint32_t, 8> cv;
  std::uint64_t chunk_counter;
  std::array<std::uint8_t, 64> block;
  std::uint8_t block_len;
  std::uint8_t blocks_compressed;
};

struct reader_access;

// A string's characters as the bytes the hasher takes.
[[nodiscard]] inline std::span<const std::byte> bytes_of(
    std::string_view s) noexcept {
  return std::as_bytes(std::span{s});
}

}  // namespace detail

/// A 32-byte BLAKE3 digest: a regular value type with constant-time
/// equality and hex round-tripping.
///
/// The digest is the first 32 bytes of the hash's extended output stream.
/// It formats with std::format ("{}" prints the lowercase hex) where the
/// standard library provides `<format>`.
struct digest {
  /// The digest bytes; zero for a default-constructed digest.
  std::array<std::byte, digest_size> bytes{};

  /// Constant-time equality (matching the Rust reference): the safe
  /// default for a value compared in security-sensitive contexts, at
  /// negligible cost.
  friend bool operator==(const digest& lhs, const digest& rhs) noexcept;

  /// Returns the digest as 64 lowercase hex characters.
  [[nodiscard]] std::string to_hex() const;

  /// Returns the digest as 64 lowercase hex characters plus a terminating
  /// NUL, without allocating.
  [[nodiscard]] std::array<char, 65> to_hex_chars() const noexcept;

  /// Parses a digest from 64 hex characters of either case.
  /// @param hex  Exactly 64 hex characters.
  /// @return The digest, or std::nullopt if hex has any other shape.
  [[nodiscard]] static std::optional<digest> from_hex(
      std::string_view hex) noexcept;

  /// Verifies a hex string against this digest in one step.
  ///
  /// The comparison is constant-time, like operator==. Malformed hex
  /// counts as no match.
  /// @param hex  The hex to check, 64 characters of either case.
  /// @return true iff hex parses and denotes exactly this digest.
  [[nodiscard]] bool matches(std::string_view hex) const noexcept;
};

/// Streams BLAKE3's extended output (XOF).
///
/// Obtained from hasher::finalize_xof(). A small value type capturing the
/// root node; copyable, and independent of the hasher afterwards. The
/// stream is seekable in O(1): output block t is one compression with
/// counter t, so positioning to byte 10 GiB costs the same as byte 0. The
/// 32-byte digest is exactly the stream's first 32 bytes.
///
/// BLAKE3's output is at most 2^64 - 1 bytes. Bytes past that are
/// unspecified, as in the reference implementations; consecutive fills
/// still continue one stream, however a request is split.
class output_reader {
 public:
  /// Writes the next `out.size()` bytes of the output stream and advances
  /// past them.
  /// @param out  Any length (see the class for the end of the stream).
  void fill(std::span<std::byte> out) noexcept;

  /// Returns the next N bytes of the stream by value and advances past
  /// them.
  ///
  /// The length is a template argument because it shapes the return type;
  /// runtime lengths use fill().
  /// @tparam N  The number of bytes to take.
  template <std::size_t N>
  [[nodiscard]] std::array<std::byte, N> take() noexcept {
    std::array<std::byte, N> out;
    fill(std::span<std::byte>{out});
    return out;
  }

  /// Positions the stream at an absolute byte offset, in constant time.
  /// @param byte_offset  The offset of the next byte fill() will produce;
  ///                     any value.
  void seek(std::uint64_t byte_offset) noexcept {
    block_counter_ = byte_offset / block_bytes;
    block_offset_ = static_cast<std::uint8_t>(byte_offset % block_bytes);
  }

  /// The byte offset of the next byte fill() will produce. Past byte
  /// 2^64 - 1 it wraps; a debug build asserts instead.
  [[nodiscard]] std::uint64_t position() const noexcept {
    assert(block_counter_ <=
               (std::numeric_limits<std::uint64_t>::max() - block_offset_) /
                   block_bytes &&
           "output_reader::position(): past the end of BLAKE3's output");
    return block_counter_ * block_bytes + block_offset_;
  }

 private:
  friend class hasher;
  friend struct detail::reader_access;
  output_reader() = default;

  static constexpr std::uint64_t block_bytes = 64;

  // Moves the stream on by `bytes` without producing them. The block
  // counter carries, so the position stays one stream past 2^64 - 1, as
  // fill() keeps it.
  void advance(std::uint64_t bytes) noexcept {
    const std::uint64_t offset = block_offset_ + bytes % block_bytes;
    block_counter_ += bytes / block_bytes + offset / block_bytes;
    block_offset_ = static_cast<std::uint8_t>(offset % block_bytes);
  }

  const kernel_ops* ops_ = nullptr;
  std::array<std::uint32_t, 8> input_cv_ = {};
  std::array<std::uint8_t, 64> block_ = {};
  std::uint32_t block_len_ = 0;
  std::uint32_t flags_ = 0;
  // The position, as upstream keeps it: the counter of the output block
  // holding the next byte, and that byte's offset in it. Neither wraps at
  // byte 2^64.
  std::uint64_t block_counter_ = 0;
  std::uint8_t block_offset_ = 0;
  std::uint64_t cached_block_ = 0;
  bool cache_valid_ = false;
  std::array<std::byte, 64> cache_ = {};
};

/// Free-function spelling of output_reader::fill(), so the sequential and
/// the scheduler-taking form (<blake3pp/parallel.hpp>) read alike:
/// fill(r, out) and fill(r, out, sched).
/// @param r    The reader to advance.
/// @param out  Receives the next `out.size()` bytes of r's stream.
inline void fill(output_reader& r, std::span<std::byte> out) noexcept {
  r.fill(out);
}

class hasher;

namespace detail {
// The kernel table a hasher runs on, for the engines that compress on its
// behalf; not public API.
[[nodiscard]] const kernel_ops* kernels(const hasher& h) noexcept;
}  // namespace detail

/// The incremental BLAKE3 hasher: plain, keyed (MAC/PRF) or key-derivation
/// mode, with a non-destructive finalize family.
///
/// A fixed-size, trivially relocatable value, allocating nothing on any
/// path that returns. Every
/// finalize form leaves the hasher usable, so a digest can be taken
/// mid-stream and feeding can continue. An instance is not thread-safe;
/// distinct instances are independent. The chaining-value stack is sized
/// for the spec's maximum input of 2^64 bytes.
///
/// @code
/// blake3pp::hasher h;
/// h.update(header);
/// h.update(body);                      // std::span<const std::byte> or string_view
/// blake3pp::digest d = h.finalize();   // non-destructive
/// auto wide = h.finalize<64>();        // the first 64 bytes of the XOF stream
/// @endcode
class hasher {
 public:
  /// A plain-mode hasher on the best variant the running CPU supports.
  hasher() noexcept : hasher(arch::auto_detect) {}
  /// A plain-mode hasher pinned to a variant.
  /// @param a  The variant to run on; an unavailable one falls back to the
  ///           best available (see selected_arch()).
  explicit hasher(arch a) noexcept;

  /// A hasher running on a kernel table of the caller's
  /// (<blake3pp/kernel.hpp>).
  /// @param kernels  The table; it must stay alive and unchanged while
  ///                 the hasher, a copy of it or an output_reader from
  ///                 it is in use.
  /// @throws std::invalid_argument if the table is malformed: a function
  ///         pointer is null, variant is arch::auto_detect, or
  ///         simd_degree is not a power of two in [1, max_simd_degree()].
  explicit hasher(const kernel_ops& kernels);

  /// A hasher in keyed mode: BLAKE3's MAC/PRF, its replacement for HMAC.
  /// @param key  Exactly key_size bytes, enforced by the span extent.
  /// @param a    The variant to run on.
  [[nodiscard]] static hasher keyed(std::span<const std::byte, key_size> key,
                                    arch a = arch::auto_detect) noexcept;
  /// Keyed mode on a kernel table of the caller's, as for
  /// hasher(const kernel_ops&).
  /// @param key      Exactly key_size bytes.
  /// @param kernels  The table, with the constructor's lifetime rule.
  /// @throws std::invalid_argument if the table is malformed.
  [[nodiscard]] static hasher keyed(std::span<const std::byte, key_size> key,
                                    const kernel_ops& kernels);

  /// A hasher in key-derivation mode: the input is the key material, and
  /// the output is a subkey bound to context.
  ///
  /// The context string should be hardcoded, globally unique and
  /// application-specific (see the BLAKE3 spec); it is not a secret.
  /// @param context  The domain-separation string.
  /// @param a        The variant to run on.
  [[nodiscard]] static hasher derive_key(std::string_view context,
                                         arch a = arch::auto_detect) noexcept;
  /// Key-derivation mode on a kernel table of the caller's, as for
  /// hasher(const kernel_ops&).
  /// @param context  The domain-separation string.
  /// @param kernels  The table, with the constructor's lifetime rule.
  /// @throws std::invalid_argument if the table is malformed.
  [[nodiscard]] static hasher derive_key(std::string_view context,
                                         const kernel_ops& kernels);

  /// Absorbs the next bytes of the message.
  /// @param input  Any length, including zero.
  void update(std::span<const std::byte> input) noexcept;
  /// Absorbs the next bytes of the message, given as text.
  /// @param input  The bytes of the string, not including any terminator.
  void update(std::string_view input) noexcept;

  /// Absorbs the rest of the message: the caller states that nothing
  /// follows these bytes.
  ///
  /// update() has to hold the message's final chunk back, because the node
  /// that carries BLAKE3's ROOT flag is the final chunk for a one-chunk
  /// message and the top parent for any longer one, and only the caller
  /// knows which it will be. Told that the message ends here, the final
  /// chunk joins a wide batch instead of being compressed a block at a
  /// time, which on a message of a few chunks is a large share of its
  /// time: 8 KiB messages 2.04 -> 2.83 GiB/s on the AVX2 kernel (Zen 3+,
  /// ABBA, best of 5; docs/performance.md, "What was tried").
  ///
  /// The statement is not binding: a further update() simply means the
  /// message did not end here, and the held subtree goes back on the stack
  /// as update() would have left it. The digest is the same either way;
  /// what is lost is the batching this call bought.
  /// @param input  Any length, including zero.
  void update_last(std::span<const std::byte> input) noexcept;
  /// Absorbs the rest of the message, given as text (see update_last()).
  /// @param input  The bytes of the string, not including any terminator.
  void update_last(std::string_view input) noexcept;

  /// The digest of everything absorbed so far; the hasher stays usable.
  [[nodiscard]] digest finalize() const noexcept;

  /// Extended output: fills out with the first `out.size()` bytes of the
  /// output stream, of which the digest is the first 32.
  /// @param out  Any length.
  void finalize(std::span<std::byte> out) const noexcept;
  /// Extended output as a seekable stream, independent of the hasher
  /// afterwards.
  [[nodiscard]] output_reader finalize_xof() const noexcept;

  /// Extended output by value: the first N bytes of the output stream.
  ///
  /// The length is a template argument because it shapes the return type;
  /// runtime lengths go through the span overload or finalize_xof().
  /// @tparam N  The number of bytes to return.
  template <std::size_t N>
  [[nodiscard]] std::array<std::byte, N> finalize() const noexcept {
    std::array<std::byte, N> out;
    finalize(std::span<std::byte>{out});
    return out;
  }

  /// Returns the hasher to its just-constructed state, keeping its mode,
  /// key and variant.
  void reset() noexcept;

  /// Total bytes absorbed since construction or reset, subtrees pushed
  /// through push_subtree_cv() included.
  [[nodiscard]] std::uint64_t count() const noexcept;

  /// The variant this hasher actually runs on (auto_detect resolved).
  [[nodiscard]] arch selected_arch() const noexcept;

  /// Expert seam for externally computed subtrees, used by the parallel
  /// engine and the I/O pipeline: absorbs the root chaining value of a
  /// subtree covering subtree_chunks complete chunks.
  ///
  /// @pre subtree_chunks is a power of two, at least 1.
  /// @pre The hasher sits on a chunk boundary: count() is a multiple of
  ///      chunk_size. A full chunk still open from update() is closed out
  ///      here, since the subtree proves it is not the last.
  /// @pre The current chunk position is subtree_chunks-aligned.
  /// @pre At least one byte of the message follows the subtree; it must
  ///      not contain the final chunk.
  /// @pre The message stays within BLAKE3's 2^64 bytes, at most 2^54
  ///      chunks in total, which is what the chaining-value stack holds.
  /// The first three are checked in every build and throw
  /// std::invalid_argument: a size that is not a power of two, or a
  /// position the subtree cannot cover, divides by zero or indexes the
  /// chaining-value stack out of bounds, and a hasher part-way through a
  /// chunk would hash those bytes at the wrong position -- a wrong digest
  /// with nothing to see. The last two cannot be checked here: only the
  /// caller knows where the message ends and under which key the subtree
  /// was hashed.
  /// The subtree must have been hashed under this hasher's key_words() and
  /// mode_flags() so keyed and derive_key modes propagate.
  /// @param cv              The subtree's root chaining value.
  /// @param subtree_chunks  The number of complete chunks it covers.
  /// @throws std::invalid_argument if the subtree's size or position
  ///         cannot be what it claims.
  void push_subtree_cv(std::span<const std::uint32_t, 8> cv,
                       std::uint64_t subtree_chunks);

  /// Expert observer pairing with push_subtree_cv(): the key schedule
  /// external subtree computation must hash under.
  [[nodiscard]] std::span<const std::uint32_t, 8> key_words() const noexcept {
    return key_words_;
  }
  /// Expert observer pairing with push_subtree_cv(): the domain flags
  /// external subtree computation must hash under.
  [[nodiscard]] std::uint32_t mode_flags() const noexcept {
    return base_flags_;
  }

 private:
  friend const kernel_ops* detail::kernels(const hasher& h) noexcept;
  hasher(const kernel_ops* ops, std::span<const std::uint32_t, 8> key,
         std::uint32_t base_flags) noexcept;
  static hasher derive_key_on(std::string_view context,
                              const kernel_ops* ops) noexcept;

  void push_cv(std::span<const std::uint32_t, 8> cv,
               std::uint64_t total_chunks,
               std::uint64_t subtree_chunks) noexcept;
  void close_full_chunk() noexcept;
  void resume_held() noexcept;

  const kernel_ops* ops_;
  std::array<std::uint32_t, 8> key_words_;
  std::uint32_t base_flags_;
  detail::chunk_state chunk_;
  std::array<std::array<std::uint32_t, 8>, detail::max_cv_stack_depth>
      cv_stack_;
  std::uint8_t cv_stack_len_;
  // update_last() leaves the message's rightmost subtree here instead of
  // on the stack: it is the right child of the root parent, the node the
  // ROOT flag belongs to. While it is held, the chunk state is spent and
  // finalization starts from this CV rather than from an open chunk. Its
  // size is what putting it back on the stack costs, which is what a
  // further update() does.
  bool right_held_;
  std::uint64_t right_chunks_;
  std::array<std::uint32_t, 8> right_cv_;
};

inline const kernel_ops* detail::kernels(const hasher& h) noexcept {
  return h.ops_;
}

/// One-shot hash of a byte sequence.
/// @param input  Any length.
/// @param a      The variant to run on, as hasher(arch) takes it: auto_detect,
///               and a variant this CPU lacks, run on the best available.
[[nodiscard]] digest hash(std::span<const std::byte> input,
                          arch a = arch::auto_detect) noexcept;
/// One-shot hash of a string's bytes.
/// @param input  The bytes of the string, not including any terminator.
/// @param a      The variant to run on.
[[nodiscard]] digest hash(std::string_view input,
                          arch a = arch::auto_detect) noexcept;

/// One-shot keyed hash: the MAC/PRF of input under a 32-byte key.
/// @param key    Exactly key_size bytes, enforced by the span extent.
/// @param input  Any length.
/// @param a      The variant to run on.
[[nodiscard]] digest keyed_hash(std::span<const std::byte, key_size> key,
                                std::span<const std::byte> input,
                                arch a = arch::auto_detect) noexcept;
/// One-shot keyed hash of a string's bytes.
/// @param key    Exactly key_size bytes.
/// @param input  The bytes of the string.
/// @param a      The variant to run on.
[[nodiscard]] digest keyed_hash(std::span<const std::byte, key_size> key,
                                std::string_view input,
                                arch a = arch::auto_detect) noexcept;

/// One-shot key derivation: 32 bytes derived from key_material, bound to a
/// hardcoded, application-unique context (see hasher::derive_key).
/// @param context       The domain-separation string; not a secret.
/// @param key_material  The secret to derive from.
/// @param a             The variant to run on.
[[nodiscard]] digest derive_key(std::string_view context,
                                std::span<const std::byte> key_material,
                                arch a = arch::auto_detect) noexcept;
/// One-shot key derivation from a string's bytes.
/// @param context       The domain-separation string; not a secret.
/// @param key_material  The secret to derive from.
/// @param a             The variant to run on.
[[nodiscard]] digest derive_key(std::string_view context,
                                std::string_view key_material,
                                arch a = arch::auto_detect) noexcept;

namespace detail {
// Reduces a power-of-2 subtree (>= 2 complete chunks) to its root CV using
// the given kernel table, key schedule and mode flags (take them from the
// destination hasher's key_words() and mode_flags()). Thread-safe and
// allocation-free; the bridge the parallel engine schedules over.
void compress_subtree_cv(const kernel_ops* ops, const std::byte* data,
                         std::size_t num_chunks, std::uint64_t chunk_counter,
                         std::span<const std::uint32_t, 8> key,
                         std::uint32_t base_flags,
                         std::span<std::uint32_t, 8> out_cv) noexcept;

// The same reduction stopped at its last lane-filling generation: writes
// min(num_chunks, simd_degree(ops)) chaining values of equal-sized
// adjacent subtrees to out_cvs, left to right, and returns the count. The
// caller folds them with other parts' so the remaining generations run
// lanes-wide too. Same contract as compress_subtree_cv otherwise.
// @pre out_cvs.size() >= simd_degree(ops).
std::size_t compress_subtree_cvs(const kernel_ops* ops,
                                 const std::byte* data, std::size_t num_chunks,
                                 std::uint64_t chunk_counter,
                                 std::span<const std::uint32_t, 8> key,
                                 std::uint32_t base_flags,
                                 std::span<std::array<std::uint32_t, 8>> out_cvs) noexcept;

// How many inputs the table hashes per lane-filling hash_many step: 1 for
// the scalar kernel, the SIMD width otherwise.
[[nodiscard]] std::size_t simd_degree(const kernel_ops* ops) noexcept;

// Reduces cvs.size() chaining values of equal-sized, adjacent subtrees
// (left to right) to the CV of their common ancestor, one generation at a
// time, lanes-wide. Never the root, so no ROOT flag. cvs is scratch and is
// clobbered. Same key and flags contract as compress_subtree_cv; take them
// from the destination hasher's key_words() and mode_flags(). Thread-safe
// and allocation-free.
// @pre cvs.size() is a power of two, at least 2. Checked in every build:
//      an odd count would drop the chaining value that had no sibling, for
//      a digest over fewer subtrees than it was given.
// @throws std::logic_error if it is not.
void fold_sibling_cvs(const kernel_ops* ops,
                      std::span<std::array<std::uint32_t, 8>> cvs,
                      std::span<const std::uint32_t, 8> key,
                      std::uint32_t base_flags,
                      std::span<std::uint32_t, 8> out_cv);

// One parent node: the chaining value of the subtree whose children have
// these CVs. Never the root, so no ROOT flag. Same key and flags contract
// as compress_subtree_cv (take them from the destination hasher's
// key_words() and mode_flags()); thread-safe and allocation-free.
// out_cv may alias left or right: both children are copied into the parent
// block before anything is written back.
void parent_cv(const kernel_ops* ops,
               std::span<const std::uint32_t, 8> left,
               std::span<const std::uint32_t, 8> right,
               std::span<const std::uint32_t, 8> key,
               std::uint32_t base_flags,
               std::span<std::uint32_t, 8> out_cv) noexcept;

// The parallel fill's way of placing a segment's reader: from where the
// reader is, by block counter, never by byte arithmetic that would wrap
// at 2^64.
struct reader_access {
  static void advance(output_reader& r, std::uint64_t bytes) noexcept {
    r.advance(bytes);
  }
};
}  // namespace detail

}  // namespace blake3pp

#if defined(__cpp_lib_format)
/// std::format support: "{}" prints the lowercase hex digest.
template <>
struct std::formatter<blake3pp::digest> : std::formatter<std::string_view> {
  template <class FormatContext>
  auto format(const blake3pp::digest& d, FormatContext& ctx) const {
    const std::array<char, 65> hex = d.to_hex_chars();
    return std::formatter<std::string_view>::format(
        std::string_view(hex.data(), 2 * blake3pp::digest_size), ctx);
  }
};
#endif
