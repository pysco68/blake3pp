#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <blake3pp/core.hpp>
#include <blake3pp/detail/exec/ex_compat.hpp>
#include <blake3pp/dispatch.hpp>
#include <blake3pp/kernel.hpp>
#include <blake3pp/parallel.hpp>
#include "spec_input.hpp"
#include "execution/bulk_chunk.hpp"
#include "kernel/kernel.hpp"  // max_simd_degree, for the static_assert below
#include <blake3pp/trace.hpp>
#include <doctest/doctest.h>

#include <system_error>

#if defined(BLAKE3PP_EXECUTION_STDEXEC) && defined(__APPLE__)
#include <exec/libdispatch_queue.hpp>
#endif

namespace {

// A part is the unit one agent takes, and window_compress's grouped fold
// assumes a part leaves exactly one kernel batch of chaining values per
// call (compress.hpp's fold_group_parts). min_part_chunks is a public
// header's constant and max_simd_degree an internal one, so the two cannot
// be tied together where either is declared; this is where they meet.
static_assert(blake3pp::detail::min_part_chunks >= blake3pp::kern::max_simd_degree,
              "a part shorter than the kernel's batch would leave a window's "
              "lane slots partly unwritten");

using b3test::make_input;

// Seeded bytes, for the split cases below: the seed names the message, so
// a failure reproduces.
std::vector<std::byte> pattern(std::size_t len, std::uint32_t seed) {
  std::vector<std::byte> v(len);
  std::uint32_t x = seed;
  for (auto& b : v) {
    x = x * 1'664'525u + 1'013'904'223u;
    b = static_cast<std::byte>(x >> 24);
  }
  return v;
}

TEST_SUITE("parallel") {

// The parallel decomposition must be invisible: identical digests to the
// sequential path at every size class -- below the parallel threshold, at
// the pipeline's and a window's boundaries, at the part-table's, and deep
// multi-level trees. Every row checks the plain one-shot; the rows cheap
// enough to repeat also check the keyed and derive_key ones and the stack
// budgets, which change the split and must change nothing else. The plain
// digest is computed once per row.
// The multi-core hash() takes a table of the caller's as the sequential
// hasher does: it runs on it, and refuses a malformed one where it
// enters.
TEST_CASE("the multi-core hash runs on a table of the caller's") {
  auto sched = blake3pp::get_parallel_scheduler();
  const auto input = make_input(3 * 1024 * 1024 + 17);
  const blake3pp::kernel_ops mine = blake3pp::builtin_kernel();
  CHECK(blake3pp::hash(std::span<const std::byte>(input), sched, mine) ==
        blake3pp::hash(std::span<const std::byte>(input)));
  blake3pp::kernel_ops broken = mine;
  broken.compress_xof = nullptr;
  CHECK_THROWS_AS(
      (void)blake3pp::hash(std::span<const std::byte>(input), sched, broken),
      std::invalid_argument);
}

TEST_CASE("the multi-core one-shots match the sequential ones at every size class") {
  auto sched = blake3pp::get_parallel_scheduler();
  const std::size_t win = blake3pp::detail::memory_window_bytes(8u << 20);
  const std::size_t part =
      blake3pp::chunk_size * blake3pp::detail::min_part_chunks;
  const std::size_t pipeline = blake3pp::detail::min_pipeline_bytes;
  constexpr std::size_t mib = std::size_t{1024} * 1024;
  struct row {
    std::size_t len;
    bool every_form;
  };
  // 16 MiB and 16 MiB + 1 fill 1023 and 1024 parts of 16 KiB, 16 MiB +
  // 1025 is a full 16 MiB window of 1024 such parts and a 1025-byte tail,
  // and 32 MiB + 1023 fills all 1024 parts at 32 KiB.
  const row rows[] = {
      {0, true},
      {1, true},
      {1024, true},
      {1025, false},
      {31 * 1024, false},
      {32 * 1024, false},
      {32 * 1024 + 1, true},
      {part, true},
      {pipeline - 1, true},
      {pipeline, true},
      {mib, false},
      {(4 * 1024 + 3) * 1024 + 17, true},
      {win - 1, true},
      {win, true},
      {win + 1, true},
      {16 * mib, false},
      {16 * mib + 1, false},
      {16 * mib + 1025, false},
      {3 * win + 4321, true},
      {32 * mib + 1023, false},
  };
  std::size_t longest = 0;
  for (const row& r : rows) {
    longest = std::max(longest, r.len);
  }
  const auto input = make_input(longest);
  std::array<std::byte, blake3pp::key_size> key{};
  for (std::size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<std::byte>(i * 7 + 1);
  }
  const std::span<const std::byte, blake3pp::key_size> key_span{key};

  for (const row& r : rows) {
    CAPTURE(r.len);
    const std::span<const std::byte> in = std::span{input}.first(r.len);
    const blake3pp::digest plain = blake3pp::hash(in);
    CHECK(blake3pp::hash(in, sched) == plain);
    if (!r.every_form) {
      continue;
    }
    CHECK(blake3pp::keyed_hash(key_span, in, sched) ==
          blake3pp::keyed_hash(key_span, in));
    CHECK(blake3pp::derive_key("ctx", in, sched) ==
          blake3pp::derive_key("ctx", in));
    CHECK(blake3pp::hash<blake3pp::stack_budget{64}>(in, sched) == plain);
    CHECK(blake3pp::hash<blake3pp::stack_budget{96}>(in, sched) == plain);
    CHECK(blake3pp::hash<blake3pp::stack_budget{1024}>(in, sched) == plain);
  }

  // The key and the context matter.
  const std::span<const std::byte> in = std::span{input}.first(mib);
  CHECK(blake3pp::keyed_hash(key_span, in, sched) != blake3pp::hash(in));
  CHECK(blake3pp::derive_key("ctx", in, sched) != blake3pp::hash(in));
}

TEST_CASE("parallel_hasher matches sequential across streaming patterns") {
  // Small window + odd bite size force many flushes and window straddles.
  const blake3pp::parallel_hasher_options opts{.window_bytes = 128 * 1024};

  for (const std::size_t len :
       {std::size_t{0}, std::size_t{100}, std::size_t{128 * 1024},
        std::size_t{128 * 1024 + 1}, std::size_t{512 * 1024},
        std::size_t{(3 * 128 + 55) * 1024 + 77}}) {
    CAPTURE(len);
    const auto input = make_input(len);
    blake3pp::parallel_hasher ph{blake3pp::get_parallel_scheduler(), opts};
    std::size_t pos = 0;
    while (pos < input.size()) {
      const std::size_t bite = std::min<std::size_t>(77777, len - pos);
      ph.update(std::span{input}.subspan(pos, bite));
      pos += bite;
    }
    CHECK(ph.finalize() == blake3pp::hash(input));
  }
}

TEST_CASE("parallel_hasher fills every part slot of a 16 MiB window") {
  // A 16 MiB window is 1024 parts of 16 KiB, the engine's whole CV table;
  // two windows and a tail cover the full fan-out, a window straddle and
  // the sequential finish.
  const blake3pp::parallel_hasher_options opts{.window_bytes = 16 * 1024 * 1024};
  const auto input = make_input(2 * 16 * 1024 * 1024 + 77);
  blake3pp::parallel_hasher ph{blake3pp::get_parallel_scheduler(), opts};
  const std::size_t bite = 5 * 1024 * 1024 + 3;
  for (std::size_t pos = 0; pos < input.size(); pos += bite) {
    ph.update(std::span{input}.subspan(pos, std::min(bite, input.size() - pos)));
  }
  CHECK(ph.finalize() == blake3pp::hash(input));
}

TEST_CASE("parallel_hasher checkpoints and resets like hasher") {
  const auto input = make_input(700 * 1024 + 3);

  blake3pp::parallel_hasher ph{blake3pp::get_parallel_scheduler(),
                               {.window_bytes = 128 * 1024}};
  ph.update(std::span{input}.first(300 * 1024));
  // finalize() is non-destructive: a mid-stream checkpoint...
  CHECK(ph.finalize() == blake3pp::hash(std::span{input}.first(300 * 1024)));
  // ...and hashing continues correctly afterwards.
  ph.update(std::span{input}.subspan(300 * 1024));
  CHECK(ph.count() == input.size());
  CHECK(ph.finalize() == blake3pp::hash(input));

  ph.reset();
  ph.update("fresh start");
  CHECK(ph.finalize() == blake3pp::hash(std::string_view{"fresh start"}));
}

// A move takes the message, the mode and the window to the destination
// and leaves the source as reset() would: its finalize is the empty
// message's digest in its mode, and it hashes a new message correctly.
// Empty and part-filled sources, construction and assignment, assignment
// over a destination with a message of its own, and self-assignment.
TEST_CASE("parallel_hasher moves leave the source reset") {
  using ph_t = blake3pp::parallel_hasher<
      decltype(blake3pp::get_parallel_scheduler())>;
  static_assert(std::is_nothrow_move_constructible_v<ph_t>);
  static_assert(std::is_nothrow_move_assignable_v<ph_t>);
  static_assert(std::is_copy_constructible_v<ph_t>);
  static_assert(noexcept(std::declval<ph_t&>().reset()));

  auto sched = blake3pp::get_parallel_scheduler();
  const blake3pp::parallel_hasher_options opts{.window_bytes = 128 * 1024};
  std::array<std::byte, blake3pp::key_size> key{};
  key[0] = std::byte{9};
  const std::span<const std::byte, blake3pp::key_size> key_span{key};
  const auto input = make_input(3 * 128 * 1024 + 4097);
  const auto next = make_input(2 * 128 * 1024 + 5);

  enum class mode { plain, keyed, derive };
  const auto make = [&](mode m) {
    switch (m) {
      case mode::keyed: return ph_t{sched, key_span, opts};
      case mode::derive: return ph_t{sched, std::string_view{"moves"}, opts};
      case mode::plain: break;
    }
    return ph_t{sched, opts};
  };
  const auto sequential = [&](mode m, std::span<const std::byte> bytes) {
    blake3pp::hasher h = m == mode::keyed   ? blake3pp::hasher::keyed(key_span)
                         : m == mode::derive ? blake3pp::hasher::derive_key("moves")
                                             : blake3pp::hasher{};
    h.update(bytes);
    return h.finalize();
  };
  const auto check_reset = [&](mode m, ph_t& h) {
    CHECK(h.count() == 0);
    CHECK(h.finalize() == sequential(m, {}));
    h.reset();
    h.update(std::span{next});
    CHECK(h.finalize() == sequential(m, next));
  };

  for (const mode m : {mode::plain, mode::keyed, mode::derive}) {
    // Empty, part of a window, and past several windows with a part-filled
    // tail.
    for (const std::size_t len :
         {std::size_t{0}, std::size_t{4097}, input.size()}) {
      CAPTURE(static_cast<int>(m));
      CAPTURE(len);
      const auto bytes = std::span{input}.first(len);
      const auto want = sequential(m, bytes);

      ph_t a = make(m);
      a.update(bytes);
      ph_t b{std::move(a)};
      CHECK(b.count() == len);
      CHECK(b.finalize() == want);
      check_reset(m, a);

      ph_t c = make(m);
      c.update(std::span{next}.first(1000));
      ph_t d = make(m);
      d.update(bytes);
      c = std::move(d);
      CHECK(c.count() == len);
      CHECK(c.finalize() == want);
      check_reset(m, d);

      ph_t& self = c;
      c = std::move(self);
      CHECK(c.finalize() == want);
    }
  }
}

// core.hpp's one-shots come in span and string_view spellings; the
// scheduler-taking pairs must accept the same arguments, and the
// scheduler constraint must keep them out of the sequential overloads'
// way (an arch or a string_view in the scheduler's seat is not a match).
TEST_CASE("multi-core one-shots mirror the sequential spellings") {
  auto sched = blake3pp::get_parallel_scheduler();
  const std::string text(2 * 1024 * 1024 + 9, 'q');
  const std::string_view sv{text};
  std::array<std::byte, 32> key{};
  key[3] = std::byte{42};
  const std::span<const std::byte, 32> key_span{key};

  CHECK(blake3pp::hash(sv, sched) == blake3pp::hash(sv));
  CHECK(blake3pp::keyed_hash(key_span, sv, sched) ==
        blake3pp::keyed_hash(key_span, sv));
  CHECK(blake3pp::derive_key("ctx 2026-09", sv, sched) ==
        blake3pp::derive_key("ctx 2026-09", sv));
  // Sequential overloads still resolve with parallel.hpp included.
  CHECK(blake3pp::hash(std::as_bytes(std::span{sv})) == blake3pp::hash(sv));
}

// The stack budget bounds the split through the size of the CV table on
// the caller's stack; any budget of two parts or more, a power of two or
// not, leaves the digest alone.
TEST_CASE("a stack budget changes the split, not the digest") {
  using blake3pp::stack_budget;
  static_assert(blake3pp::default_stack_budget.parts() == 1024);
  static_assert(stack_budget{1024}.parts() == 32);

  // The one-shot under budgets of 64, 96 and 1024 bytes is in the size-class
  // matrix above; here the keyed and derive_key one-shots and the
  // incremental hasher under one.
  auto sched = blake3pp::get_parallel_scheduler();
  const std::string text(2 * 1024 * 1024 + 9, 'q');
  const std::string_view sv{text};
  std::array<std::byte, 32> key{};
  key[3] = std::byte{42};
  const std::span<const std::byte, 32> key_span{key};
  CHECK(blake3pp::keyed_hash<stack_budget{256}>(key_span, sv, sched) ==
        blake3pp::keyed_hash(key_span, sv));
  CHECK(blake3pp::derive_key<stack_budget{256}>("ctx 2026-09", sv, sched) ==
        blake3pp::derive_key("ctx 2026-09", sv));

  // A 1 MiB window under a 128-byte budget is four parts of 256 KiB.
  const auto input = make_input(3 * 1024 * 1024 + 5);
  blake3pp::parallel_hasher<decltype(sched), stack_budget{128}> ph{
      sched, {.window_bytes = 1024 * 1024}};
  ph.update(input);
  CHECK(ph.finalize() == blake3pp::hash(input));
}


TEST_CASE("hash_into agrees on every arch the build can reach") {
  auto sched = blake3pp::get_parallel_scheduler();
  const std::size_t win = blake3pp::detail::memory_window_bytes(8u << 20);
  const auto bytes = pattern(2 * win + 777, 12);
  const std::span<const std::byte> in{bytes};
  for (const auto a : blake3pp::available_arches()) {
    CAPTURE(blake3pp::to_string(a));
    // The sequential reference for a named variant is a hasher built on
    // it; core's hash() always takes the best available.
    blake3pp::hasher ref(a);
    ref.update(in);
    CHECK(blake3pp::hash(in, sched, a) == ref.finalize());
  }
}

// ------------------------------------------------------------------
// parallel_hasher: the boundary is where this can go wrong.

namespace {

// Feeds `parts` to a parallel_hasher and to a plain one, and compares.
// The plain hasher is the definition of correct here; every split of the
// same bytes has to reach the same digest.
template <class Sched>
void check_split(Sched sched, std::span<const std::byte> msg,
                 std::size_t window, const std::vector<std::size_t>& parts,
                 int mode) {
  std::array<std::byte, blake3pp::key_size> key{};
  for (std::size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<std::byte>(i * 3 + 2);
  }
  blake3pp::parallel_hasher_options opts{};
  opts.window_bytes = window;
  blake3pp::parallel_hasher ph =
      mode == 0 ? blake3pp::parallel_hasher{sched, opts}
      : mode == 1
          ? blake3pp::parallel_hasher{
                sched, std::span<const std::byte, blake3pp::key_size>{key},
                opts}
          : blake3pp::parallel_hasher{sched, std::string_view{"ctx"}, opts};
  blake3pp::hasher ref = mode == 0   ? blake3pp::hasher{}
                         : mode == 1 ? blake3pp::hasher::keyed(key)
                                     : blake3pp::hasher::derive_key("ctx");
  std::size_t at = 0;
  for (std::size_t n : parts) {
    n = std::min(n, msg.size() - at);
    const std::span<const std::byte> p = msg.subspan(at, n);
    ph.update(p);
    ref.update(p);
    at += n;
    CHECK(ph.count() == ref.count());
  }
  CHECK(ph.finalize() == ref.finalize());
}

}  // namespace

// A message that ends exactly on a window boundary is the case that gets
// this wrong: the final window would look like an ordinary interior one,
// and a subtree pushed into the hasher must never contain the message's
// last chunk. Every split below is fixed, so a failure names itself.
TEST_CASE("parallel_hasher agrees across boundary-exact splits") {
  auto sched = blake3pp::get_parallel_scheduler();
  const auto msg = pattern(4 * 1024 * 1024 + 4096, 13);
  for (const std::size_t w : {std::size_t{64 * 1024}, std::size_t{1024 * 1024}}) {
    CAPTURE(w);
    for (int mode = 0; mode < 3; ++mode) {
      CAPTURE(mode);
      const std::span<const std::byte> m{msg};
      // Whole windows, delivered whole.
      check_split(sched, m.first(w), w, {w}, mode);
      check_split(sched, m.first(2 * w), w, {2 * w}, mode);
      check_split(sched, m.first(3 * w), w, {3 * w}, mode);
      // Whole windows, delivered one window at a time.
      check_split(sched, m.first(3 * w), w, {w, w, w}, mode);
      // Split exactly on a boundary, in two calls.
      check_split(sched, m.first(3 * w), w, {2 * w, w}, mode);
      // Split mid-window, so a call has to finish a part-built window.
      check_split(sched, m.first(3 * w), w, {w / 2, w, w, w / 2}, mode);
      check_split(sched, m.first(3 * w), w, {w + 1, w - 1, w}, mode);
      check_split(sched, m.first(3 * w), w, {1, 3 * w - 1}, mode);
      check_split(sched, m.first(3 * w), w, {3 * w - 1, 1}, mode);
      // A tail past the last boundary.
      check_split(sched, m.first(2 * w + 4096), w, {2 * w + 4096}, mode);
      check_split(sched, m.first(2 * w + 4096), w, {w, w, 4096}, mode);
    }
  }
}

// The fixed splits above are the cases reasoning predicts; this is the
// one that finds what it did not. Seeded, so a failure reproduces.
TEST_CASE("parallel_hasher agrees over random split sequences") {
  auto sched = blake3pp::get_parallel_scheduler();
  constexpr std::size_t w = 1024 * 1024;
#if defined(BLAKE3PP_TEST_REDUCED_CASES)
  constexpr unsigned seeds = 4;
  const auto msg = pattern(6 * w, 14);
#else
  constexpr unsigned seeds = 24;
  const auto msg = pattern(20 * w, 14);
#endif
  for (unsigned seed = 1; seed <= seeds; ++seed) {
    CAPTURE(seed);
    std::mt19937 rng(seed);
    // From one byte to three windows, so both the sub-window path and
    // the multi-window one are hit, many times each.
    std::uniform_int_distribution<std::size_t> pick(1, 3 * w);
    std::vector<std::size_t> parts;
    for (std::size_t at = 0; at < msg.size();) {
      const std::size_t n = std::min(pick(rng), msg.size() - at);
      parts.push_back(n);
      at += n;
    }
    check_split(sched, std::span<const std::byte>{msg}, w, parts,
                static_cast<int>(seed % 3));
  }
}

// The XOF finalize family must produce the sequential hasher's stream
// bit for bit, and stay non-destructive on the parallel side too.
TEST_CASE("parallel_hasher XOF forms match the sequential stream") {
  auto sched = blake3pp::get_parallel_scheduler();
  const auto input = make_input(5 * 1024 * 1024 + 259);

  blake3pp::hasher seq;
  seq.update(input);

  blake3pp::parallel_hasher ph{sched, {.window_bytes = 512 * 1024}};
  ph.update(input);

  CHECK(ph.finalize<131>() == seq.finalize<131>());

  std::array<std::byte, 200> wide{};
  ph.finalize(wide);
  std::array<std::byte, 200> wide_seq{};
  seq.finalize(wide_seq);
  CHECK(wide == wide_seq);

  auto r = ph.finalize_xof();
  r.seek(1'000'000);
  auto rs = seq.finalize_xof();
  rs.seek(1'000'000);
  CHECK(r.take<64>() == rs.take<64>());

  // Still non-destructive: the plain digest survives all of the above.
  CHECK(ph.finalize() == seq.finalize());
}

// The scheduler-taking fill() must be indistinguishable from
// output_reader::fill(): same bytes, same position afterwards, from
// aligned and unaligned starting offsets, across segment boundaries and
// through the sequential fallback for requests of one segment or less.
// The same across the end of BLAKE3's output, byte 2^64 - 1: segments
// past it continue the stream as a sequential fill does, and the reader
// is left where the sequential one is.
TEST_CASE("parallel fill matches the sequential one across byte 2^64 - 1") {
  auto sched = blake3pp::get_parallel_scheduler();
  blake3pp::hasher h;
  h.update(std::string_view{"parallel xof end"});
  constexpr std::size_t segment = 4096;
  constexpr std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
  for (const std::uint64_t start :
       {max - 3 * segment + 1, max - 2 * segment - 100, max - 70}) {
    for (const std::size_t len : {6 * segment, 6 * segment + 777}) {
      CAPTURE(start);
      CAPTURE(len);
      auto seq = h.finalize_xof();
      seq.seek(start);
      std::vector<std::byte> expected(len);
      seq.fill(expected);

      auto par = h.finalize_xof();
      par.seek(start);
      std::vector<std::byte> got(len);
      blake3pp::fill(par, got, sched, segment);
      CHECK(got == expected);
      CHECK(par.take<100>() == seq.take<100>());
    }
  }
}

TEST_CASE("parallel fill matches the sequential output stream") {
  auto sched = blake3pp::get_parallel_scheduler();
  blake3pp::hasher h;
  h.update(std::string_view{"parallel xof fill"});
  constexpr std::size_t segment = 4096;

  for (const std::uint64_t start : {std::uint64_t{0}, std::uint64_t{100},
                                    std::uint64_t{1} << 40}) {
    for (const std::size_t len :
         {std::size_t{64}, segment, segment + 1, 3 * segment,
          10 * segment + 777, std::size_t{100 * 1024 + 3}}) {
      CAPTURE(start);
      CAPTURE(len);
      auto seq = h.finalize_xof();
      seq.seek(start);
      std::vector<std::byte> expected(len);
      seq.fill(expected);

      auto par = h.finalize_xof();
      par.seek(start);
      std::vector<std::byte> got(len);
      blake3pp::fill(par, got, sched, segment);
      CHECK(got == expected);
      CHECK(par.position() == seq.position());

      // And the stream continues from where the fill left it.
      CHECK(par.take<32>() == seq.take<32>());
    }
  }

  // The free sequential spelling is the member.
  {
    auto a = h.finalize_xof();
    auto b = h.finalize_xof();
    std::vector<std::byte> va(300);
    std::vector<std::byte> vb(300);
    a.fill(va);
    blake3pp::fill(b, vb);
    CHECK(va == vb);
    CHECK(a.position() == b.position());
  }

  // A segment request below one block is rounded up to a block.
  auto seq = h.finalize_xof();
  std::array<std::byte, 1000> expected{};
  seq.fill(expected);
  auto par = h.finalize_xof();
  std::array<std::byte, 1000> got{};
  blake3pp::fill(par, got, sched, 7);
  CHECK(got == expected);
}

// Repeated, because the pool's scheduling differs from run to run, and
// held each time to the sequential digest, a path that shares no
// scheduling with it.
TEST_CASE("parallel hash agrees with the sequential one on every run") {
  auto sched = blake3pp::get_parallel_scheduler();
  const auto input = make_input(8 * 1024 * 1024 + 7);
  const auto expected = blake3pp::hash(input);
  for (int r = 0; r < 6; ++r) {
    CAPTURE(r);
    CHECK(blake3pp::hash(input, sched) == expected);
  }
}

// hardware_concurrency() may answer 0; the process pool is never sized 0.
TEST_CASE("the process pool size from a hardware count is at least one") {
  static_assert(blake3pp::detail::pool_threads(0) == 1);
  static_assert(blake3pp::detail::pool_threads(1) == 1);
  static_assert(blake3pp::detail::pool_threads(16) == 16);
  CHECK(blake3pp::detail::pool_threads(0) == 1);
  CHECK(blake3pp::detail::pool_threads(16) == 16);
}

// The last bulk chunk ends at shape even where begin + chunk_length
// would wrap.
TEST_CASE("a bulk chunk ends at the shape near the top of size_t") {
  using blake3pp::detail::bulk_chunk_end;
  constexpr std::size_t max = std::numeric_limits<std::size_t>::max();
  constexpr std::size_t half = max / 2 + 1;  // per-chunk length on two agents
  static_assert(bulk_chunk_end(0, half, max) == half);
  static_assert(bulk_chunk_end(half, half, max) == max);
  static_assert(bulk_chunk_end(max - 1, 8, max) == max);
  static_assert(bulk_chunk_end(0, 8, 20) == 8);
  static_assert(bulk_chunk_end(16, 8, 20) == 20);
  CHECK(bulk_chunk_end(half, half, max) == max);
  CHECK(bulk_chunk_end(16, 8, 20) == 20);
}

#if defined(BLAKE3PP_EXECUTION_STDEXEC) && defined(__APPLE__)
// The scheduler-parameterized design meeting the platform's native
// runtime: stdexec's libdispatch scheduler submits the same bulk work to
// GCD's global pool instead of a thread pool the process owns. Nothing in
// the engine knows the difference, which is the point.
TEST_CASE("GCD (libdispatch) scheduler drives the engine unchanged") {
  exec::libdispatch_queue queue;
  auto sched = queue.get_scheduler();

  for (const std::size_t len :
       {std::size_t{1024 * 1024}, std::size_t{8 * 1024 * 1024 + 7}}) {
    CAPTURE(len);
    const auto input = make_input(len);
    CHECK(blake3pp::hash(input, sched) == blake3pp::hash(input));
  }

  blake3pp::parallel_hasher ph{sched, {.window_bytes = 512 * 1024}};
  const auto input = make_input(3 * 1024 * 1024 + 41);
  ph.update(input);
  CHECK(ph.finalize() == blake3pp::hash(input));
}
#endif

}  // TEST_SUITE

}  // namespace

// A scheduler that never runs anything. Its schedule sender completes
// stopped, the shape of a pool that received a stop request or is shutting
// down. The engine has to notice rather than read the part table it never
// filled. Spelled in the vocabulary all three providers share.
namespace {

struct stopping_scheduler {
  template <class Receiver>
  struct opstate {
    using operation_state_concept =
        blake3pp::detail::ex_compat::operation_state_tag;
    void start() noexcept { blake3pp::ex::set_stopped(std::move(rcvr)); }
    Receiver rcvr;
  };
  struct attrs {
    template <class Tag>
    auto query(blake3pp::ex::get_completion_scheduler_t<Tag>) const noexcept {
      return stopping_scheduler{};
    }
  };
  struct sender {
    using sender_concept = blake3pp::detail::ex_compat::sender_tag;
    // Declares the value completion a real pool's sender has too, which
    // sync_wait requires, and only ever delivers the stopped one. Both
    // spellings are given. The static function is the standard's, the
    // typedef the older one some providers still read.
    using completion_signatures =
        blake3pp::ex::completion_signatures<blake3pp::ex::set_value_t(),
                                            blake3pp::ex::set_stopped_t()>;
    template <class Self, class... Env>
    static consteval auto get_completion_signatures() noexcept {
      return completion_signatures{};
    }
    template <class Receiver>
    static auto connect(Receiver rcvr) noexcept -> opstate<Receiver> {
      return {std::move(rcvr)};
    }
    static auto get_env() noexcept -> attrs { return {}; }
  };
  using scheduler_concept =
      blake3pp::detail::ex_compat::scheduler_tag;
  static auto schedule() noexcept -> sender { return {}; }
  // The standard's scheduler concept asks for this. A scheduler that runs
  // nothing promises the least.
  auto query(blake3pp::ex::get_forward_progress_guarantee_t) const noexcept {
    return blake3pp::ex::forward_progress_guarantee::weakly_parallel;
  }
  bool operator==(const stopping_scheduler&) const noexcept = default;
};
static_assert(blake3pp::ex::scheduler<stopping_scheduler>);

}  // namespace

// The compress stage the file pipeline starts per window: the bulk over
// the window's parts and the fold that reduces them, as a sender whose
// state lives in the window object rather than on the calling frame.
// What it produces has to be the window's chaining value, or every
// digest downstream of it is wrong.
TEST_CASE("the window compress stage produces the window's chaining value") {
  using namespace blake3pp;
  namespace ex = blake3pp::ex;
  auto sched = get_parallel_scheduler();
  const auto* ops = detail::resolve(arch::auto_detect);

  // Windows with a tail after them so the window is not the root: the
  // CV only means anything in that position. The sizes span the grouped
  // reduction's shapes at 16-chunk parts: fewer parts than a group (2),
  // exactly one group (16), and several groups (32 and 256), the last
  // through more than one fold batch.
  for (const std::size_t window_chunks : {32u, 256u, 512u, 4096u}) {
    CAPTURE(window_chunks);
    const std::size_t window_bytes = window_chunks * chunk_size;
    const auto input = make_input(window_bytes + 1024);

    hasher via_stage;
    detail::window_compress<default_stack_budget> w;
    REQUIRE(w.prepare({.ops = ops,
                       .data = input.data(),
                       .chunk_counter = 0,
                       .key = via_stage.key_words(),
                       .flags = via_stage.mode_flags()},
                      window_chunks));
    CHECK(w.n_parts > 1);
    CHECK(w.group == std::min<std::size_t>(detail::fold_group_parts,
                                           w.n_parts));
    auto result = ex::sync_wait(detail::compress_on<false>(sched, w));
    REQUIRE(result.has_value());
    const auto cv = std::get<0>(*result);

    via_stage.push_subtree_cv(cv, window_chunks);
    via_stage.update(std::span(input).subspan(window_bytes));

    hasher sequential;
    sequential.update(input);
    CHECK(via_stage.finalize() == sequential.finalize());
  }
}

// Tracing must not change what the stage computes, only what it records.
TEST_CASE("the traced compress stage computes the same chaining value") {
  using namespace blake3pp;
  namespace ex = blake3pp::ex;
  auto sched = get_parallel_scheduler();
  const auto* ops = detail::resolve(arch::auto_detect);
  constexpr std::size_t window_chunks = 256;
  const auto input = make_input(window_chunks * chunk_size);

  hasher h;
  std::array<window_record, 4> window_records{};
  std::array<agent_record, 16> agent_records{};
  trace_buffer buf(window_records, agent_records);
  detail::window_compress<default_stack_budget> plain;
  detail::window_compress<default_stack_budget> traced;
  const detail::compress_input in{.ops = ops,
                                  .data = input.data(),
                                  .chunk_counter = 0,
                                  .key = h.key_words(),
                                  .flags = h.mode_flags()};
  REQUIRE(plain.prepare(in, window_chunks));
  REQUIRE(traced.prepare(in, window_chunks, {.buf = &buf, .window = 7}));

  auto a = ex::sync_wait(detail::compress_on<false>(sched, plain));
  auto b = ex::sync_wait(detail::compress_on<true>(sched, traced));
  REQUIRE(a.has_value());
  REQUIRE(b.has_value());
  CHECK(std::get<0>(*a) == std::get<0>(*b));
  CHECK(traced.pt.active.load() > 0);
  CHECK(traced.pt.busy_ns.load() > 0);
#if defined(__linux__) || defined(__FreeBSD__) || defined(_WIN32)
  // Where the platform can say which CPU an agent ran on, every record
  // says it.
  REQUIRE_FALSE(buf.agents().empty());
  for (const agent_record& r : buf.agents()) {
    CHECK(r.cpu != ~std::uint32_t{0});
  }
#endif
}

TEST_CASE("a scheduler that completes stopped is reported, not read") {
  const std::vector<std::byte> input(4 * 1024 * 1024, std::byte{0x5a});
  stopping_scheduler sched;
  CHECK_THROWS_AS((void)blake3pp::hash(input, sched), std::system_error);
  try {
    (void)blake3pp::hash(input, sched);
  } catch (const std::system_error& e) {
    CHECK(e.code() == std::errc::operation_canceled);
  }
  // Small inputs never reach the scheduler and hash sequentially.
  const std::vector<std::byte> small(1024, std::byte{0x5a});
  CHECK(blake3pp::hash(small, sched) == blake3pp::hash(small));

  // The parallel fill leaves the reader where it was.
  blake3pp::hasher h;
  h.update(small);
  auto r = h.finalize_xof();
  std::vector<std::byte> out(16 * 1024 * 1024);
  CHECK_THROWS_AS(blake3pp::fill(r, out, sched), std::system_error);
  CHECK(r.position() == 0);
}
