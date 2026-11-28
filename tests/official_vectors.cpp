#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <ostream>
#include <string_view>
#include <vector>

#include <blake3pp/blake3pp.hpp>
#include <doctest/doctest.h>

#include "spec_input.hpp"
#include "test_vectors.hpp"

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

using b3test::make_input;

TEST_SUITE("official_vectors") {

TEST_CASE("one-shot hash matches every official vector") {
  for (const auto& c : blake3pp::testvec::cases) {
    CAPTURE(c.input_len);
    const auto input = make_input(c.input_len);
    CHECK(blake3pp::hash(input).to_hex() == std::string(c.hash).substr(0, 64));
  }
}

TEST_CASE("keyed hash matches every official vector") {
  constexpr std::string_view key_str = blake3pp::testvec::key;
  static_assert(key_str.size() == 32);
  const auto key =
      std::as_bytes(std::span<const char, 32>{key_str.data(), 32});
  for (const auto& c : blake3pp::testvec::cases) {
    CAPTURE(c.input_len);
    const auto input = make_input(c.input_len);
    CHECK(blake3pp::keyed_hash(key, input).to_hex() ==
          std::string(c.keyed_hash).substr(0, 64));
  }
}

TEST_CASE("derive_key matches every official vector") {
  for (const auto& c : blake3pp::testvec::cases) {
    CAPTURE(c.input_len);
    const auto input = make_input(c.input_len);
    CHECK(blake3pp::derive_key(blake3pp::testvec::context, input).to_hex() ==
          std::string(c.derive_key).substr(0, 64));
  }
}

// Every variant this machine can run, and automatic dispatch, against the
// full 131-byte vectors in all three modes. Each hasher is checked through
// both finalization forms, the digest and the extended output into a span,
// and finalized twice, since finalizing does not consume it.
TEST_CASE("every runnable arch and auto dispatch match the full vectors, all modes") {
  constexpr std::string_view key_str = blake3pp::testvec::key;
  const auto key =
      std::as_bytes(std::span<const char, 32>{key_str.data(), 32});
  using blake3pp::to_hex;

  const auto available = blake3pp::available_arches();
  std::vector<blake3pp::arch> arches(available.begin(), available.end());
  arches.push_back(blake3pp::arch::auto_detect);
  for (const auto a : arches) {
    CAPTURE(arch_name(a));
    for (const auto& c : blake3pp::testvec::cases) {
      CAPTURE(c.input_len);
      const auto input = make_input(c.input_len);
      const auto check = [&](std::string_view mode, blake3pp::hasher h,
                             std::string_view expected) {
        CAPTURE(mode);
        h.update(input);
        std::vector<std::byte> out(expected.size() / 2);  // 131
        h.finalize(out);
        CHECK(to_hex(out) == expected);
        CHECK(h.finalize().to_hex() == expected.substr(0, 64));
        h.finalize(out);
        CHECK(to_hex(out) == expected);
      };
      check("plain", blake3pp::hasher{a}, c.hash);
      check("keyed", blake3pp::hasher::keyed(key, a), c.keyed_hash);
      check("derive_key",
            blake3pp::hasher::derive_key(blake3pp::testvec::context, a),
            c.derive_key);
    }
  }
}

// The sequential one-shots take the variant as the multi-core ones do:
// pinned to each runnable variant, every form gives the official digest.
TEST_CASE("the one-shots pinned to every runnable arch match the vectors") {
  constexpr std::string_view key_str = blake3pp::testvec::key;
  const auto key =
      std::as_bytes(std::span<const char, 32>{key_str.data(), 32});
  constexpr std::string_view context = blake3pp::testvec::context;
  for (const auto a : blake3pp::available_arches()) {
    CAPTURE(arch_name(a));
    for (const auto& c : blake3pp::testvec::cases) {
      CAPTURE(c.input_len);
      const auto input = make_input(c.input_len);
      const std::string text(reinterpret_cast<const char*>(input.data()),
                             input.size());
      const std::string plain = std::string(c.hash).substr(0, 64);
      const std::string keyed = std::string(c.keyed_hash).substr(0, 64);
      const std::string derived = std::string(c.derive_key).substr(0, 64);
      CHECK(blake3pp::hash(input, a).to_hex() == plain);
      CHECK(blake3pp::hash(std::string_view(text), a).to_hex() == plain);
      CHECK(blake3pp::keyed_hash(key, input, a).to_hex() == keyed);
      CHECK(blake3pp::keyed_hash(key, std::string_view(text), a).to_hex() ==
            keyed);
      CHECK(blake3pp::derive_key(context, input, a).to_hex() == derived);
      CHECK(blake3pp::derive_key(context, std::string_view(text), a)
                .to_hex() == derived);
    }
  }
}

TEST_CASE("output_reader streams, seeks, and agrees with the digest") {
  blake3pp::hasher h;
  h.update("xof me");

  std::vector<std::byte> big(1000);
  h.finalize_xof().fill(big);

  // Piecewise fills produce the same stream.
  {
    auto r = h.finalize_xof();
    std::vector<std::byte> pieced(big.size());
    std::size_t pos = 0;
    for (const std::size_t piece : {std::size_t{1}, std::size_t{7},
                                    std::size_t{64}, std::size_t{129}}) {
      r.fill(std::span{pieced}.subspan(pos, piece));
      pos += piece;
    }
    r.fill(std::span{pieced}.subspan(pos));
    CHECK(pieced == big);
  }

  // Seeking is random access into the same stream.
  {
    auto r = h.finalize_xof();
    r.seek(123);
    CHECK(r.position() == 123);
    std::vector<std::byte> window(100);
    r.fill(window);
    CHECK(r.position() == 223);
    CHECK(std::equal(window.begin(), window.end(), big.begin() + 123));
  }

  // Long fills take the lanes-wide xof_many path; they must equal the
  // block-at-a-time stream exactly.
  {
    auto bulk = h.finalize_xof();
    std::vector<std::byte> wide(64 * 1024 + 13);
    bulk.fill(wide);
    auto slow = h.finalize_xof();
    std::vector<std::byte> stepped(wide.size());
    for (std::size_t pos = 0; pos < stepped.size(); pos += 64) {
      slow.fill(std::span{stepped}.subspan(pos,
                                           std::min<std::size_t>(
                                               64, stepped.size() - pos)));
    }
    CHECK(wide == stepped);
  }

  // The digest is the stream's first 32 bytes.
  const auto d = h.finalize();
  CHECK(std::equal(d.bytes.begin(), d.bytes.end(), big.begin()));
}

// A digest is a regular value type: one declared without an initialiser
// holds zero bytes, not whatever its storage held. The constexpr object
// does not compile unless default construction initialises every byte.
TEST_CASE("a default-constructed digest is all zero bytes") {
  static constexpr blake3pp::digest zero;
  static_assert(zero.bytes == std::array<std::byte, blake3pp::digest_size>{});
  const blake3pp::digest d;
  CHECK(d.bytes == std::array<std::byte, blake3pp::digest_size>{});
}

TEST_CASE("known answer for the empty input") {
  CHECK(blake3pp::hash(std::string_view{}).to_hex() ==
        "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
}

}  // TEST_SUITE

}  // namespace
