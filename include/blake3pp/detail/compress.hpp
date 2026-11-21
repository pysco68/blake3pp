#pragma once

// The compress primitives the parallel engines share: the part table a
// stack_budget sizes, and one window's compress stage as a sender.
//
// They live below <blake3pp/parallel.hpp> because the file pipeline
// needs them and the parallel API needs the file pipeline.
//
// Internal to the library. Names an execution provider.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <blake3pp/core.hpp>
#include <blake3pp/detail/contract.hpp>
#include <blake3pp/detail/current_cpu.hpp>
#include <blake3pp/detail/ex.hpp>
#include <blake3pp/detail/stack_budget.hpp>
#include <blake3pp/detail/tree_reducer.hpp>
#include <blake3pp/trace.hpp>

namespace blake3pp {

namespace detail {

// One CV slot per part, 32 bytes, so two slots share a cache line.
//
// Unpadded on purpose, and the arithmetic is the argument rather than a
// measurement: a slot is written ONCE, when its part is done, and a part is
// at least min_part_chunks chunks, which is 16 KiB of hashing. Two agents
// finishing adjacent parts at the same moment therefore contend for one
// line once per pair -- a single cache-line transfer against thousands of
// times that in work. Padding to 64 bytes would halve the parts a budget
// holds (1024 to 512 at the 32 KiB default), and the part count is what
// balances the agents' tail.
template <stack_budget Budget>
using part_cvs = std::array<std::array<std::uint32_t, 8>, Budget.parts()>;

// A full window's parts are reduced in groups of this many, by the agent
// that finishes a group's last part, before the fold after the bulk sees
// anything. A 16-chunk part reduced on its own is 16 lane-filling chunk
// compressions followed by four parent generations at 8, 4, 2 and 1 of the
// kernel's 16 lanes; grouping the parts keeps those generations filled down
// to the last log2(degree). Measured, at 8 MiB windows: +13.8% on Emerald
// Rapids, +2.8% on Zen 5, and nothing at 64 MiB windows, where a window's
// parts already outnumber the agents by enough that the tail is noise
// (docs/performance.md). The mechanism was confirmed separately by deferring
// parents in the sequential path, where nothing overlaps the narrow
// generations: 17% on AVX-512 and 25% on AVX2, 91-95% of the kernel's own
// hash_many ceiling.
//
// The reduction has to happen inside the bulk: moved whole into the fold
// behind it, which one agent runs, it is a sixteenth of the window's blocks
// on one thread while the others have nothing left to do.
inline constexpr std::size_t fold_group_parts = 16;
static_assert(sizeof(std::array<std::uint32_t, 8>) == stack_budget::bytes_per_part);

// What one bulk over a window's parts records when tracing: the agents' summed
// compress time and their count, each one atomic add per bulk invocation,
// and through buf one agent_record per invocation when the buffer wants
// them. window is the id the caller gives the records; the sender
// does not know what it is running over.
struct part_trace {
  trace_buffer* buf;
  std::uint64_t window;
  std::uint32_t file;
  std::uint32_t part_chunks;
  std::atomic<std::uint64_t> busy_ns{0};
  std::atomic<std::uint32_t> active{0};

  // One agent_record for this window, or nothing when the buffer's agent
  // storage is full. parts == 0 marks the fold.
  void record_agent(trace_clock::time_point t_begin,
                    std::chrono::nanoseconds busy,
                    std::chrono::nanoseconds min_part,
                    std::chrono::nanoseconds max_part, std::uint32_t parts,
                    std::uint32_t cpu) const noexcept {
    if (agent_record* const r = buf->claim_agent()) {
      *r = {.window = window,
            .t_begin = t_begin,
            .busy = busy,
            .min_part = min_part,
            .max_part = max_part,
            .parts = parts,
            .part_chunks = part_chunks,
            .cpu = cpu,
            .file = file};
    }
  }
};

// The schedule-and-bulk sender that runs body(i) for every i in [0, n).
// The file pipeline starts one per window and lets the driver loop
// carry on.
//
// The bulk shape only provides the agents: each call pulls indices from
// `next` until none are left, so the split follows each agent's actual
// speed rather than the fixed shares the provider's bulk may hand out.
// Every index runs exactly once however the implementation distributes
// the calls.
//
// `body` and `next` are the caller's and must outlive the sender; the
// pipeline keeps them in the window object.
//
// Traced is a template parameter and not a null check inside the body:
// the untraced body is the hot one and carries no branch, and a pipeline
// that connects one sender per window needs the type settled before the
// run starts.
//
// The traced body reads the clock once before its first part and, when
// agent records are wanted, once after every part (the end of one is the
// start of the next). Per bulk invocation, not per part: two atomic adds
// on pt and at most one record claim. An invocation that finds the
// counter exhausted records nothing and is not an active agent.
// Whether the agents should stop claiming parts. An unstoppable token
// -- what every caller but the file pipeline passes -- makes this a
// compile-time false, so the loops below keep their exact shape and the
// hot path pays nothing.
template <class Token>
[[nodiscard]] constexpr bool parts_stopped(const Token& tok) noexcept {
  if constexpr (ex::unstoppable_token<Token>) {
    return false;
  } else {
    return tok.stop_requested();
  }
}

template <stack_budget Budget>
struct window_compress;

template <bool Traced, class Scheduler, stack_budget Budget,
          class Token = ex::never_stop_token>
[[nodiscard]] auto part_bulk_sender(Scheduler& sched,
                                    window_compress<Budget>& body,
                                    Token tok = {}) {
  const std::size_t n = body.n_parts;
  std::atomic<std::size_t>& next = body.next;
  part_trace* const pt = &body.pt;
  if constexpr (Traced) {
    return ex::schedule(sched) |
           ex::bulk(ex::par, n, [n, &body, &next, pt,
                                tok](std::size_t) noexcept {
             if (parts_stopped(tok)) {
               return;
             }
             std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
             if (i >= n) {
               return;
             }
             trace_buffer& buf = *pt->buf;
             const trace_clock::time_point t_begin = buf.now();
             trace_clock::time_point t = t_begin;
             std::uint32_t parts = 0;
             std::chrono::nanoseconds min_part = std::chrono::nanoseconds::max();
             std::chrono::nanoseconds max_part{};
             // The claim loop, instantiated once with a clock read per part
             // for the agent record and once without, so neither runs a
             // per-part branch.
             const auto claim = [&]<bool PerAgent>(
                                    std::bool_constant<PerAgent>) noexcept {
               do {
                 body(i);
                 if constexpr (PerAgent) {
                   const trace_clock::time_point t_end = buf.now();
                   const std::chrono::nanoseconds d = t_end - t;
                   min_part = std::min(min_part, d);
                   max_part = std::max(max_part, d);
                   t = t_end;
                 }
                 ++parts;
                 if (parts_stopped(tok)) {
                   break;
                 }
                 i = next.fetch_add(1, std::memory_order_relaxed);
               } while (i < n);
               if constexpr (!PerAgent) {
                 t = buf.now();
               }
             };
             if (buf.wants_agents()) {
               const std::uint32_t cpu = current_cpu();
               claim(std::true_type{});
               pt->record_agent(t_begin, t - t_begin, min_part, max_part,
                                parts, cpu);
             } else {
               claim(std::false_type{});
             }
             pt->busy_ns.fetch_add(
                 static_cast<std::uint64_t>((t - t_begin).count()),
                 std::memory_order_relaxed);
             pt->active.fetch_add(1, std::memory_order_relaxed);
           });
  } else {
    return ex::schedule(sched) |
           ex::bulk(ex::par, n, [n, &body, &next, tok](std::size_t) noexcept {
             while (!parts_stopped(tok)) {
               const std::size_t i =
                   next.fetch_add(1, std::memory_order_relaxed);
               if (i >= n) {
                 return;
               }
               body(i);
             }
           });
  }
}


// What a window's compress stage hashes: the kernel table, the window's
// bytes from its first tree chunk, that chunk's absolute counter, and the
// mode's key and flags. The key is borrowed only until prepare() or
// prepare_edge() returns; the stage copies it.
struct compress_input {
  const kern::kernel_ops* ops;
  const std::byte* data;
  std::uint64_t chunk_counter;
  std::span<const std::uint32_t, 8> key;
  std::uint32_t flags;
};

// Where a window's compress stage records: the trace buffer, or none,
// and the window and file ids its records carry.
struct compress_records {
  trace_buffer* buf = nullptr;
  std::uint64_t window = 0;
  std::uint32_t file = 0;
};

// One window's compress stage, and everything it touches.
//
// A window's compress stage keeps the part table and the pull counter in its
// own frame because it waits for them there. The pipeline cannot: its
// compress stage is a sender that outlives the call which built it, and
// several are in flight at once. So the state moves into an object the
// window owns, allocated once with the window and reused for every
// window that passes through it.
//
// Also the bulk body: an agent calls operator()(i) for one part, and
// concurrent calls write disjoint slots of cvs.
template <stack_budget Budget>
struct window_compress {
  // The window being compressed, set by prepare() or prepare_edge().
  const kern::kernel_ops* ops = nullptr;
  const std::byte* data = nullptr;
  std::uint64_t chunk_counter = 0;
  std::size_t num_chunks = 0;
  std::size_t part = 0;
  std::size_t n_parts = 0;
  std::array<std::uint32_t, 8> key{};
  std::uint32_t flags = 0;
  // The grouped reduction of a full window (fold_group_parts): each part
  // leaves its `width` chaining values in lanes, at i * width, and the
  // agent whose part completes a group folds that group's slots into
  // cvs[g]. False on an edge window, whose parts each leave one CV.
  bool grouped = false;
  std::size_t group = 0;  // parts per group
  std::size_t width = 0;  // CVs per part: the kernel's simd_degree

  // Scratch, reused by every window that passes through. cvs holds one CV
  // per part on the edge path and one per group on the grouped one, what
  // the fold after the bulk reads; zero-initialised here rather than by
  // whoever owns the window, because a stopped run's fold reads the slots
  // no agent reached, and a window_compress declared on its own has no
  // container to do it for it. lanes holds n_parts *
  // width CVs, grown on the first window that needs the size and kept,
  // 512 KiB at most for the default budget on a 16-lane kernel; the rest
  // is fixed-size.
  part_cvs<Budget> cvs{};
  std::vector<std::array<std::uint32_t, 8>> lanes;
  std::array<std::uint32_t, 8> cv{};  // where the fold leaves the window's CV

  // Reset for every window: the agents pull their parts from next, done
  // counts each group's finished parts, and pt is what a traced run
  // records.
  std::atomic<std::size_t> next{0};
  std::array<std::atomic<std::uint32_t>,
             std::max<std::size_t>(1, Budget.parts() / fold_group_parts)>
      done;
  part_trace pt{nullptr, 0, 0, 0};

  window_compress() = default;
  window_compress(const window_compress&) = delete;
  window_compress& operator=(const window_compress&) = delete;

  // Takes a full, counter-aligned window of `chunks` chunks. False means it
  // is too small to fan out and belongs on the sequential path.
  //
  // Not noexcept: the lane table grows here, on the first window of a run
  // that needs the size, so this is where a run out of memory surfaces.
  // Admission calls it before the window is counted in flight.
  //
  // @pre chunks is a power of two. The parts have to divide the window
  //      exactly: a remainder would be chunks this never compresses, and
  //      the grouped fold below needs a power-of-two group. Every caller
  //      gets it from rounded_window_bytes(), which bit_floors.
  // @throws std::logic_error if it is not a power of two: the parts would
  //         then leave chunks % p chunks out of the digest.
  [[nodiscard]] bool prepare(const compress_input& in, std::size_t chunks,
                             const compress_records& rec = {}) {
    require(chunks > 0 && std::has_single_bit(chunks),
            "window_compress::prepare(): a window that is not a power-of-two "
            "number of chunks");
    const std::size_t p = part_chunks<Budget>(chunks);
    if (p >= chunks) {
      return false;
    }
    set_window(in, p, chunks / p, rec);
    grouped = true;
    group = std::min(fold_group_parts, n_parts);
    width = simd_degree(in.ops);
    if (lanes.size() < n_parts * width) {
      lanes.resize(n_parts * width);
    }
    for (auto& count : done) {
      count.store(0, std::memory_order_relaxed);
    }
    return true;
  }

  // An edge window: the caller says how big a part is and how many of
  // them belong to the tree, because the rest of the window is the
  // hasher's own. in.chunk_counter is the absolute chunk of part 0.
  // @throws std::logic_error if parts exceeds what the budget's table holds.
  void prepare_edge(const compress_input& in, std::size_t part_chunks,
                    std::size_t parts, const compress_records& rec = {}) {
    // Checked in every build: the table is a fixed Budget.parts() entries
    // inside this object, and a part past the end writes through the
    // members that follow it. The two callers derive `parts` from the
    // window's own geometry, so a violation is arithmetic that disagrees
    // with the budget rather than a caller's mistake.
    require(parts <= Budget.parts(),
            "window_compress::prepare_edge(): more parts than the stack "
            "budget's table holds");
    set_window(in, part_chunks, parts, rec);
    grouped = false;
  }

  // How many CVs the fold after the bulk reduces.
  [[nodiscard]] std::size_t fold_inputs() const noexcept {
    return grouped ? n_parts / group : n_parts;
  }

  void operator()(std::size_t i) noexcept {
    const std::byte* d = data + i * part * chunk_size;
    const std::uint64_t counter = chunk_counter + i * part;
    if (!grouped) {
      compress_subtree_cv(ops, d, part, counter, key, flags, cvs[i]);
      return;
    }
    // A part is at least min_part_chunks chunks, never fewer than the
    // kernel's lanes, so every part leaves exactly `width` CVs and the
    // group's slots are contiguous.
    [[maybe_unused]] const std::size_t n = compress_subtree_cvs(
        ops, d, part, counter, key, flags,
        std::span{lanes}.subspan(i * width, width));
    assert(n == width);
    // The count's release pairs with the completing agent's acquire, so
    // the group's slots are visible to whoever folds them. The fold is
    // charged to that agent's part in the trace.
    const std::size_t g = i / group;
    if (done[g].fetch_add(1, std::memory_order_acq_rel) + 1 == group) {
      fold_sibling_cvs(ops, std::span{lanes}.subspan(g * group * width, group * width),
                       key, flags, cvs[g]);
    }
  }

 private:
  void set_window(const compress_input& in, std::size_t part_chunks,
                  std::size_t parts, const compress_records& rec) noexcept {
    ops = in.ops;
    data = in.data;
    chunk_counter = in.chunk_counter;
    num_chunks = parts * part_chunks;
    part = part_chunks;
    n_parts = parts;
    std::ranges::copy(in.key, key.begin());
    flags = in.flags;
    next.store(0, std::memory_order_relaxed);
    pt.buf = rec.buf;
    pt.window = rec.window;
    pt.file = rec.file;
    pt.part_chunks = static_cast<std::uint32_t>(part_chunks);
    pt.busy_ns.store(0, std::memory_order_relaxed);
    pt.active.store(0, std::memory_order_relaxed);
  }
};

// One window's compress stage as a sender: the provider's bulk over the
// parts, then the fold that turns their CVs into the window's own. Value:
// the window CV.
//
// Where this runs, which is why it is a sender:
//
// The file pipeline starts this sender from inside the read's
// completion, which is on its driver thread, inside poll(). Starting it
// starts `schedule(sched)`, and that only enqueues onto sched -- every
// part of the bulk, and the fold behind it, then run on an agent of
// sched. The driver's share of a window's compute is that enqueue and
// nothing else, which is what lets one thread drive the reads for a
// whole file while sitting parked over 99% of the time.
//
// A provider whose bulk ran its function on the thread that started the
// sender would move the entire compression onto the driver instead, and
// the driver's busy share in trace_buffer::driver() is where that would
// show. Measured on both providers a preset can select: stdexec and
// beman.execution both leave the driver at or below 1%.
//
// The fold runs on whichever agent finished the bulk, so the driver
// thread never touches it either. The window chain around this sender
// does not know what is inside it, which makes this the one place a
// different compress stage would go.
// The fold's own agent record: claimed when the fold ends, with
// parts == 0 to tell it from a bulk invocation, on the agent that ran it.
// Nothing happens with a null trace or without agent storage.
class fold_timer {
 public:
  explicit fold_timer(part_trace* pt) noexcept
      : pt_(pt != nullptr && pt->buf != nullptr && pt->buf->wants_agents()
                ? pt
                : nullptr) {
    if (pt_ != nullptr) {
      t_begin_ = pt_->buf->now();
      cpu_ = current_cpu();
    }
  }
  fold_timer(const fold_timer&) = delete;
  fold_timer& operator=(const fold_timer&) = delete;
  ~fold_timer() {
    if (pt_ != nullptr) {
      pt_->record_agent(t_begin_, pt_->buf->now() - t_begin_, {}, {},
                        /*parts=*/0, cpu_);
    }
  }

 private:
  part_trace* pt_;
  trace_clock::time_point t_begin_{};
  std::uint32_t cpu_ = 0;
};

template <bool Traced, stack_budget Budget, class Scheduler,
          class Token = ex::never_stop_token>
[[nodiscard]] auto compress_on(Scheduler& sched, window_compress<Budget>& w,
                               Token tok = {}) {
  // The fold is not noexcept: fold_sibling_cvs() checks a contract whose
  // violation would be a wrong digest, and a throw here completes the
  // chain with set_error(exception_ptr), which the scope latches and run()
  // rethrows. The per-part bulk function above is the one that cannot.
  return part_bulk_sender<Traced>(sched, w, tok) |
         ex::then([&w]() {
           // The fold runs even when the agents stopped early: the part
           // table is zeroed with the window it lives in, so this reads
           // nothing uninitialised, and what it produces is dropped by
           // the stop check behind this stage rather than branched
           // around here, on the path every window takes.
           //
           // Every group pairs with a sibling all the way up: the window
           // is a power-of-two number of chunks and part and group are
           // powers of two, so the group count is one too.
           const fold_timer timer(Traced ? &w.pt : nullptr);
           const std::size_t n = w.fold_inputs();
           assert(std::has_single_bit(n));
           if (n == 1) {
             w.cv = w.cvs[0];
           } else {
             fold_sibling_cvs(w.ops, std::span{w.cvs}.first(n), w.key,
                              w.flags, w.cv);
           }
           return w.cv;
         });
}

// An edge window's compress stage: the same bulk over a run of parts the
// caller chose, and then, instead of one fold to one CV, the canonical
// decomposition of that run into reducer nodes.
//
// An edge window is one whose bytes cannot all become a subtree -- the
// last window carries the message's final chunk, the first may start
// part-way through a part -- so only the middle of it goes to the pool,
// and what comes back is a handful of nodes rather than a single
// chaining value. Value: how many nodes were written to `out`.
//
// The fold runs on the agent that finished the bulk, like the full
// window's; `out` is the caller's and must outlive the sender.
template <bool Traced, stack_budget Budget, class Scheduler,
          class Token = ex::never_stop_token>
[[nodiscard]] auto compress_edge_on(Scheduler& sched,
                                    window_compress<Budget>& w,
                                    std::span<tree_reducer::node> out,
                                    Token tok = {}) {
  return part_bulk_sender<Traced>(sched, w, tok) |
         ex::then([&w, out]() {
           const fold_timer timer(Traced ? &w.pt : nullptr);
           return fold_aligned_runs(
               w.ops, w.key, w.flags,
               cv_run{std::span(w.cvs).first(w.n_parts), 0, w.n_parts,
                      w.chunk_counter, w.part},
               out);
         });
}

}  // namespace detail

}  // namespace blake3pp
