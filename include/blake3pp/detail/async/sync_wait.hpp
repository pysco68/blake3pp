#pragma once

// The receiver and the state behind async_io.hpp's sync_wait(), and the
// test seam between its flag and its wake.
//
// Internal to the library.

#include <atomic>
#include <exception>
#include <optional>
#include <system_error>
#include <utility>

#include <blake3pp/detail/drivers/io_driver.hpp>
#include <blake3pp/detail/exec/ex_compat.hpp>
#include <blake3pp/detail/pipeline/driver_loop.hpp>

namespace blake3pp::async::detail {

// Where sync_wait() parks a completion. `done` is atomic and the
// waiting thread is woken through the driver, because the last stage of
// a composed sender need not run on the context's thread: a
// continues_on() to a pool scheduler finishes this chain somewhere else,
// and a plain flag read by a thread parked in poll() would never be
// seen.
template <class Tuple>
struct sync_state {
  std::optional<Tuple> value;
  std::exception_ptr error;
  bool stopped = false;
  std::atomic<bool> done{false};
};

#if defined(BLAKE3PP_TEST_IO_SEAMS)
// Runs between sync_wait()'s receiver setting its flag and waking the
// context, which is where a waiter that did not wait for the wake would
// return and destroy what the wake still reaches. Test builds only; the
// library never instantiates sync_wait().
inline namespace test_seams {
inline void (*before_sync_wake)() noexcept = nullptr;
}
#endif

using sync_loop = blake3pp::detail::driver_loop<blake3pp::detail::io_driver>;

template <class Tuple>
struct sync_receiver {
  using receiver_concept = blake3pp::detail::ex_compat::receiver_tag;
  sync_receiver(sync_state<Tuple>* s, sync_loop* loop) noexcept
      : st_(s), loop_(loop) {}
  template <class... Ts>
  void set_value(Ts&&... ts) const noexcept {
    try {
      st_->value.emplace(std::forward<Ts>(ts)...);
    } catch (...) {
      st_->error = std::current_exception();
    }
    finish();
  }
  void set_error(std::error_code ec) const noexcept {
    st_->error = std::make_exception_ptr(std::system_error(ec));
    finish();
  }
  void set_error(std::exception_ptr e) const noexcept {
    st_->error = std::move(e);
    finish();
  }
  void set_stopped() const noexcept {
    st_->stopped = true;
    finish();
  }

 private:
  // The flag last, after everything the waiting thread will read, and the
  // wake after the flag. The waiter may return as soon as it sees the
  // flag, destroying this receiver with its operation and then possibly
  // the context, so the loop is held as a publisher across both: its
  // run_until does not return until the wake is over. The loop pointer is
  // copied out first, because the receiver may be gone by the time the
  // pin is released.
  void finish() const noexcept {
    sync_loop* const loop = loop_;
    const sync_loop::publishing pin{loop};
    st_->done.store(true, std::memory_order_release);
#if defined(BLAKE3PP_TEST_IO_SEAMS)
    if (before_sync_wake != nullptr) {
      before_sync_wake();
    }
#endif
    loop->driver().wake();
  }

  sync_state<Tuple>* st_;
  sync_loop* loop_;
};

}  // namespace blake3pp::async::detail
