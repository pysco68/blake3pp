#pragma once

/// @file
/// EXPERIMENTAL. File hashing as senders, over a context the caller
/// drives.
///
/// The blocking entry points in parallel_io.hpp run one file and own
/// everything they need for it: a driver, an arena of windows, and the
/// thread that calls them. That is the right shape for one file and the
/// wrong one for a thousand, where the arena is allocated and faulted in
/// once per call and no two files ever overlap.
///
/// Here the storage moves up. An io_context owns the driver, the window
/// arena and the run queue; a sender borrows windows from it for as long
/// as one file takes, and several senders may be in flight at once. One
/// thread runs the context, and every operation completes on it; an
/// operation may be started from any thread, and its file is opened and
/// its reads begin on the running thread.
///
/// ```cpp
/// blake3pp::async::io_context ctx;
/// exec::static_thread_pool pool{std::thread::hardware_concurrency()};
/// std::thread runner([&] { ctx.run(); });  // until request_stop()
///
/// auto work = stdexec::when_all(
///     blake3pp::async::async_hash_file(ctx, "a.bin", pool.get_scheduler()),
///     blake3pp::async::async_hash_file(ctx, "b.bin", pool.get_scheduler()));
/// auto [a, b] = stdexec::sync_wait(std::move(work)).value();
///
/// ctx.request_stop();
/// runner.join();
/// ```
///
/// A thread with nothing else to do can drive the context itself:
/// start the operations, then run_until_idle() returns once they have
/// completed.
///
/// What is experimental about it: the error channels and the names of
/// the context options. The run model and the lifetime rules below are
/// the parts meant to stay.
///
/// LIFETIMES. A started operation must not outlive its context, its
/// scheduler or (for async_update_file) its hasher and path, and a
/// context with a started, uncompleted operation must not be destroyed.
/// The hasher an async_update_file names is the operation's alone until
/// it completes.

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include <blake3pp/async_context.hpp>
#include <blake3pp/core.hpp>
#include <blake3pp/detail/async/file_op.hpp>
#include <blake3pp/detail/async/files_op.hpp>
#include <blake3pp/detail/async/sync_wait.hpp>
#include <blake3pp/detail/exec/ex.hpp>
#include <blake3pp/io.hpp>
#include <blake3pp/parallel.hpp>
#include <blake3pp/trace.hpp>

namespace blake3pp::async {

/// Streams a file into a hasher over a context, as a sender.
///
/// Completes with set_value(), set_error(std::error_code),
/// set_error(std::exception_ptr) or set_stopped(), always on the thread
/// running the context.
///
/// @param ctx    The context whose windows and driver this borrows. It
///               must outlive the operation.
/// @param h      The hasher to stream into. It must outlive the
///               operation, and nothing else may touch it while this
///               runs; it keeps its mode, so keyed and derive_key
///               hashers work as they do everywhere else.
/// @param path   The file to read; copied.
/// @param sched  Where the subtree compressions run.
/// @param opts   Per-call knobs. The window geometry is the context's;
///               what is left here is direct_io, which can only turn the
///               context's default off. `opts.trace` is not consulted:
///               tracing is the next argument.
/// @param tracer How to record (<blake3pp/trace.hpp>): the default
///               null_tracer records nothing; buffer_tracer{&buf} fills
///               the buffer with this file's window records. A type
///               rather than an option, because it becomes part of the
///               operation state's type.
template <stack_budget Budget, class Sched, tracer Tracer = null_tracer>
  requires ex::scheduler<std::remove_cvref_t<Sched>>
[[nodiscard]] auto async_update_file(basic_io_context<Budget>& ctx, hasher& h,
                                     std::filesystem::path path, Sched&& sched,
                                     const file_io_options& opts = {},
                                     Tracer tracer = {}) {
  return detail::update_file_sender<Budget, std::remove_cvref_t<Sched>, void,
                                    file_io_options, Tracer>(
      ctx, &h, std::move(path), std::forward<Sched>(sched), opts, tracer);
}

/// Hashes a whole file over a context, as a sender.
///
/// Completes with set_value(digest), set_error(std::error_code),
/// set_error(std::exception_ptr) or set_stopped(), always on the thread
/// running the context. The hasher is the operation's own.
///
/// @param ctx    The context whose windows and driver this borrows.
/// @param path   The file to read; copied.
/// @param sched  Where the subtree compressions run.
/// @param opts   Per-call knobs: the arch, the mode, and direct_io. Copied
///               into the operation, mode included, so nothing it names
///               has to outlive the call. `opts.trace` is not consulted.
/// @param tracer How to record, as for async_update_file().
template <stack_budget Budget, class Sched, tracer Tracer = null_tracer>
  requires ex::scheduler<std::remove_cvref_t<Sched>>
[[nodiscard]] auto async_hash_file(basic_io_context<Budget>& ctx,
                                   std::filesystem::path path, Sched&& sched,
                                   const hash_file_options& opts = {},
                                   Tracer tracer = {}) {
  return detail::update_file_sender<Budget, std::remove_cvref_t<Sched>, digest,
                                    hash_file_options, Tracer>(
      ctx, nullptr, std::move(path), std::forward<Sched>(sched), opts, tracer);
}

/// async_update_file() for a path type from another filesystem library
/// (e.g. boost::filesystem::path): anything with a `native()` the standard
/// path accepts, bridged without transcoding.
template <stack_budget Budget, blake3pp::detail::foreign_path P, class Sched,
          tracer Tracer = null_tracer>
  requires ex::scheduler<std::remove_cvref_t<Sched>>
[[nodiscard]] auto async_update_file(basic_io_context<Budget>& ctx, hasher& h,
                                     const P& path, Sched&& sched,
                                     const file_io_options& opts = {},
                                     Tracer tracer = {}) {
  return async_update_file(ctx, h, std::filesystem::path(path.native()),
                           std::forward<Sched>(sched), opts, tracer);
}

/// async_hash_file() for a foreign path type.
template <stack_budget Budget, blake3pp::detail::foreign_path P, class Sched,
          tracer Tracer = null_tracer>
  requires ex::scheduler<std::remove_cvref_t<Sched>>
[[nodiscard]] auto async_hash_file(basic_io_context<Budget>& ctx,
                                   const P& path, Sched&& sched,
                                   const hash_file_options& opts = {},
                                   Tracer tracer = {}) {
  return async_hash_file(ctx, std::filesystem::path(path.native()),
                         std::forward<Sched>(sched), opts, tracer);
}

/// Streams many files into hashers over a context, a bounded number at a
/// time, as a sender. Each file's hasher comes from `make(index)`; when
/// the file has been streamed, or has failed, `done(index, h, outcome)`
/// is called on the context's thread with that hasher and the outcome,
/// in whatever order the files finish. The sender completes once, with
/// set_value() after the last outcome, set_error(exception_ptr) if its
/// own bookkeeping failed, or set_stopped() when a stop ended the run,
/// in which case files that never started are reported as stopped.
///
/// @param ctx    The context whose windows and driver this borrows.
/// @param paths  The files; the span must outlive the operation.
/// @param sched  Where the subtree compressions run.
/// @param opts   How many files run at once, and the per-file knobs.
/// @param make   `hasher(std::size_t index)`: the hasher for a file,
///               with its mode (plain, keyed, derive_key) and variant.
/// @param done   `void(std::size_t index, hasher& h, const
///               file_outcome&) noexcept`: the file's end.
/// @param tracer How to record, as for async_update_file(): one buffer
///               for every file in flight, whose window records carry
///               the window index within its file. `opts.io.trace` is
///               not consulted.
template <stack_budget Budget, class Sched, class MakeHasher, class OnDone,
          tracer Tracer = null_tracer>
  requires ex::scheduler<std::remove_cvref_t<Sched>> &&
           std::is_invocable_r_v<hasher, MakeHasher&, std::size_t> &&
           std::is_nothrow_invocable_v<OnDone&, std::size_t, hasher&,
                                       const file_outcome&>
[[nodiscard]] auto async_update_files(basic_io_context<Budget>& ctx,
                                      std::span<const std::filesystem::path> paths,
                                      Sched&& sched,
                                      const many_files_options& opts,
                                      MakeHasher make, OnDone done,
                                      Tracer tracer = {}) {
  return detail::update_files_sender<Budget, std::remove_cvref_t<Sched>,
                                     MakeHasher, OnDone, Tracer>(
      ctx, paths, std::forward<Sched>(sched), opts, std::move(make),
      std::move(done), tracer);
}

/// Starts `sndr` and drives the context on this thread until it
/// completes. Returns the values as a tuple, an empty optional for
/// set_stopped(), and rethrows an error (an error_code arrives as
/// std::system_error). The sender must have exactly one value
/// completion, as for ex::sync_wait; any sender over this context's
/// operations qualifies, composed or not, and it may complete on any
/// thread. Other operations started on the context keep running meanwhile
/// and may still be in flight when this returns. The completion is over
/// when this returns, wake included: with nothing else in flight, the
/// context may be destroyed straight away.
template <stack_budget Budget, class Sender>
auto sync_wait(basic_io_context<Budget>& ctx, Sender&& sndr) {
  // Asking the sender what it completes with needs a receiver environment
  // to ask against, and the answer is what names the tuple this returns.
  // Any sync_receiver's environment will do -- the tuple is not part of
  // it -- so the query uses a throwaway instantiation rather than the one
  // built below, which cannot be named until the tuple is known.
  using env_t = decltype(blake3pp::ex::get_env(
      std::declval<const detail::sync_receiver<std::tuple<>>&>()));
  using tuple_t = blake3pp::ex::value_types_of_t<std::remove_cvref_t<Sender>,
                                                 env_t, std::tuple,
                                                 std::type_identity_t>;
  detail::sync_state<tuple_t> st;
  auto op = blake3pp::ex::connect(
      std::forward<Sender>(sndr),
      detail::sync_receiver<tuple_t>{&st, &ctx.host().loop()});
  bool started = false;
  try {
    ctx.run_until(st.done, [&]() noexcept {
      started = true;
      blake3pp::ex::start(op);
    });
  } catch (...) {
    // The context was not this thread's to drive -- another thread is in
    // run(), or this is a completion on the context's own thread -- and
    // nothing was started: the misuse is reported, nothing wound down.
    if (!started) {
      throw;
    }
    // `op` is started and unfinished, and the context still has it
    // linked: destroying it on the way out of this frame would leave the
    // loop walking a dead node. So the run is stopped and wound down
    // first, the same way a failing round winds its own scope down.
    ctx.request_stop();
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
      if (st.done.load(std::memory_order_acquire)) {
        break;
      }
      try {
        ctx.run_until_idle();
      } catch (...) {
        // Whatever the driver is doing, it is not getting better by
        // being asked differently; the loop below decides.
      }
    }
    if (!st.done.load(std::memory_order_acquire)) {
      std::fprintf(stderr,
                   "blake3pp: an io_context could not be wound down while a "
                   "sync_wait() operation was still in flight; it cannot be "
                   "destroyed without leaving the context a dead node\n");
      std::abort();
    }
    // A drive() that threw before reaching the loop never waited for the
    // receiver's wake; nothing may be destroyed until it is over.
    ctx.host().loop().settle_publishers();
    throw;
  }
  if (st.error != nullptr) {
    std::rethrow_exception(st.error);
  }
  if (st.stopped) {
    return std::optional<tuple_t>{};
  }
  return std::move(st.value);
}

}  // namespace blake3pp::async
