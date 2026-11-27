#pragma once

/// @file
/// EXPERIMENTAL. The context the senders of async_io.hpp run on, its
/// options, and what a many-files operation reports per file. The run
/// model and the lifetime rules are documented in async_io.hpp, which
/// includes this header.

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <system_error>

#include <blake3pp/detail/async/node.hpp>
#include <blake3pp/detail/drivers/io_driver.hpp>
#include <blake3pp/detail/pipeline/file_pipeline.hpp>
#include <blake3pp/detail/plan/io_geometry.hpp>
#include <blake3pp/detail/plan/stack_budget.hpp>
#include <blake3pp/io.hpp>

namespace blake3pp::async {

/// How much storage a context takes and how it opens files.
///
/// The geometry is the context's, not the call's: the arena is one
/// allocation shared by every operation, so the window size and the
/// number of windows are settled when the context is built. A single
/// operation may hold at most `queue_depth` of them at once, which is
/// what keeps one large file from starving the rest.
struct io_context_options {
  /// Bytes per window, 8 MiB by default; rounded down to a power-of-2
  /// multiple of chunk_size, minimum 64 KiB.
  std::size_t window_bytes = blake3pp::detail::default_window_bytes;
  /// Windows one operation may hold at once, four by default; clamped to
  /// [2, 256].
  unsigned queue_depth = blake3pp::detail::default_queue_depth;
  /// Windows in the shared arena, at window_bytes each. Zero means what
  /// the plan asks for, which at the defaults is 16 windows and so a
  /// 128 MiB arena -- several operations' worth already. Clamped to the
  /// same ceiling as queue_depth, because every window costs the same
  /// window_bytes whether it was asked for as a count or as a budget.
  unsigned windows = 0;
  /// The arena as a byte budget instead: when non-zero, the window count
  /// is this divided by the window size, at least queue_depth and under
  /// the same ceiling, and `windows` is ignored. The budget is what a caller
  /// knows; how many windows it buys depends on the window size.
  std::size_t arena_bytes = 0;
  /// Bypass the page cache where the platform supports it, per file.
  /// A file whose window grid is unaligned is opened buffered whatever
  /// this says, because every window after an unaligned one starts
  /// unaligned too.
  bool direct_io = true;
  /// Issue reads on the kernel's I/O worker threads; see
  /// file_io_options.
  bool offload_submit = true;
  /// Windows: prefer the I/O ring (Windows 11, `ioringapi.h`) over the
  /// completion port where the machine has one. Off selects the port,
  /// which is also what a machine without a ring gets; the engaged rung
  /// is reported after the fact and names which one ran.
  bool ioring = true;
};

/// A driver, an arena of windows and the one thread that runs them.
///
/// One thread may call run() or run_until_idle(); every other thread may
/// call request_stop(), and may start operations on the context: a
/// started operation joins the loop's list through an atomic push, and
/// everything it does -- the open, the plan, the reads -- happens on the
/// running thread from its first round. Operations complete on the
/// running thread, inside the run call, which is also the only place a
/// receiver of one of these senders is ever invoked.
///
/// @tparam Budget What a window's part table may take. It is the
///                context's rather than the call's because the context
///                owns the tables; see stack_budget.
template <stack_budget Budget = default_stack_budget>
class basic_io_context {
 public:
  /// What continues_on() takes to come back to this context.
  using scheduler_type =
      blake3pp::detail::driver_scheduler<blake3pp::detail::io_driver>;

  explicit basic_io_context(const io_context_options& opts = {})
      : opts_(opts),
        plan_(blake3pp::detail::plan_pipeline(0, opts.window_bytes,
                                              opts.queue_depth, opts.direct_io,
                                              /*file_bytes=*/0)),
        // Every window holds at most one read, so the pool's size is
        // also the most the driver can ever have outstanding.
        drv_(blake3pp::detail::engine_of(opts), pool_windows(opts, plan_)),
        host_(drv_, pool_windows(opts, plan_), plan_.window_bytes) {}

  basic_io_context(const basic_io_context&) = delete;
  basic_io_context& operator=(const basic_io_context&) = delete;

  ~basic_io_context() {
    // P2300's rule: an operation state may not be destroyed between
    // start() and its completion, and the context is what would have
    // completed it.
    assert(head_ == nullptr && pending_.load(std::memory_order_acquire) == nullptr &&
           "an io_context was destroyed with an operation started and not "
           "completed");
  }

  /// Where a stage comes back to when it has to touch the driver again.
  [[nodiscard]] scheduler_type scheduler() noexcept {
    return host_.loop().scheduler();
  }

  /// Runs until request_stop() has been called and nothing is owed.
  ///
  /// With nothing started it blocks until request_stop(), which is what
  /// a thread dedicated to the context wants; run_until_idle() is the
  /// call for a thread that has other work.
  void run() { drive(/*until_idle=*/false); }

  /// Runs until no operation is in flight, then returns. A context with
  /// nothing started returns immediately.
  void run_until_idle() { drive(/*until_idle=*/true); }

  /// Runs until `done` reads true, whichever thread sets it; other
  /// operations may still be in flight when it returns. What sync_wait()
  /// drives. The flag is atomic because a composed sender's last stage
  /// may complete off this thread, and whoever sets it must then wake
  /// this context -- which is what sync_wait()'s receiver does.
  void run_until(const std::atomic<bool>& done) {
    drive(/*until_idle=*/false, &done);
  }

  /// How many windows the arena holds.
  [[nodiscard]] unsigned windows() const noexcept {
    return pool_windows(opts_, plan_);
  }

  /// Asks every started operation to stop and wakes the running thread.
  /// Safe from any thread, as starting an operation is.
  void request_stop() noexcept {
    stop_.store(true, std::memory_order_release);
    drv_.wake();
  }

  /// Whether a stop has been requested. It stays set until a run returns
  /// with no operation live or waiting to be adopted, and clears there.
  [[nodiscard]] bool stop_requested() const noexcept {
    return stop_.load(std::memory_order_acquire);
  }

  /// @cond INTERNAL
  // sync_wait()'s spelling of run_until(): `start` runs once this thread
  // holds the context, so a claim that fails -- another thread is running
  // it -- throws before anything has been started on it.
  template <class Start>
  void run_until(const std::atomic<bool>& done, Start&& start) {
    drive(/*until_idle=*/false, &done, start);
  }

  // What a sender's operation state needs; not public API.
  [[nodiscard]] blake3pp::detail::pipeline_host<Budget,
                                                blake3pp::detail::io_driver>&
  host() noexcept {
    return host_;
  }
  [[nodiscard]] blake3pp::detail::io_driver& driver() noexcept { return drv_; }
  [[nodiscard]] const io_context_options& options() const noexcept {
    return opts_;
  }

  // Joins the loop's round-robin, from any thread. The node is the
  // caller's; it waits on the pending list until the running thread
  // adopts it at the top of a pass, and leaves the list when it reports.
  void link(detail::pipeline_node* n) noexcept {
    n->next = pending_.load(std::memory_order_relaxed);
    while (!pending_.compare_exchange_weak(n->next, n,
                                           std::memory_order_release,
                                           std::memory_order_relaxed)) {
    }
    // A node started from another operation's completion joins a loop
    // that is already running; one started before run() is picked up
    // when it begins. Either way the driver is nudged, because the loop
    // may be parked in poll().
    drv_.wake();
  }
  /// @endcond

 private:
  static unsigned pool_windows(
      const io_context_options& opts,
      const blake3pp::detail::pipeline_plan& plan) noexcept {
    const unsigned ceiling = blake3pp::detail::max_queue_depth;
    if (opts.arena_bytes != 0) {
      const std::size_t by_budget =
          opts.arena_bytes / std::max<std::size_t>(1, plan.window_bytes);
      return static_cast<unsigned>(std::clamp<std::size_t>(
          by_budget, std::max(1u, plan.reads_in_flight), ceiling));
    }
    // A count given outright is clamped like one derived from a budget:
    // every window is window_bytes of arena, so the two requests have the
    // same ceiling whichever way they are spelled.
    return opts.windows != 0 ? std::min(opts.windows, ceiling) : plan.windows;
  }

  struct no_start {
    void operator()() const noexcept {}
  };

  template <class Start = no_start>
  void drive(bool until_idle, const std::atomic<bool>* until = nullptr,
             Start&& start = {}) {
    // Reported in every build, like the pipeline's own stall report and for
    // the same reason: two threads inside one context is a shape a caller
    // configured, not a bug a sanitizer lane would find, and under NDEBUG
    // the second one would walk the operation list the first is mutating.
    // run() is not noexcept, so this one can be thrown.
    if (running_.exchange(true, std::memory_order_acq_rel)) {
      throw std::logic_error(
          "blake3pp: a second thread called run() on an io_context; only one "
          "may run it, and the others may call request_stop() and start "
          "operations");
    }
    // Whatever leaves this frame, the context is runnable again: an
    // exception out of the driver's poll leaves the started operations
    // linked and unfinished, and the next run() continues them.
    struct running_guard {
      std::atomic<bool>& flag;
      ~running_guard() { flag.store(false, std::memory_order_release); }
    } const guard{running_};
    start();
    blake3pp::detail::loop_status status{};
    host_.loop().run_until(
        status,
        [&] {
          adopt_pending();
          forward_stop();
          // Every live operation runs before any completion is reported.
          // An operation a report starts goes onto pending_ (link()) and
          // is adopted on the next pass, never into this one.
          const rounds r = run_rounds();
          report_finished(r.done);
          status.outstanding = r.owed;
          // A report may have started another operation; it is pending,
          // not live, so the list is consulted too.
          status.done =
              (until != nullptr && until->load(std::memory_order_acquire)) ||
              (live_ == 0 &&
               pending_.load(std::memory_order_acquire) == nullptr &&
               (until_idle || stop_.load(std::memory_order_acquire)));
        },
        [&] {
          // Nothing owed, nothing to run, and nothing the driver can
          // deliver. For a context that is not a misconfiguration: it is
          // a thread waiting for work or for a stop, so it sleeps.
          // run_until only calls this when it is about to block, and a
          // wake() from link() or request_stop() is what ends it.
        });
    // The stop is cleared only once there is nothing left for it to reach:
    // a sync_wait that returns on its own flag can leave siblings live, and
    // they, plus anything started while the stop stands, must still see it.
    if (live_ == 0 && pending_.load(std::memory_order_acquire) == nullptr) {
      stop_.store(false, std::memory_order_release);
    }
  }

  // The four steps of one pass, all on the running thread.

  // Operations started since the last pass, from any thread, join the
  // list.
  void adopt_pending() noexcept {
    for (detail::pipeline_node* n =
             pending_.exchange(nullptr, std::memory_order_acquire);
         n != nullptr;) {
      detail::pipeline_node* const next = n->next;
      n->next = head_;
      head_ = n;
      ++live_;
      n = next;
    }
  }

  // A context-wide stop reaches every live operation, every pass.
  void forward_stop() noexcept {
    if (stop_.load(std::memory_order_acquire)) {
      for (detail::pipeline_node* n = head_; n != nullptr; n = n->next) {
        n->request_stop();
      }
    }
  }

  // One round for each live operation. The finished ones leave the list
  // for `done`, in no particular order; `owed` sums what the others still
  // have in flight.
  struct rounds {
    detail::pipeline_node* done = nullptr;
    unsigned owed = 0;
  };
  [[nodiscard]] rounds run_rounds() noexcept {
    rounds r;
    detail::pipeline_node** link = &head_;
    while (*link != nullptr) {
      detail::pipeline_node* const n = *link;
      n->round();
      if (n->finished()) {
        *link = n->next;
        --live_;
        n->next = r.done;
        r.done = n;
      } else {
        r.owed += n->outstanding();
        link = &n->next;
      }
    }
    return r;
  }

  // Reports each finished operation. A report may destroy its operation
  // and may start another, so the link is read first.
  static void report_finished(detail::pipeline_node* done) noexcept {
    while (done != nullptr) {
      detail::pipeline_node* const n = done;
      done = n->next;
      n->next = nullptr;
      n->report();
    }
  }

  io_context_options opts_;
  blake3pp::detail::pipeline_plan plan_;
  blake3pp::detail::io_driver drv_;
  blake3pp::detail::pipeline_host<Budget, blake3pp::detail::io_driver> host_;
  detail::pipeline_node* head_ = nullptr;
  unsigned live_ = 0;
  // Started and not yet adopted by the loop: the one list another thread
  // writes.
  std::atomic<detail::pipeline_node*> pending_{nullptr};
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_{false};
};

/// The context, with the default part-table budget.
using io_context = basic_io_context<default_stack_budget>;

/// How one file of a many-files operation ended. The outcome is reported
/// to the caller's callback; the operation itself completes once, after
/// every file has an outcome.
struct file_outcome {
  /// The error_code channel: an open or a read that failed.
  std::error_code error{};
  /// The exception channel: everything else that went wrong.
  std::exception_ptr exception{};
  /// The file was stopped, or never started because a stop came first.
  bool stopped = false;
  /// Whether the hasher holds the whole file.
  [[nodiscard]] bool ok() const noexcept {
    return !error && exception == nullptr && !stopped;
  }
};

/// Knobs for async_update_file(). The window geometry and the read
/// mechanism are the context's (io_context_options).
struct file_options {
  /// Bypass the page cache. This can only turn the context's direct_io
  /// off for this file, not on.
  bool direct_io = true;
};

/// Knobs for async_hash_file(): file_options, plus the hasher the
/// operation builds.
struct hash_options {
  /// The SIMD variant of the hasher.
  arch a = arch::auto_detect;
  /// Plain, keyed or key-derivation mode, as for hash_file_options. The
  /// sender copies it, key or context included, so nothing it names has
  /// to outlive the call.
  hash_mode mode{};
  /// As for file_options.
  bool direct_io = true;
};

/// Knobs for async_update_files().
struct many_files_options {
  /// Files in flight at once. Zero means as many as the context has
  /// windows, so that every file in flight can hold a window; the
  /// context's window admission shares them out from there. A file
  /// smaller than one window is one read, so this is the count that
  /// keeps a device and a pool busy over many small files.
  unsigned in_flight = 0;
  /// As for file_options, for every file of the batch.
  bool direct_io = true;
};

}  // namespace blake3pp::async
