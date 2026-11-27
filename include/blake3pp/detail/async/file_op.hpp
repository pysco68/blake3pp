#pragma once

// The one-file operation behind async_update_file() and async_hash_file(),
// and the sender both return.
//
// Internal to the library.

#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>

#include <blake3pp/async_context.hpp>
#include <blake3pp/core.hpp>
#include <blake3pp/detail/drivers/io_driver.hpp>
#include <blake3pp/detail/exec/ex.hpp>
#include <blake3pp/detail/exec/ex_compat.hpp>
#include <blake3pp/detail/pipeline/file_pipeline.hpp>
#include <blake3pp/io.hpp>
#include <blake3pp/trace.hpp>

namespace blake3pp::async::detail {
using blake3pp::detail::io_driver;

// What the receiver's stop does: request this operation's own source,
// which the scope is already watching -- its callback is what wakes the
// driver, so nothing here has to.
struct forward_stop {
  blake3pp::ex::inplace_stop_source* source;
  void operator()() const noexcept { source->request_stop(); }
};

// One file, streamed into a hasher the caller owns, as an operation
// state.
//
// The shape is the blocking pipeline's, split where a sender needs it:
// start() opens the file and joins the context's round-robin, the
// context offers it a round at a time, and the round that finishes it
// reports on the receiver instead of returning.
//
// Nothing happens inside start() but joining the context: start() may
// run on any thread, and the driver belongs to the running one. The
// open, the plan and the first reads are the first round's, and a
// failure there is latched and reported from the round after, which is
// the same rule every stage inside the pipeline already obeys.
// The cell store is a template parameter, not a member alias, for the
// reason RULE 6 in detail/exec/ex_compat.hpp gives: it carries provider
// sender types, which have internal linkage, so naming it here keeps
// this operation state internal to its translation unit too. Without
// it, two units connecting the same sender with the same
// externally-linked receiver would agree on this class's name and
// disagree on its layout.
template <stack_budget Budget, class Sched, class Receiver, class Value,
          class Cells, tracer Tracer>
class update_file_op final : public pipeline_node {
 public:
  using operation_state_concept = blake3pp::detail::ex_compat::operation_state_tag;
  using scope_type =
      blake3pp::detail::window_scope<Tracer, Budget, io_driver, Sched>;
  using cells_type = Cells;

  // Over a hasher the caller owns: it must outlive the operation, and
  // nothing else may touch it while this runs.
  update_file_op(basic_io_context<Budget>& ctx, hasher& h,
                 std::filesystem::path path, Sched sched,
                 const file_options& opts, Tracer tracer,
                 std::uint32_t file_index, Receiver r)
      : ctx_(&ctx),
        h_(&h),
        path_(std::move(path)),
        sched_(std::move(sched)),
        direct_io_(opts.io == io_mode::direct),
        tracer_(tracer),
        file_index_(file_index),
        rcvr_(std::move(r)) {}

  // Over a hasher of its own, built from the call's options and
  // finalized into the value this completes with.
  update_file_op(basic_io_context<Budget>& ctx, std::filesystem::path path,
                 Sched sched, const hash_options& opts, Tracer tracer,
                 std::uint32_t file_index, Receiver r)
      : ctx_(&ctx),
        own_h_(blake3pp::detail::make_hasher(
            opts.mode, blake3pp::detail::resolve(opts.a))),
        h_(&*own_h_),
        path_(std::move(path)),
        sched_(std::move(sched)),
        direct_io_(opts.io == io_mode::direct),
        tracer_(tracer),
        file_index_(file_index),
        rcvr_(std::move(r)) {}

  update_file_op(const update_file_op&) = delete;
  update_file_op& operator=(const update_file_op&) = delete;

  void start() noexcept {
    // The receiver's stop, bridged onto the source the scope watches.
    // Installed before anything is opened, so a token already stopped
    // takes the same path as one stopped mid-file.
    watch_receiver_stop();
    ctx_->link(this);
  }

  void round() noexcept override {
    if (phase_ == phase::unopened) {
      open();
    }
    if (phase_ != phase::running) {
      return;
    }
    try {
      scope_->admit_round(*cells_);
    } catch (...) {
      // The round threw, so the cells cannot be destroyed yet: a
      // window on the pool may be about to publish into one. Wait those
      // out first, which also returns the windows this run held, then
      // report from the next round.
      scope_->abandon();
      eptr_ = std::current_exception();
      phase_ = phase::failed;
    }
  }

 private:
  // Where the operation is. The first round opens it, which ends in
  // running, failed (eptr_ holds why) or settled: begin() found nothing
  // to drive, an empty file or a token already stopped. A running
  // operation fails if a round throws, and is otherwise finished when its
  // scope says so. file_, scope_ and cells_ are engaged in that order by
  // open(), and only as far as it got.
  enum class phase : std::uint8_t { unopened, running, failed, settled };

  // The first round's work, on the running thread.
  void open() noexcept {
    try {
      // The size decides the open mode and the window count, so it is
      // read before the open; a size the filesystem cannot give leaves
      // the plan to the context's geometry and the open reports why.
      std::error_code size_ec;
      const std::uintmax_t size = std::filesystem::file_size(path_, size_ec);
      const io_context_options& cfg = ctx_->options();
      plan_ = blake3pp::detail::plan_pipeline(
          h_->count(), cfg.window_bytes, cfg.queue_depth,
          cfg.io == io_mode::direct && direct_io_,
          size_ec ? 0 : static_cast<std::uint64_t>(size));
      file_.emplace(ctx_->driver(), path_, plan_.direct_io);
      scope_.emplace(*h_, ctx_->host(), *file_, sched_, plan_,
                     blake3pp::detail::pipeline_options{
                         .file_index = file_index_,
                         .stop_token = stop_.get_token()},
                     tracer_);
      cells_.emplace(scope_->count());
      phase_ = scope_->begin(watch_) ? phase::running : phase::settled;
    } catch (...) {
      eptr_ = std::current_exception();
      phase_ = phase::failed;
    }
  }

 public:
  [[nodiscard]] bool finished() const noexcept override {
    return phase_ != phase::running || scope_->status().done;
  }

  [[nodiscard]] unsigned outstanding() const noexcept override {
    return phase_ == phase::running ? scope_->status().outstanding : 0;
  }

  void request_stop() noexcept override { stop_.request_stop(); }

  void report() noexcept override {
    // The receiver's stop is done with before anything is reported: the
    // callback's destructor waits out one already running.
    rcvr_watch_.reset();
    switch (phase_) {
      case phase::failed:
        watch_.reset();
        blake3pp::ex::set_error(std::move(rcvr_), std::move(eptr_));
        return;
      case phase::unopened:
      case phase::settled:
        // Nothing to drive: an empty file, or a token that was already
        // stopped.
        watch_.reset();
        if (scope_ && scope_->stopped()) {
          blake3pp::ex::set_stopped(std::move(rcvr_));
        } else {
          complete_value();
        }
        return;
      case phase::running:
        break;
    }
    // end() drains the reducer into the hasher, so the contract checks on
    // that path (contract.hpp) throw from here rather than from a stage;
    // the blocking entry points let that propagate out of run(), and this
    // one has the sender's own error channel for it.
    typename scope_type::outcome done = scope_type::outcome::value;
    try {
      done = scope_->end(watch_);
    } catch (...) {
      blake3pp::ex::set_error(std::move(rcvr_), std::current_exception());
      return;
    }
    switch (done) {
      case scope_type::outcome::exception:
        blake3pp::ex::set_error(std::move(rcvr_), scope_->exception());
        return;
      case scope_type::outcome::error:
        blake3pp::ex::set_error(std::move(rcvr_), scope_->error());
        return;
      case scope_type::outcome::stopped:
        blake3pp::ex::set_stopped(std::move(rcvr_));
        return;
      case scope_type::outcome::value:
        complete_value();
        return;
    }
  }

 private:
  using receiver_token =
      blake3pp::ex::stop_token_of_t<blake3pp::ex::env_of_t<Receiver>>;
  using receiver_watch =
      blake3pp::ex::stop_callback_for_t<receiver_token, forward_stop>;

  void watch_receiver_stop() noexcept {
    auto token = blake3pp::ex::get_stop_token(blake3pp::ex::get_env(rcvr_));
    if constexpr (blake3pp::ex::unstoppable_token<receiver_token>) {
      (void)token;
    } else {
      rcvr_watch_.emplace(std::move(token), forward_stop{&stop_});
    }
  }

  void complete_value() noexcept {
    if constexpr (std::is_void_v<Value>) {
      blake3pp::ex::set_value(std::move(rcvr_));
    } else {
      // The hasher is the operation's until it completes, so finalizing
      // it here is safe and is what async_hash_file is for.
      blake3pp::ex::set_value(std::move(rcvr_), h_->finalize());
    }
  }

  basic_io_context<Budget>* ctx_;
  phase phase_ = phase::unopened;
  // Declared before h_, which points into it when this operation owns
  // its hasher.
  std::optional<hasher> own_h_;
  hasher* h_;
  std::filesystem::path path_;
  Sched sched_;
  bool direct_io_;
  Tracer tracer_;
  std::uint32_t file_index_;
  Receiver rcvr_;
  blake3pp::ex::inplace_stop_source stop_;
  blake3pp::detail::pipeline_plan plan_{};
  std::optional<io_driver::file> file_;
  std::optional<scope_type> scope_;
  std::optional<cells_type> cells_;
  typename scope_type::stop_watch watch_;
  std::optional<receiver_watch> rcvr_watch_;
  std::exception_ptr eptr_;
};

// set_value_t() for the update form and set_value_t(digest) for the hash
// form. A conditional_t cannot do it: the branch not taken would still
// have to name set_value_t(void), which is not a type.
template <class Value>
struct value_signature {
  using type = blake3pp::ex::set_value_t(Value);
};
template <>
struct value_signature<void> {
  using type = blake3pp::ex::set_value_t();
};

// What a sender of this shape says about itself: every completion
// arrives on the context's thread, which is what the scheduler below
// names. An adaptor that wants to stay on that thread can read it
// instead of guessing.
struct sender_env {
  using scheduler_type =
      blake3pp::detail::driver_scheduler<blake3pp::detail::io_driver>;
  scheduler_type sched;

  template <class Tag>
  [[nodiscard]] scheduler_type query(
      blake3pp::ex::get_completion_scheduler_t<Tag>) const noexcept {
    return sched;
  }
};

// The sender for both entry points: the value is a digest or nothing,
// and everything else about them is the same.
template <stack_budget Budget, class Sched, class Value, class Options,
          tracer Tracer = null_tracer>
class update_file_sender {
 public:
  using sender_concept = blake3pp::detail::ex_compat::sender_tag;
  BLAKE3PP_EX_COMPLETION_SIGNATURES(
      typename value_signature<Value>::type,
      blake3pp::ex::set_error_t(std::error_code),
      blake3pp::ex::set_error_t(std::exception_ptr),
      blake3pp::ex::set_stopped_t());

  // file_index is what this file's window records name as their file:
  // the batch operation's slot index, zero for a file on its own.
  update_file_sender(basic_io_context<Budget>& ctx, hasher* h,
                     std::filesystem::path path, Sched sched, Options opts,
                     Tracer tracer = Tracer{}, std::uint32_t file_index = 0)
      : ctx_(&ctx),
        h_(h),
        path_(std::move(path)),
        sched_(std::move(sched)),
        opts_(opts),
        tracer_(tracer),
        file_index_(file_index) {}

  [[nodiscard]] sender_env get_env() const noexcept {
    return {ctx_->scheduler()};
  }

  // The scope and its cell store, named here so connect() can spell the
  // operation state's type. The tracer is part of that type, which is
  // why it is an argument of the sender rather than a field of the
  // options.
  using scope_type =
      blake3pp::detail::window_scope<Tracer, Budget, io_driver, Sched>;
  using cells_type = blake3pp::detail::pipeline_cells_for<scope_type>;

  template <class Receiver>
  [[nodiscard]] update_file_op<Budget, Sched, Receiver, Value, cells_type,
                               Tracer>
  connect(Receiver r) const {
    if constexpr (std::is_void_v<Value>) {
      return {*ctx_, *h_, path_, sched_, opts_, tracer_, file_index_,
              std::move(r)};
    } else {
      return {*ctx_, path_, sched_, opts_, tracer_, file_index_,
              std::move(r)};
    }
  }

 private:
  basic_io_context<Budget>* ctx_;
  hasher* h_;
  std::filesystem::path path_;
  Sched sched_;
  Options opts_;
  Tracer tracer_;
  std::uint32_t file_index_;
};

}  // namespace blake3pp::async::detail
