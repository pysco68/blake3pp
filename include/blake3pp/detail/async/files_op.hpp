#pragma once

// The many-files operation behind async_update_files(), and its sender:
// a bounded number of one-file operations, each slot refilled once its
// file has reported.
//
// Internal to the library.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>

#include <blake3pp/async_context.hpp>
#include <blake3pp/core.hpp>
#include <blake3pp/detail/async/file_op.hpp>
#include <blake3pp/detail/exec/ex.hpp>
#include <blake3pp/detail/exec/ex_compat.hpp>
#include <blake3pp/io.hpp>
#include <blake3pp/trace.hpp>

namespace blake3pp::async::detail {

// The trace records' file id for the batch's `index`th file. The id is
// 32 bits wide, so every file from UINT32_MAX on shares that id rather
// than wrapping onto the first files' ids.
[[nodiscard]] constexpr std::uint32_t trace_file_id(std::size_t index) noexcept {
  return static_cast<std::uint32_t>(
      std::min<std::uint64_t>(index, std::numeric_limits<std::uint32_t>::max()));
}

// Many files over one context, a bounded number in flight: a node that
// owns up to `in_flight` child operations and refills a slot from its
// own round once the child in it has reported. The child reports from
// inside the loop's report phase and the slot is recycled in the next
// round, so no operation state is destroyed inside its own completion.
//
// Each file's outcome goes to the callback with the hasher that
// streamed it; the operation completes once, with set_value() after
// the last outcome, or set_stopped() when a stop ended it. Per-file
// failures are outcomes, not completions: one unreadable file does not
// end the run.
template <stack_budget Budget, class Sched, class MakeHasher, class OnDone,
          class Receiver, tracer Tracer>
class update_files_op final : public pipeline_node {
 public:
  using operation_state_concept =
      blake3pp::detail::ex_compat::operation_state_tag;
  using child_sender =
      update_file_sender<Budget, Sched, void, file_options, Tracer>;

  update_files_op(basic_io_context<Budget>& ctx,
                  std::span<const std::filesystem::path> paths, Sched sched,
                  const many_files_options& opts, MakeHasher make, OnDone done,
                  Tracer tracer, Receiver r)
      : ctx_(&ctx),
        paths_(paths),
        sched_(std::move(sched)),
        opts_(opts),
        make_(std::move(make)),
        done_(std::move(done)),
        tracer_(tracer),
        rcvr_(std::move(r)) {}

  update_files_op(const update_files_op&) = delete;
  update_files_op& operator=(const update_files_op&) = delete;

  void start() noexcept {
    // One slot per window rather than one per full read queue: a slot
    // reserving a queue of windows under-counts the files exactly where
    // files are small and need one read each. Measured on the four-drive
    // PCIe 5 stripe (EPYC 8124P, 32 threads, kernel 7.0) over 2000 x 1 MiB
    // files: 3.7 GiB/s at two slots, 11.6 at eight, 15.0 at sixteen, and
    // within 5% of that from there to sixty-four.
    const unsigned width =
        opts_.in_flight != 0 ? opts_.in_flight : std::max(1u, ctx_->windows());
    watch_receiver_stop();
    try {
      // Slots hold operation states, which do not move: one allocation,
      // sized once, never grown.
      width_ = std::min<std::size_t>(width, paths_.size());
      slots_ = std::make_unique<slot[]>(width_);
    } catch (...) {
      eptr_ = std::current_exception();
    }
    ctx_->link(this);
  }

  void round() noexcept override {
    if (eptr_ != nullptr) {
      return;
    }
    for (slot& s : std::span{slots_.get(), width_}) {
      if (s.state == slot_state::reported) {
        recycle(s);
      }
      if (s.state == slot_state::free && !stop_.stop_requested() &&
          next_ < paths_.size()) {
        start_slot(s, next_++);
      }
    }
    if (stop_.stop_requested()) {
      // Files that never started are stopped outcomes, reported in order.
      while (next_ < paths_.size()) {
        done_(next_, spare_, file_outcome{.stopped = true});
        ++next_;
        ++reported_;
      }
    }
  }

  [[nodiscard]] bool finished() const noexcept override {
    return eptr_ != nullptr || reported_ == paths_.size();
  }

  [[nodiscard]] unsigned outstanding() const noexcept override { return 0; }

  // From the context's own request_stop, on the running thread. The
  // receiver's token arrives through the same source from any thread.
  void request_stop() noexcept override { stop_.request_stop(); }

  void report() noexcept override {
    // The receiver's stop is done with before anything is reported: the
    // callback's destructor waits out one already running.
    rcvr_watch_.reset();
    if (eptr_ != nullptr) {
      blake3pp::ex::set_error(std::move(rcvr_), std::move(eptr_));
    } else if (stop_.stop_requested()) {
      blake3pp::ex::set_stopped(std::move(rcvr_));
    } else {
      blake3pp::ex::set_value(std::move(rcvr_));
    }
  }

 private:
  struct slot;

  // The environment a child runs in: the parent's stop token, so a stop
  // the parent took -- the context's, or the receiver's -- reaches every
  // file already in flight through the child's own watch, and not only the
  // files not yet started.
  struct child_env {
    blake3pp::ex::inplace_stop_token token;
    [[nodiscard]] blake3pp::ex::inplace_stop_token query(
        blake3pp::ex::get_stop_token_t) const noexcept {
      return token;
    }
  };

  // What a child completes into: the slot's outcome, through the parent.
  struct child_receiver {
    using receiver_concept = blake3pp::detail::ex_compat::receiver_tag;
    child_receiver(update_files_op* op, slot* s) noexcept : op_(op), s_(s) {}
    [[nodiscard]] child_env get_env() const noexcept {
      return {op_->stop_.get_token()};
    }
    void set_value() const noexcept { op_->child_done(*s_, {}); }
    void set_error(std::error_code ec) const noexcept {
      op_->child_done(*s_, file_outcome{.error = ec});
    }
    void set_error(std::exception_ptr e) const noexcept {
      op_->child_done(*s_, file_outcome{.exception = std::move(e)});
    }
    void set_stopped() const noexcept {
      op_->child_done(*s_, file_outcome{.stopped = true});
    }

   private:
    update_files_op* op_;
    slot* s_;
  };
  using child_op = blake3pp::ex::connect_result_t<child_sender, child_receiver>;

  // A stop from the receiver -- a when_all sibling failing, a stop_when --
  // requests the same source the context's request_stop() does, and nudges
  // the driver: the round that reports the files that never started is the
  // one this has to bring about.
  struct forward_stop_and_wake {
    update_files_op* op;
    void operator()() const noexcept {
      op->stop_.request_stop();
      op->ctx_->driver().wake();
    }
  };
  using receiver_token =
      blake3pp::ex::stop_token_of_t<blake3pp::ex::env_of_t<Receiver>>;
  using receiver_watch =
      blake3pp::ex::stop_callback_for_t<receiver_token, forward_stop_and_wake>;

  void watch_receiver_stop() noexcept {
    auto token = blake3pp::ex::get_stop_token(blake3pp::ex::get_env(rcvr_));
    if constexpr (blake3pp::ex::unstoppable_token<receiver_token>) {
      (void)token;
    } else {
      rcvr_watch_.emplace(std::move(token), forward_stop_and_wake{this});
    }
  }

  // A slot is free (h and op disengaged), running a file, or reported:
  // its file's outcome went to the callback from inside the child's own
  // completion, so the child cannot be destroyed there, and the next
  // round recycles the slot.
  enum class slot_state : std::uint8_t { free, running, reported };
  struct slot {
    std::size_t index = 0;
    std::optional<hasher> h;
    std::optional<child_op> op;
    slot_state state = slot_state::free;
  };

  // Builds the child in place: an operation state is immovable, so the
  // optional takes a conversion that constructs it where it will live.
  struct child_connect {
    update_files_op* op;
    slot* s;
    operator child_op() const {
      return blake3pp::ex::connect(
          child_sender(*op->ctx_, &*s->h, op->paths_[s->index], op->sched_,
                       file_options{.direct_io = op->opts_.direct_io},
                       op->tracer_, trace_file_id(s->index)),
          child_receiver{op, s});
    }
  };

  void start_slot(slot& s, std::size_t index) noexcept {
    s.index = index;
    try {
      s.h.emplace(make_(index));
      s.op.emplace(child_connect{this, &s});
    } catch (...) {
      // The file never started: its outcome is the exception, and the
      // slot stays free.
      recycle(s);
      done_(index, spare_, file_outcome{.exception = std::current_exception()});
      ++reported_;
      return;
    }
    s.state = slot_state::running;
    blake3pp::ex::start(*s.op);
  }

  // Back to free: the child first, then the hasher it streamed into.
  static void recycle(slot& s) noexcept {
    s.op.reset();
    s.h.reset();
    s.state = slot_state::free;
  }

  void child_done(slot& s, file_outcome o) noexcept {
    done_(s.index, *s.h, o);
    s.state = slot_state::reported;
    ++reported_;
    // The slot is refilled in this node's next round, and the loop may
    // be about to park with nothing owed: the nudge is what brings that
    // round.
    ctx_->driver().wake();
  }

  basic_io_context<Budget>* ctx_;
  std::span<const std::filesystem::path> paths_;
  Sched sched_;
  many_files_options opts_;
  MakeHasher make_;
  OnDone done_;
  Tracer tracer_;
  Receiver rcvr_;
  std::unique_ptr<slot[]> slots_;
  std::size_t width_ = 0;
  hasher spare_{};  // what a file that never started is reported with
  std::size_t next_ = 0;
  std::size_t reported_ = 0;
  // The one stop of this run: the context's request_stop() and the
  // receiver's token both go through it, and every child reads it from its
  // environment.
  blake3pp::ex::inplace_stop_source stop_;
  std::optional<receiver_watch> rcvr_watch_;
  std::exception_ptr eptr_;
};

template <stack_budget Budget, class Sched, class MakeHasher, class OnDone,
          tracer Tracer = null_tracer>
class update_files_sender {
 public:
  using sender_concept = blake3pp::detail::ex_compat::sender_tag;
  BLAKE3PP_EX_COMPLETION_SIGNATURES(blake3pp::ex::set_value_t(),
                                    blake3pp::ex::set_error_t(std::exception_ptr),
                                    blake3pp::ex::set_stopped_t());

  update_files_sender(basic_io_context<Budget>& ctx,
                      std::span<const std::filesystem::path> paths,
                      Sched sched, const many_files_options& opts,
                      MakeHasher make, OnDone done, Tracer tracer = Tracer{})
      : ctx_(&ctx),
        paths_(paths),
        sched_(std::move(sched)),
        opts_(opts),
        make_(std::move(make)),
        done_(std::move(done)),
        tracer_(tracer) {}

  [[nodiscard]] sender_env get_env() const noexcept {
    return {ctx_->scheduler()};
  }

  template <class Receiver>
  [[nodiscard]] update_files_op<Budget, Sched, MakeHasher, OnDone, Receiver,
                                Tracer>
  connect(Receiver r) const {
    return {*ctx_, paths_, sched_, opts_, make_, done_, tracer_,
            std::move(r)};
  }

 private:
  basic_io_context<Budget>* ctx_;
  std::span<const std::filesystem::path> paths_;
  Sched sched_;
  many_files_options opts_;
  MakeHasher make_;
  OnDone done_;
  Tracer tracer_;
};

}  // namespace blake3pp::async::detail
