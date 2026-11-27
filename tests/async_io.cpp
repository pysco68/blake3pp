// The experimental async API: a context the caller drives and two
// senders over it.
//
// What these check that the blocking suites cannot: that several files
// share one arena and one thread, that a receiver's stop reaches the
// pipeline through the scope's stop seam, and that the four completion
// signals are the only way an operation ever ends.

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <blake3pp/async_io.hpp>
#include <blake3pp/core.hpp>
#include <blake3pp/parallel.hpp>
#include <blake3pp/parallel_backend.hpp>
#include <doctest/doctest.h>

#include "temp_names.hpp"
#include "counting_kernels.hpp"

namespace {
namespace fs = std::filesystem;
namespace async = blake3pp::async;
namespace ex = blake3pp::ex;

std::vector<std::byte> pattern(std::size_t n, std::uint32_t seed) {
  std::vector<std::byte> out(n);
  std::mt19937 rng(seed);
  for (std::byte& b : out) {
    b = static_cast<std::byte>(rng() & 0xffu);
  }
  return out;
}

// A file that deletes itself, named per process and per case so a
// parallel ctest run never collides.
using b3test::temp_file;

// What a completion was. One operation must produce exactly one of
// these, which is the whole point of counting them.
struct record {
  unsigned values = 0;
  unsigned errors = 0;
  unsigned stops = 0;
  blake3pp::digest value{};
  std::error_code ec{};

  [[nodiscard]] unsigned total() const noexcept {
    return values + errors + stops;
  }
};

// A move-only receiver, which is what P2300 says a receiver may be.
// beman's continues_on needs a copyable one in places, so the second
// receiver below is the copyable shape; both have to work.
struct move_only_receiver {
  using receiver_concept = blake3pp::detail::ex_compat::receiver_tag;

  explicit move_only_receiver(record* r) noexcept : rec(r) {}
  move_only_receiver(move_only_receiver&&) = default;
  move_only_receiver& operator=(move_only_receiver&&) = default;
  move_only_receiver(const move_only_receiver&) = delete;
  move_only_receiver& operator=(const move_only_receiver&) = delete;

  record* rec;

  void set_value() && noexcept { ++rec->values; }
  void set_value(blake3pp::digest d) && noexcept {
    rec->value = d;
    ++rec->values;
  }
  void set_error(std::error_code ec) && noexcept {
    rec->ec = ec;
    ++rec->errors;
  }
  void set_error(std::exception_ptr) && noexcept { ++rec->errors; }
  void set_stopped() && noexcept { ++rec->stops; }
};

// The same, copyable, and carrying a stop token so the receiver's own
// stop can be exercised.
struct handle_receiver {
  using receiver_concept = blake3pp::detail::ex_compat::receiver_tag;

  struct env {
    ex::inplace_stop_token token;
    [[nodiscard]] ex::inplace_stop_token query(
        ex::get_stop_token_t) const noexcept {
      return token;
    }
  };

  record* rec;
  ex::inplace_stop_token token;

  [[nodiscard]] env get_env() const noexcept { return {token}; }

  void set_value() const noexcept { ++rec->values; }
  void set_value(blake3pp::digest d) const noexcept {
    rec->value = d;
    ++rec->values;
  }
  void set_error(std::error_code ec) const noexcept {
    rec->ec = ec;
    ++rec->errors;
  }
  void set_error(std::exception_ptr) const noexcept { ++rec->errors; }
  void set_stopped() const noexcept { ++rec->stops; }
};

// A small context: two windows of the smallest legal size, so the
// multi-file cases really do run out of windows.
async::io_context_options tight() {
  return {.window_bytes = 64 * 1024,
          .queue_depth = 2,
          .windows = 2,
          .io = blake3pp::io_mode::buffered};
}

}  // namespace

// Stand-in for boost::filesystem::path, as in tests/io.cpp: anything with
// a native() the standard path accepts.
struct fake_boost_path {
  std::filesystem::path::string_type s;
  const std::filesystem::path::string_type& native() const { return s; }
};

TEST_SUITE("async_io") {

// The senders own the converted path: the foreign object is gone before
// they run.
TEST_CASE("the senders take a foreign path type") {
  const auto content = pattern(3 * 64 * 1024 + 501, 12);
  const temp_file f(content);
  const blake3pp::digest want = blake3pp::hash(content);
  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  auto hash = [&] {
    const fake_boost_path bp{f.path.native()};
    return async::async_hash_file(ctx, bp, sched);
  }();
  const auto hashed = async::sync_wait(ctx, std::move(hash));
  REQUIRE(hashed.has_value());
  CHECK(std::get<0>(*hashed) == want);

  blake3pp::hasher h;
  auto update = [&] {
    const fake_boost_path bp{f.path.native()};
    return async::async_update_file(ctx, h, bp, sched);
  }();
  CHECK(async::sync_wait(ctx, std::move(update)).has_value());
  CHECK(h.finalize() == want);
}

// The per-call options hold only what the senders read, and the
// blocking API's options do not convert to them, implicitly or
// explicitly: a window size or a queue depth belongs to the context.
// They stay aggregates, so designated initializers spell them.
static_assert(std::is_aggregate_v<async::file_options>);
static_assert(std::is_aggregate_v<async::hash_options>);
static_assert(std::is_aggregate_v<async::many_files_options>);
static_assert(!std::is_constructible_v<async::file_options,
                                       blake3pp::file_io_options>);
static_assert(!std::is_constructible_v<async::hash_options,
                                       blake3pp::hash_file_options>);
static_assert(!std::is_constructible_v<async::many_files_options,
                                       blake3pp::file_io_options>);

// The context's options keep the blocking structs' field order
// (tests/io.cpp), without the fields a context does not take.
[[maybe_unused]] constexpr async::io_context_options context_order{
    .window_bytes = 1 << 20,
    .queue_depth = 4,
    .io = blake3pp::io_mode::buffered,
    .submit = blake3pp::submit_mode::immediate,
    .windows_api = blake3pp::windows_engine::iocp};

TEST_CASE("a file hashes to the same digest through the async API") {
  const auto content = pattern(3 * 64 * 1024 + 501, 11);
  const temp_file f(content);
  const blake3pp::digest want = blake3pp::hash(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  record rec;
  auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                        move_only_receiver{&rec});
  // Nothing completes inside start(): the context is what reports.
  ex::start(op);
  CHECK(rec.total() == 0);
  ctx.run_until_idle();
  CHECK(rec.total() == 1);
  CHECK(rec.values == 1);
  CHECK(rec.value == want);
}

// Tracing over the senders is a type, not an option: the operation state
// is fixed at connect, so the tracer goes in as an argument and the
// default records nothing. With a buffer, every window of the file gets a
// record, the pool windows carry their agents' stamp, and the batch form
// fills one buffer with every file's windows.
TEST_CASE("the senders record into a buffer handed in as a tracer") {
  constexpr std::size_t win = 64 * 1024;
  const auto content = pattern(5 * win + 4097, 14);
  const temp_file f(content);
  const blake3pp::digest want = blake3pp::hash(content);
  const std::size_t windows_per_file = (content.size() + win - 1) / win;

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  std::vector<blake3pp::window_record> windows(3 * windows_per_file);
  std::vector<blake3pp::agent_record> agents(windows.size() * 64);
  blake3pp::trace_buffer trace(windows, agents);

  SUBCASE("one file, hashed") {
    record rec;
    auto op = ex::connect(async::async_hash_file(ctx, f.path, sched, {},
                                                 blake3pp::buffer_tracer{&trace}),
                          move_only_receiver{&rec});
    ex::start(op);
    ctx.run_until_idle();
    REQUIRE(rec.values == 1);
    CHECK(rec.value == want);
    REQUIRE(trace.windows().size() == windows_per_file);
    bool parallel = false;
    for (const blake3pp::window_record& w : trace.windows()) {
      CHECK(w.t_ready >= w.t_wait_begin);
      CHECK(w.t_joined >= w.t_ready);
      parallel = parallel || (w.flags & blake3pp::window_record::flag_parallel) != 0;
    }
    CHECK(parallel);
    CHECK(trace.agents().size() > 0);
  }

  SUBCASE("one file, streamed into a hasher") {
    blake3pp::hasher h;
    record rec;
    auto op = ex::connect(async::async_update_file(ctx, h, f.path, sched, {},
                                                   blake3pp::buffer_tracer{&trace}),
                          move_only_receiver{&rec});
    ex::start(op);
    ctx.run_until_idle();
    REQUIRE(rec.values == 1);
    CHECK(h.finalize() == want);
    CHECK(trace.windows().size() == windows_per_file);
  }

  SUBCASE("three files, one buffer") {
    const std::array<std::filesystem::path, 3> paths{f.path, f.path,
                                                     f.path};
    std::size_t ended = 0;
    record rec;
    auto op = ex::connect(
        async::async_update_files(
            ctx, paths, sched, {.in_flight = 2},
            [](std::size_t) { return blake3pp::hasher{}; },
            [&](std::size_t, blake3pp::hasher& h,
                const async::file_outcome& o) noexcept {
              if (o.ok() && h.finalize() == want) {
                ++ended;
              }
            },
            blake3pp::buffer_tracer{&trace}),
        move_only_receiver{&rec});
    ex::start(op);
    ctx.run_until_idle();
    CHECK(ended == 3);
    CHECK(trace.windows().size() == 3 * windows_per_file);
    // The driver's counters cover the batch, not whichever file ended
    // last.
    const blake3pp::driver_stats& d = trace.driver();
    CHECK(d.transfers_landed == 3 * windows_per_file);
    CHECK(d.transfer_bytes == 3 * content.size());
    CHECK_FALSE(blake3pp::read_backend(d).empty());
  }

  SUBCASE("the default records nothing") {
    record rec;
    auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                          move_only_receiver{&rec});
    ex::start(op);
    ctx.run_until_idle();
    CHECK(rec.value == want);
    CHECK(trace.windows().empty());
  }
}

// What a trace says about the device belongs to its own operation: a
// context that already served other reads, and a buffer reused after
// clear(), add nothing to it. A transfer's device time and its wait for a
// lane both lie between its submit and its landing, so a run's sums are
// bounded by its own windows' submit-to-ready spans.
TEST_CASE("a batch's trace file ids saturate instead of wrapping") {
  using blake3pp::async::detail::trace_file_id;
  constexpr std::uint32_t top = std::numeric_limits<std::uint32_t>::max();
  CHECK(trace_file_id(0) == 0);
  CHECK(trace_file_id(7) == 7);
  CHECK(trace_file_id(top - 1) == top - 1);
  CHECK(trace_file_id(top) == top);
  if constexpr (sizeof(std::size_t) > sizeof(std::uint32_t)) {
    const auto past = static_cast<std::size_t>(std::uint64_t{1} << 32);
    CHECK(trace_file_id(past) == top);
    CHECK(trace_file_id(past + 5) == top);
  }
}

TEST_CASE("a trace counts its own transfers, not the context's earlier ones") {
  constexpr std::size_t win = 64 * 1024;
  const auto big = pattern(16 * 1024 * 1024, 31);
  const auto small = pattern(5 * win + 4097, 32);
  const temp_file fbig(big);
  const temp_file fsmall(small);
  const std::size_t n = (small.size() + win - 1) / win;

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  REQUIRE(async::sync_wait(ctx, async::async_hash_file(ctx, fbig.path, sched))
              .has_value());

  std::vector<blake3pp::window_record> windows(n);
  blake3pp::trace_buffer trace(windows);
  for (int round = 0; round < 2; ++round) {
    CAPTURE(round);
    trace.clear();
    REQUIRE(async::sync_wait(
                ctx, async::async_hash_file(ctx, fsmall.path, sched, {},
                                            blake3pp::buffer_tracer{&trace}))
                .has_value());
    REQUIRE(trace.windows().size() == n);
    std::chrono::nanoseconds spans{};
    for (const blake3pp::window_record& w : trace.windows()) {
      spans += w.t_ready - w.t_wait_begin;
    }
    const blake3pp::driver_stats& d = trace.driver();
    CHECK(d.transfers_landed == n);
    CHECK(d.transfer_bytes == small.size());
    CHECK(d.device_wait <= spans);
    CHECK(d.lane_wait <= spans);
  }
}

// sync_wait() on a context another thread is running is a misuse that
// drive() reports with logic_error. It must reach the caller as that,
// with nothing started and nothing stopped: the running thread's own
// operations go on, and so does its run().
TEST_CASE("sync_wait on a context another thread runs throws and stops nothing") {
  const auto a = pattern(3 * 64 * 1024 + 9, 70);
  const temp_file f(a);
  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  std::thread runner([&] { ctx.run(); });
  // Once this completes, the runner holds the context.
  auto first = ex::sync_wait(async::async_hash_file(ctx, f.path, sched));
  REQUIRE(first.has_value());

  CHECK_THROWS_AS(
      async::sync_wait(ctx, async::async_hash_file(ctx, f.path, sched)),
      std::logic_error);
  CHECK_FALSE(ctx.stop_requested());

  auto second = ex::sync_wait(async::async_hash_file(ctx, f.path, sched));
  REQUIRE(second.has_value());
  CHECK(std::get<0>(*second) == blake3pp::hash(a));
  ctx.request_stop();
  runner.join();
}

// A receiver that calls sync_wait() on the context whose thread is
// completing it, which is the same misuse from the inside.
struct nested_wait_receiver {
  using receiver_concept = blake3pp::detail::ex_compat::receiver_tag;
  async::io_context* ctx;
  const fs::path* path;
  bool* threw_logic_error;
  record* rec;

  void set_value(blake3pp::digest d) && noexcept {
    try {
      (void)async::sync_wait(*ctx, async::async_hash_file(
                                       *ctx, *path, blake3pp::get_parallel_scheduler()));
    } catch (const std::logic_error&) {
      *threw_logic_error = true;
    } catch (...) {
    }
    rec->value = d;
    ++rec->values;
  }
  void set_error(std::error_code ec) && noexcept {
    rec->ec = ec;
    ++rec->errors;
  }
  void set_error(std::exception_ptr) && noexcept { ++rec->errors; }
  void set_stopped() && noexcept { ++rec->stops; }
};

TEST_CASE("sync_wait from a completion on the context's thread throws") {
  const auto a = pattern(2 * 64 * 1024 + 1, 71);
  const temp_file f(a);
  async::io_context ctx(tight());
  bool threw = false;
  record rec;
  const fs::path path = f.path;
  auto op = ex::connect(
      async::async_hash_file(ctx, path, blake3pp::get_parallel_scheduler()),
      nested_wait_receiver{&ctx, &path, &threw, &rec});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(rec.values == 1);
  CHECK(rec.value == blake3pp::hash(a));
  CHECK(threw);
}

// A trace buffer only has to outlive its operation. The context's loop
// outlives both, and with a thread in run() it keeps going round after
// the operation has reported: nothing it does then may reach the buffer.
// The buffer is on the heap so a sanitizer sees the use after free.
TEST_CASE("a traced operation's buffer may go once the operation completes") {
  constexpr std::size_t win = 64 * 1024;
  const auto content = pattern(5 * win + 4097, 15);
  const temp_file f(content);
  const std::size_t windows_per_file = (content.size() + win - 1) / win;

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  std::thread runner([&] { ctx.run(); });

  blake3pp::hasher h;
  for (int round = 0; round < 3; ++round) {
    std::vector<blake3pp::window_record> windows(windows_per_file);
    std::vector<blake3pp::agent_record> agents(windows_per_file * 64);
    auto trace = std::make_unique<blake3pp::trace_buffer>(windows, agents);
    h.reset();
    auto r = ex::sync_wait(async::async_update_file(
        ctx, h, f.path, sched, {}, blake3pp::buffer_tracer{trace.get()}));
    REQUIRE(r.has_value());
    CHECK(trace->windows().size() == windows_per_file);
    CHECK(h.finalize() == blake3pp::hash(content));
  }
  // The buffers are gone; the stop makes the runner go round again.
  ctx.request_stop();
  runner.join();
}

// The async operation compresses with the hasher's own kernel table too
// (see tests/io.cpp for the blocking form).
TEST_CASE("async_update_file compresses with the hasher's table") {
  constexpr std::size_t len = 4 * 1024 * 1024 + 5;
  const auto content = pattern(len, 16);
  const temp_file f(content);
  async::io_context ctx(tight());
  b3test::counting_kernels::chunks.store(0);
  blake3pp::hasher h{b3test::counting_kernels::table()};
  auto r = async::sync_wait(
      ctx, async::async_update_file(ctx, h, f.path,
                                    blake3pp::get_parallel_scheduler()));
  REQUIRE(r.has_value());
  CHECK(h.finalize() == blake3pp::hash(content));
  CHECK(b3test::counting_kernels::chunks.load() >= len / 1024 * 9 / 10);
}

TEST_CASE("async_update_file streams into the caller's hasher") {
  const auto head = pattern(1000, 12);
  const auto content = pattern(2 * 64 * 1024, 13);
  const temp_file f(content);

  blake3pp::hasher want;
  want.update(head);
  want.update(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  blake3pp::hasher h;
  h.update(head);
  record rec;
  auto op = ex::connect(async::async_update_file(ctx, h, f.path, sched),
                        move_only_receiver{&rec});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(rec.total() == 1);
  CHECK(rec.values == 1);
  CHECK(h.finalize() == want.finalize());
}

TEST_CASE("the copyable handle receiver works too") {
  const auto content = pattern(64 * 1024 + 7, 14);
  const temp_file f(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  record rec;
  ex::inplace_stop_source src;
  auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                        handle_receiver{&rec, src.get_token()});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(rec.values == 1);
  CHECK(rec.value == blake3pp::hash(content));
}

TEST_CASE("the sender reports the context as its completion scheduler") {
  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  const temp_file f(pattern(64 * 1024, 15));

  auto sndr = async::async_hash_file(ctx, f.path, sched);
  const auto env = ex::get_env(sndr);
  // Every channel completes on the context, not just the value one: an
  // adaptor that wants to stay on this thread after an error has to be
  // able to ask.
  CHECK(ex::get_completion_scheduler<ex::set_value_t>(env) == ctx.scheduler());
  CHECK(ex::get_completion_scheduler<ex::set_error_t>(env) == ctx.scheduler());
  CHECK(ex::get_completion_scheduler<ex::set_stopped_t>(env) ==
        ctx.scheduler());
}

TEST_CASE("then and let_value compose over the sender") {
  const auto content = pattern(2 * 64 * 1024 + 99, 16);
  const temp_file f(content);
  const blake3pp::digest want = blake3pp::hash(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  bool seen = false;
  blake3pp::digest got{};
  record rec;
  auto work = ex::let_value(
      async::async_hash_file(ctx, f.path, sched),
      [&](blake3pp::digest d) noexcept {
        got = d;
        seen = true;
        return ex::just(d);
      });
  auto op = ex::connect(std::move(work), move_only_receiver{&rec});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(seen);
  CHECK(got == want);
  CHECK(rec.values == 1);
}

TEST_CASE("when_all over two files completes once with both digests") {
  const auto a = pattern(2 * 64 * 1024 + 11, 30);
  const auto b = pattern(3 * 64 * 1024 + 22, 31);
  const temp_file fa(a);
  const temp_file fb(b);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  blake3pp::digest ga{};
  blake3pp::digest gb{};
  record rec;
  auto work = ex::then(
      ex::when_all(async::async_hash_file(ctx, fa.path, sched),
                   async::async_hash_file(ctx, fb.path, sched)),
      [&](blake3pp::digest da, blake3pp::digest db) noexcept {
        ga = da;
        gb = db;
      });
  auto op = ex::connect(std::move(work), move_only_receiver{&rec});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(rec.total() == 1);
  CHECK(rec.values == 1);
  CHECK(ga == blake3pp::hash(a));
  CHECK(gb == blake3pp::hash(b));
}

// The context's thread and the thread starting operations are usually
// different ones: a thread runs the context, producers start files on
// it. start() must therefore be safe against a loop that is walking its
// list at that moment, and an operation started while the loop is
// parked must wake it. Under TSan this is the case that sees a torn
// list; without it, it sees a hang.
TEST_CASE("operations started from another thread join a running context") {
  const auto a = pattern(2 * 64 * 1024 + 11, 40);
  const auto b = pattern(5 * 64 * 1024 + 3, 41);
  const temp_file fa(a);
  const temp_file fb(b);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  std::thread runner([&] { ctx.run(); });

  // Both start() calls run here, while the runner drives the context.
  auto first = ex::sync_wait(
      ex::when_all(async::async_hash_file(ctx, fa.path, sched),
                   async::async_hash_file(ctx, fb.path, sched)));
  REQUIRE(first.has_value());
  const auto [da, db] = *first;
  CHECK(da == blake3pp::hash(a));
  CHECK(db == blake3pp::hash(b));

  // And once more with the loop idle and parked in the driver: the
  // start has to wake it.
  auto second = ex::sync_wait(async::async_hash_file(ctx, fb.path, sched));
  REQUIRE(second.has_value());
  CHECK(std::get<0>(*second) == blake3pp::hash(b));

  ctx.request_stop();
  runner.join();
}

// sync_wait() drives the context on the calling thread until the one
// operation it was given completes: no runner thread, no operation
// storage, the values back as a tuple. A composed sender works too.
TEST_CASE("sync_wait drives the context until its sender completes") {
  const auto a = pattern(2 * 64 * 1024 + 11, 50);
  const auto b = pattern(3 * 64 * 1024 + 5, 51);
  const temp_file fa(a);
  const temp_file fb(b);
  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  auto one = async::sync_wait(ctx, async::async_hash_file(ctx, fa.path, sched));
  REQUIRE(one.has_value());
  CHECK(std::get<0>(*one) == blake3pp::hash(a));

  auto both = async::sync_wait(
      ctx, ex::when_all(async::async_hash_file(ctx, fa.path, sched),
                        async::async_hash_file(ctx, fb.path, sched)));
  REQUIRE(both.has_value());
  const auto [da, db] = *both;
  CHECK(da == blake3pp::hash(a));
  CHECK(db == blake3pp::hash(b));

  // An error_code completion arrives as a system_error.
  CHECK_THROWS_AS(async::sync_wait(ctx, async::async_hash_file(
                                            ctx, fa.path / "nope", sched)),
                  std::system_error);

  // And the update form, whose value is nothing.
  blake3pp::hasher h;
  auto none = async::sync_wait(ctx, async::async_update_file(ctx, h, fb.path, sched));
  REQUIRE(none.has_value());
  CHECK(h.finalize() == blake3pp::hash(b));
}

// Holds the completing thread between its flag and its wake.
struct wake_gate {
  static inline std::atomic<bool> reached{false};
  static inline std::atomic<bool> open{false};
  static void hold() noexcept {
    reached.store(true, std::memory_order_release);
    while (!open.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }
};

// A sender that completes on a thread of its own, the shape of a composed
// sender whose last stage runs on a pool, in one of its three ways.
enum class off_thread { value, error, stopped };

struct off_thread_sender {
  using sender_concept = blake3pp::detail::ex_compat::sender_tag;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(int),
                                ex::set_error_t(std::exception_ptr),
                                ex::set_stopped_t()>;
  template <class Self, class... Env>
  static consteval auto get_completion_signatures() noexcept {
    return completion_signatures{};
  }

  template <class Receiver>
  struct opstate {
    using operation_state_concept =
        blake3pp::detail::ex_compat::operation_state_tag;
    void start() noexcept {
      *worker = std::thread([this] {
        switch (how) {
          case off_thread::value:
            ex::set_value(std::move(rcvr), 42);
            break;
          case off_thread::error:
            ex::set_error(std::move(rcvr), std::make_exception_ptr(
                                               std::runtime_error("off thread")));
            break;
          case off_thread::stopped:
            ex::set_stopped(std::move(rcvr));
            break;
        }
      });
      // So the flag is already set when the waiter first looks, and it
      // has no reason to sleep until the wake.
      while (gated && !wake_gate::reached.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }
    Receiver rcvr;
    std::thread* worker;
    off_thread how;
    bool gated;
  };
  template <class Receiver>
  auto connect(Receiver rcvr) const noexcept -> opstate<Receiver> {
    return {std::move(rcvr), worker, how, gated};
  }

  std::thread* worker;
  off_thread how;
  bool gated = false;
};

// What each sync_wait() returned, as a number: the value, -1 for the
// error, -2 for a stop.
int outcome_of(async::io_context& ctx, std::thread& worker, off_thread how,
               bool gated) {
  try {
    const auto r =
        async::sync_wait(ctx, off_thread_sender{&worker, how, gated});
    return r.has_value() ? std::get<0>(*r) : -2;
  } catch (const std::runtime_error&) {
    return -1;
  }
}

// sync_wait() may not return while its completion is still on the way to
// the context: the receiver lives in the waiter's frame and the wake
// reaches the context, and the caller is entitled to destroy both once the
// wait is over. The completing thread is held after its flag and before
// its wake; the wait must still be in progress then, and its context is
// destroyed as soon as it returns.
TEST_CASE("sync_wait returns only once its completion has woken the context") {
  for (const off_thread how :
       {off_thread::value, off_thread::error, off_thread::stopped}) {
    CAPTURE(static_cast<int>(how));
    wake_gate::reached.store(false);
    wake_gate::open.store(false);
    async::detail::before_sync_wake = &wake_gate::hold;
    std::thread worker;
    std::atomic<bool> returned{false};
    int got = 0;
    std::thread waiter([&] {
      auto ctx = std::make_unique<async::io_context>(tight());
      got = outcome_of(*ctx, worker, how, /*gated=*/true);
      returned.store(true, std::memory_order_release);
      ctx.reset();
    });
    while (!wake_gate::reached.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(returned.load(std::memory_order_acquire));
    wake_gate::open.store(true, std::memory_order_release);
    waiter.join();
    worker.join();
    async::detail::before_sync_wake = nullptr;
    CHECK(returned.load());
    const int expected = how == off_thread::value   ? 42
                         : how == off_thread::error ? -1
                                                    : -2;
    CHECK(got == expected);
  }

  // Ungated, many times over, with the context gone the moment each wait
  // returns: no wake is lost and nothing outlives what it touches.
  for (int i = 0; i < 200; ++i) {
    std::thread worker;
    int got = 0;
    {
      async::io_context ctx(tight());
      got = outcome_of(ctx, worker, off_thread::value, /*gated=*/false);
    }
    worker.join();
    CHECK(got == 42);
  }
  // The same, completed on the context's own thread inside start().
  for (int i = 0; i < 200; ++i) {
    async::io_context ctx(tight());
    const auto r = async::sync_wait(ctx, ex::just(7));
    REQUIRE(r.has_value());
    CHECK(std::get<0>(*r) == 7);
  }
}

// Many files, a bounded number at a time, over a context with fewer
// windows than files: every outcome is reported with its hasher, a
// missing file is an outcome and not the end of the run, and the
// operation completes once.
TEST_CASE("async_update_files reports every file and completes once") {
  constexpr std::size_t files = 6;
  std::vector<std::vector<std::byte>> contents;
  std::vector<std::unique_ptr<temp_file>> temps;
  std::vector<fs::path> paths;
  for (std::size_t i = 0; i < files; ++i) {
    contents.push_back(pattern(64 * 1024 * (i + 1) + 7 * i, 60 + static_cast<std::uint32_t>(i)));
    temps.push_back(std::make_unique<temp_file>(contents.back()));
    paths.push_back(temps.back()->path);
  }
  paths.insert(paths.begin() + 2, temps[0]->path / "missing");  // the third file does not exist

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  std::vector<std::optional<blake3pp::digest>> got(paths.size());
  std::vector<bool> failed(paths.size());
  unsigned calls = 0;
  unsigned made = 0;
  auto work = async::async_update_files(
      ctx, paths, sched, {.in_flight = 2},
      [&](std::size_t) {
        ++made;
        return blake3pp::hasher{};
      },
      [&](std::size_t i, blake3pp::hasher& h, const async::file_outcome& o) noexcept {
        ++calls;
        if (o.ok()) {
          got[i] = h.finalize();
        } else {
          failed[i] = true;
        }
      });
  auto done = async::sync_wait(ctx, std::move(work));
  REQUIRE(done.has_value());
  CHECK(calls == paths.size());
  CHECK(made == paths.size());
  for (std::size_t i = 0, c = 0; i < paths.size(); ++i) {
    CAPTURE(i);
    if (i == 2) {
      CHECK(!got[i].has_value());
      CHECK(failed[i]);
      continue;
    }
    CHECK(!failed[i]);
    REQUIRE(got[i].has_value());
    CHECK(*got[i] == blake3pp::hash(contents[c++]));
  }

  // Nothing to do completes too, with no callback.
  calls = 0;
  auto empty = async::sync_wait(
      ctx, async::async_update_files(
               ctx, std::span<const fs::path>{}, sched, {},
               [](std::size_t) { return blake3pp::hasher{}; },
               [&](std::size_t, blake3pp::hasher&, const async::file_outcome&) noexcept { ++calls; }));
  REQUIRE(empty.has_value());
  CHECK(calls == 0);
}

// A stop from the RECEIVER, not from the context: the many-files operation
// has to reach the files already in flight as well as the ones it has not
// started, because a when_all sibling failing is how a caller cancels it.
TEST_CASE("a receiver's stop ends async_update_files, in flight and not") {
  constexpr std::size_t files = 6;
  std::vector<std::vector<std::byte>> contents;
  std::vector<std::unique_ptr<temp_file>> temps;
  std::vector<fs::path> paths;
  for (std::size_t i = 0; i < files; ++i) {
    contents.push_back(pattern(32 * 64 * 1024 + i, 70 + static_cast<std::uint32_t>(i)));
    temps.push_back(std::make_unique<temp_file>(contents.back()));
    paths.push_back(temps.back()->path);
  }

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  unsigned calls = 0;
  unsigned stopped = 0;
  ex::inplace_stop_source src;
  auto work = async::async_update_files(
      ctx, paths, sched, {.in_flight = 2},
      [](std::size_t) { return blake3pp::hasher{}; },
      [&](std::size_t, blake3pp::hasher&, const async::file_outcome& o) noexcept {
        ++calls;
        if (o.stopped) {
          ++stopped;
        }
        // The stop arrives once the first file has been reported, so some
        // files are in flight and some have not started.
        src.request_stop();
      });
  record rec;
  auto op = ex::connect(std::move(work), handle_receiver{&rec, src.get_token()});
  ex::start(op);
  ctx.run_until_idle();
  // Every file is accounted for exactly once, the operation completes
  // exactly once, and the stop was not silently ignored.
  CHECK(calls == paths.size());
  CHECK(stopped > 0);
  CHECK(rec.total() == 1);
  CHECK(rec.stops == 1);
  CHECK(!ctx.stop_requested());  // the receiver's stop is not the context's
}

// A byte budget for the arena is the knob a caller actually has.
TEST_CASE("arena_bytes sizes the window count") {
  async::io_context by_bytes({.window_bytes = 64 * 1024,
                              .queue_depth = 2,
                              .arena_bytes = 8 * 64 * 1024,
                              .io = blake3pp::io_mode::buffered});
  CHECK(by_bytes.windows() == 8);
  async::io_context floor({.window_bytes = 64 * 1024,
                           .queue_depth = 4,
                           .arena_bytes = 64 * 1024,
                           .io = blake3pp::io_mode::buffered});
  CHECK(floor.windows() == 4);  // never fewer than the queue depth
}

TEST_CASE("several files run on one context at once") {
  // Four files, two windows: the pool runs out, and a pipeline that
  // finds none resumes when another gives one back.
  constexpr unsigned files = 4;
  std::vector<std::vector<std::byte>> contents;
  std::vector<std::unique_ptr<temp_file>> temps;
  std::vector<blake3pp::digest> want;
  for (unsigned i = 0; i < files; ++i) {
    contents.push_back(pattern(3 * 64 * 1024 + 64 * i, 20 + i));
    temps.push_back(std::make_unique<temp_file>(contents.back()));
    want.push_back(blake3pp::hash(contents.back()));
  }

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  std::vector<record> recs(files);
  using sender_t = decltype(async::async_hash_file(
      ctx, temps[0]->path, sched));
  using op_t = ex::connect_result_t<sender_t, move_only_receiver>;
  // An operation state is immovable, so it is constructed in place
  // through a conversion function, as the pipeline's own cells are.
  struct make_op {
    async::io_context* ctx;
    const fs::path* path;
    decltype(blake3pp::get_parallel_scheduler()) sched;
    record* rec;
    operator op_t() const {
      return ex::connect(async::async_hash_file(*ctx, *path, sched),
                         move_only_receiver{rec});
    }
  };
  std::vector<std::optional<op_t>> ops(files);
  for (unsigned i = 0; i < files; ++i) {
    ops[i].emplace(make_op{&ctx, &temps[i]->path, sched, &recs[i]});
    ex::start(*ops[i]);
  }
  ctx.run_until_idle();
  for (unsigned i = 0; i < files; ++i) {
    CAPTURE(i);
    CHECK(recs[i].total() == 1);
    CHECK(recs[i].values == 1);
    CHECK(recs[i].value == want[i]);
  }
}

TEST_CASE("a file that does not exist reports an error, not an exception") {
  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  record rec;
  auto op = ex::connect(
      async::async_hash_file(ctx, "/nonexistent/blake3pp/async", sched),
      move_only_receiver{&rec});
  ex::start(op);
  CHECK(rec.total() == 0);
  ctx.run_until_idle();
  CHECK(rec.total() == 1);
  CHECK(rec.errors == 1);
}

TEST_CASE("an empty file completes with the hasher untouched") {
  const temp_file f({});
  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  record rec;
  auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                        move_only_receiver{&rec});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(rec.values == 1);
  CHECK(rec.value == blake3pp::hash(std::span<const std::byte>{}));
}

TEST_CASE("a receiver stopped before the start completes set_stopped once") {
  const auto content = pattern(4 * 64 * 1024, 21);
  const temp_file f(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  ex::inplace_stop_source src;
  src.request_stop();
  record rec;
  auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                        handle_receiver{&rec, src.get_token()});
  ex::start(op);
  CHECK(rec.total() == 0);
  ctx.run_until_idle();
  CHECK(rec.total() == 1);
  CHECK(rec.stops == 1);
}

TEST_CASE("the context's stop ends every started operation exactly once") {
  // Large enough that a stop from another thread lands mid-file on most
  // attempts; the assertion holds either way, since a run that finished
  // first still completes exactly once.
  const auto content = pattern(64 * 64 * 1024, 22);
  const temp_file f(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  record rec;
  auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                        move_only_receiver{&rec});
  ex::start(op);
  std::thread stopper([&] { ctx.request_stop(); });
  ctx.run();
  stopper.join();
  CHECK(rec.total() == 1);
  CHECK(rec.errors == 0);
}

TEST_CASE("run returns on request_stop with nothing started") {
  async::io_context ctx(tight());
  std::thread stopper([&] { ctx.request_stop(); });
  ctx.run();  // blocks until the stop arrives
  stopper.join();
  CHECK(!ctx.stop_requested());
}

TEST_CASE("a context with nothing started returns from run_until_idle") {
  async::io_context ctx(tight());
  ctx.run_until_idle();
  ctx.run_until_idle();
  CHECK(!ctx.stop_requested());
}

TEST_CASE("a context is reusable after its operations complete") {
  const auto content = pattern(64 * 1024 + 3, 23);
  const temp_file f(content);
  const blake3pp::digest want = blake3pp::hash(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();

  for (int i = 0; i < 3; ++i) {
    CAPTURE(i);
    record rec;
    auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                          move_only_receiver{&rec});
    ex::start(op);
    ctx.run_until_idle();
    CHECK(rec.values == 1);
    CHECK(rec.value == want);
  }
}

TEST_CASE("the async digest matches the blocking one over many sizes") {
  async::io_context ctx({.window_bytes = 64 * 1024,
                         .queue_depth = 4,
                         .windows = 4,
                         .io = blake3pp::io_mode::buffered});
  auto sched = blake3pp::get_parallel_scheduler();

  for (const std::size_t len : {std::size_t{1}, std::size_t{1024},
                                std::size_t{64 * 1024 - 1},
                                std::size_t{64 * 1024},
                                std::size_t{64 * 1024 + 1},
                                std::size_t{5 * 64 * 1024},
                                std::size_t{5 * 64 * 1024 + 4097}}) {
    CAPTURE(len);
    const auto content = pattern(len, static_cast<std::uint32_t>(len));
    const temp_file f(content);
    record rec;
    auto op = ex::connect(async::async_hash_file(ctx, f.path, sched),
                          move_only_receiver{&rec});
    ex::start(op);
    ctx.run_until_idle();
    CHECK(rec.values == 1);
    CHECK(rec.value == blake3pp::hash(content));
  }
}

TEST_CASE("a keyed async hash matches the keyed in-memory one") {
  std::array<std::byte, blake3pp::key_size> key{};
  for (std::size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<std::byte>(i + 1);
  }
  const auto content = pattern(3 * 64 * 1024, 24);
  const temp_file f(content);

  blake3pp::hasher want = blake3pp::hasher::keyed(key);
  want.update(content);

  async::io_context ctx(tight());
  auto sched = blake3pp::get_parallel_scheduler();
  record rec;
  auto op = ex::connect(
      async::async_hash_file(ctx, f.path, sched, {.mode = blake3pp::hash_mode::keyed(key)}),
      move_only_receiver{&rec});
  ex::start(op);
  ctx.run_until_idle();
  CHECK(rec.values == 1);
  CHECK(rec.value == want.finalize());
}

}  // TEST_SUITE
