// End-to-end file hashing throughput, the library's headline number.
// First measures the RAW device read speed through the identical
// windowed pipeline (same backend, window, queue depth; data delivered
// and discarded, no hashing), then hashes for real, sequential and
// parallel. The utilization column relates the two, the hashed rate as a
// share of the raw one: near 100% the hash kept up with the drive at this
// geometry, which does not say the drive could not go faster at another.
//
//   blake3pp_bench_file <FILE> [--reps N] [--window MiB] [--qd N]
//                       [--no-direct] [--no-async] [--threads N]
//                       [--seq-only] [--cooldown S]
//                       [--trace PATH [--trace-agents]]
//   blake3pp_bench_file <FILE> --io-sweep   # window x qd pacing matrix
//   blake3pp_bench_file --null-source <GiB> # read pipeline, no device
//   blake3pp_bench_file --null-sink <GiB>   # write pipeline, no device
//                       [--null-rate GiB/s [--null-knee QD]]  # modelled device
//   blake3pp_bench_file --make <MiB>   # create a test file and use it
//
// Note: with direct I/O the page cache is bypassed, so repetitions measure
// the device (or the host-side cache of a virtualized disk), not RAM.
//
// --trace PATH records where each window's time goes through the
// library's trace_buffer: waiting for the read, hashing, absorbing the
// chaining values, handing the buffer back. It prints a per-row summary
// from the last rep and writes that rep as Chrome trace JSON to PATH
// (open in chrome://tracing or Perfetto; with both rows, PATH gets a
// .seq/.parallel suffix). --trace-agents adds one record per pool agent
// per window: the parts it took, its busy time, the CPU it ran on. The
// summary turns those into a per-CPU effective rate, where slow cores,
// preemption and cache-cold parts show up. bench/README.md has the
// details and the pairing with perf record.
//
// --io-sweep exists because the right window/qd is a property of the
// DEVICE (bandwidth x latency), not the CPU: the 8 MiB x qd4 defaults,
// tuned on low-latency NVMe, measure 25% slow on a GCP pd-class volume,
// where 32x16 recovers it. The sweep settles it per machine.

#include <algorithm>
#include <array>
#include <new>
#include <numeric>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <unistd.h>  // sync(): flushes dirty pages before a cache drop;
                     // sysconf(_SC_CLK_TCK) for the io-wq CPU time
#endif

#include <CLI/CLI.hpp>
#include <blake3pp/io.hpp>
#include <blake3pp/parallel_io.hpp>
#include <blake3pp/trace.hpp>
#if defined(BLAKE3PP_HAS_SIZED_SCHEDULER)
#include <blake3pp/parallel_backend.hpp>
#endif

#include <blake3pp/detail/drivers/memory_driver.hpp>
#include <blake3pp/detail/pipeline/file_pipeline.hpp>
#include <blake3pp/detail/pipeline/write_pipeline.hpp>


#include "host_counters.hpp"
#include "null_driver.hpp"
#include "tool_common.hpp"
#include "trace_json.hpp"

namespace {


using b3tool::println;

// Writes a deterministic file of `mib` MiB and returns its path.
std::string make_test_file(std::size_t mib) {
  const std::string path = "blake3pp_bench_file.dat";
  std::ofstream out(path, std::ios::binary);
  std::vector<char> block(1024 * 1024);
  for (std::size_t k = 0; k < block.size(); ++k) {
    block[k] = static_cast<char>(k % 251);
  }
  for (std::size_t m = 0; m < mib; ++m) {
    out.write(block.data(), static_cast<std::streamsize>(block.size()));
  }
  return path;
}

using b3bench::best_cold_seconds;
using b3bench::drop_caches;
using b3bench::iowq_cpu_seconds;
using b3bench::iowq_cpu_ticks;
using b3bench::kernel_counters;
using b3bench::kernel_delta;
using b3bench::kernel_deltas;
using b3bench::null_driver;
using b3bench::read_kernel_counters;

// Spans as the summary prints them: a double count of nanoseconds keeps
// a sum of thousands of them exact enough, and a ratio of two is a
// plain number.
using fractional_ns = std::chrono::duration<double, std::nano>;

[[nodiscard]] double seconds_of(fractional_ns t) {
  return std::chrono::duration<double>(t).count();
}
[[nodiscard]] double ms_of(fractional_ns t) {
  return std::chrono::duration<double, std::milli>(t).count();
}
[[nodiscard]] double us_of(fractional_ns t) {
  return std::chrono::duration<double, std::micro>(t).count();
}

// The share of the wall clock during which at least one agent was
// busy, from merged intervals, since agents overlap.
[[nodiscard]] double idle_covered(std::span<const blake3pp::agent_record> agents,
                                  fractional_ns wall) {
  if (agents.empty() || wall <= fractional_ns::zero()) {
    return 0.0;
  }
  using instant = blake3pp::trace_clock::time_point;
  std::vector<std::pair<instant, instant>> iv;
  iv.reserve(agents.size());
  for (const auto& a : agents) {
    iv.emplace_back(a.t_begin, a.t_begin + a.busy);
  }
  std::sort(iv.begin(), iv.end());
  std::chrono::nanoseconds covered{};
  instant cur_begin = iv.front().first;
  instant cur_end = iv.front().second;
  for (const auto& [b, e] : iv) {
    if (b > cur_end) {
      covered += cur_end - cur_begin;
      cur_begin = b;
      cur_end = e;
    } else if (e > cur_end) {
      cur_end = e;
    }
  }
  covered += cur_end - cur_begin;
  return fractional_ns(covered) / wall;
}

// The per-row summary of one traced rep: where the wall time went, how
// busy the pool was, and with agent records what each CPU delivered.
// rep_gib_s is the traced rep's own rate: the trace and the counters
// describe the rep they were read around.
void print_trace_summary(const blake3pp::trace_buffer& trace,
                         unsigned threads, double iowq_cpu_s,
                         double rep_gib_s = 0.0,
                         const kernel_deltas* kernel = nullptr) {
  const auto windows = trace.windows();
  if (windows.empty()) {
    println(stdout, "  trace: no window records");
    return;
  }
  // The span the windows cover, earliest submit to latest release: they
  // finish out of order, so the first and last records need not bound it.
  blake3pp::trace_clock::time_point first = windows.front().t_wait_begin;
  blake3pp::trace_clock::time_point last = windows.front().t_released;
  for (const auto& w : windows) {
    first = std::min(first, w.t_wait_begin);
    last = std::max(last, w.t_released);
  }
  const fractional_ns wall = last - first;
  fractional_ns wait{};
  fractional_ns hash{};
  fractional_ns absorb{};
  fractional_ns release{};
  fractional_ns busy{};
  double active = 0;
  std::size_t fanned = 0;
  for (const auto& w : windows) {
    wait += w.t_ready - w.t_wait_begin;
    hash += w.t_joined - w.t_ready;
    absorb += w.t_absorbed - w.t_joined;
    release += w.t_released - w.t_absorbed;
    busy += w.agent_busy;
    if (w.flags & blake3pp::window_record::flag_parallel) {
      ++fanned;
      active += w.agents_active;
    }
  }
  const auto pct = [&](fractional_ns t) { return 100.0 * (t / wall); };
  println(stdout,
          "  trace (last rep): {} windows ({} fanned out, {} dropped), wall "
          "{:.3f} s",
          windows.size(), fanned, trace.dropped_windows(), seconds_of(wall));
  // With several windows in flight these no longer sum to the wall
  // clock: they are per-window shares of a pipeline, not a timeline.
  println(stdout,
          "    per window: wait {:5.1f}%  hash {:5.1f}%  absorb {:5.1f}%  "
          "release {:5.1f}%",
          pct(wait), pct(hash), pct(absorb), pct(release));

  // The agent slices split by kind, as a line of text: a fold is three
  // microseconds beside a compress of three hundred and seventy, so at
  // any zoom where the compress slices are legible the folds are
  // sub-pixel and the viewer does not draw them. The trace carries one
  // fold record per window; their share is printed here.
  if (const auto agents = trace.agents(); !agents.empty()) {
    fractional_ns compress{};
    fractional_ns fold{};
    std::size_t compress_n = 0;
    std::size_t fold_n = 0;
    for (const auto& a : agents) {
      if (a.parts == 0) {
        fold += a.busy;
        ++fold_n;
      } else {
        compress += a.busy;
        ++compress_n;
      }
    }
    const fractional_ns agent = compress + fold;
    const auto share = [&](fractional_ns t) {
      return agent > fractional_ns::zero() ? 100.0 * (t / agent) : 0.0;
    };
    println(stdout,
            "    agent slices: compress {} ({:.1f} ms, {:4.1f}%)  fold {} "
            "({:.1f} ms, {:4.1f}%)",
            compress_n, ms_of(compress), share(compress), fold_n,
            ms_of(fold), share(fold));
    // And what those slices look like in the viewer, said as a number
    // so nobody has to infer it from how empty the lanes are: the pool
    // is busy for a fraction of the run whenever the device cannot feed
    // it, which is most runs. A low occupancy here is the reader
    // starving the pool, not the trace losing records.
    if (threads > 0 && wall > fractional_ns::zero()) {
      println(stdout,
              "    pool occupancy: {:4.1f}% of {} threads x wall; no agent "
              "busy at all for {:4.1f}% of it",
              100.0 * (agent / (wall * threads)), threads,
              100.0 * (1.0 - idle_covered(agents, wall)));
    }
  }

  // What the driver thread itself did, which is the number the compress
  // stage is judged against: a driver parked most of the time has room
  // for more work, one that is busy is the ceiling.
  const auto& d = trace.driver();
  if (d.iterations > 0) {
    const fractional_ns driver = d.busy + d.parked;
    if (const std::string_view rung = blake3pp::read_backend(d);
        !rung.empty()) {
      println(stdout, "    read backend: {}", rung);
    }
    println(stdout,
            "    driver busy {:5.1f}% of its own {:.3f} s, {} iterations, {} "
            "polls ({} blocking, {} woken), {} completions, {} admission "
            "stalls, reducer held at most {}, at most {} reads and {} "
            "windows in flight",
            100.0 * (fractional_ns(d.busy) / driver), seconds_of(driver),
            d.iterations, d.polls, d.blocking_polls, d.wakes, d.queue_runs,
            d.admission_stalls, d.max_pending, d.max_reads_in_flight,
            d.max_windows_in_flight);
    if (d.transfers_landed > 0) {
      println(stdout,
              "    queue depth: settled at {} (peak {}); device {:.3f} ms per "
              "window over {} transfers, starved {:.3f} s",
              d.queue_depth_final, d.queue_depth_peak,
              ms_of(d.device_wait) / static_cast<double>(d.transfers_landed),
              d.transfers_landed, seconds_of(d.starved));
    }
  }

  // Per-window latencies, as medians: with windows overlapping, an
  // average over stages says less than where the middle window sat.
  {
    std::vector<std::chrono::nanoseconds> to_read;
    std::vector<std::chrono::nanoseconds> to_cv;
    std::vector<std::chrono::nanoseconds> to_reduced;
    to_read.reserve(windows.size());
    to_cv.reserve(windows.size());
    to_reduced.reserve(windows.size());
    for (const auto& w : windows) {
      to_read.push_back(w.t_ready - w.t_wait_begin);
      to_cv.push_back(w.t_joined - w.t_ready);
      to_reduced.push_back(w.t_absorbed - w.t_joined);
    }
    const auto median = [](std::vector<std::chrono::nanoseconds>& v) {
      std::ranges::nth_element(v, v.begin() + std::ssize(v) / 2);
      return us_of(v[v.size() / 2]);
    };
    println(stdout,
            "    median per window: submit->read {:8.1f} us  read->cv {:8.1f} "
            "us  cv->reduced {:8.1f} us",
            median(to_read), median(to_cv), median(to_reduced));
  }
  if (fanned > 0) {
    println(stdout,
            "    pool busy {:5.1f}% of {} threads, {:.1f} agents active per "
            "fanned window",
            100.0 * (busy / (wall * static_cast<double>(threads))), threads,
            active / static_cast<double>(fanned));
  }
  std::string machine;
  if (kernel != nullptr && kernel->valid) {
    machine = "; machine (/proc/stat):";
    for (std::size_t i = 0; i < kernel->cores.size(); ++i) {
      machine += std::format(" {} {:.2f}", kernel_counters::names[i],
                             kernel->cores[i]);
    }
    machine += " cores";
  }
  println(stdout, "    io-wq cpu = {:.2f} cores (worker threads' cpu / wall){}",
          iowq_cpu_s / seconds_of(wall), machine);

  const auto agents = trace.agents();
  if (agents.empty() && trace.dropped_agents() == 0) {
    return;
  }
  // Per CPU: everything its agents compressed over the time they spent.
  struct cpu_sum {
    std::uint64_t records = 0;
    std::uint64_t parts = 0;
    std::uint64_t bytes = 0;
    std::chrono::nanoseconds busy{};
  };
  std::map<std::uint32_t, cpu_sum> per_cpu;
  double worst_spread = 0.0;
  for (const auto& a : agents) {
    auto& c = per_cpu[a.cpu];
    ++c.records;
    c.parts += a.parts;
    c.bytes += static_cast<std::uint64_t>(a.parts) * a.part_chunks *
               blake3pp::chunk_size;
    c.busy += a.busy;
    if (a.min_part > std::chrono::nanoseconds::zero()) {
      worst_spread = std::max(
          worst_spread, fractional_ns(a.max_part) / fractional_ns(a.min_part));
    }
  }
  std::vector<double> rates;
  println(stdout, "    {} agent records ({} dropped) on {} cpus:",
          agents.size(), trace.dropped_agents(), per_cpu.size());
  const bool irqs = kernel != nullptr && kernel->valid && !kernel->irqs.empty();
  println(stdout, "      {:>5} {:>8} {:>8} {:>10} {:>14}{}", "cpu", "records",
          "parts", "busy ms", "effective", irqs ? "      irqs" : "");
  for (const auto& [cpu, c] : per_cpu) {
    const double secs = seconds_of(c.busy);
    rates.push_back(b3tool::gib_per_s(c.bytes, secs));
    std::string irq_col;
    if (irqs) {
      irq_col = cpu < kernel->irqs.size()
                    ? std::format("  {:>8}", kernel->irqs[cpu])
                    : std::string{"         -"};
    }
    println(stdout, "      {:>5} {:>8} {:>8} {:>10.1f} {}{}",
            cpu == ~std::uint32_t{0} ? std::string{"?"} : std::to_string(cpu),
            c.records, c.parts, ms_of(c.busy), b3tool::rate(c.bytes, secs),
            irq_col);
  }
  if (!rates.empty()) {
    std::ranges::sort(rates);
    println(stdout,
            "      per-cpu GiB/s: min {:.2f}, median {:.2f}, max {:.2f}; "
            "worst max/min part on one agent: {:.1f}x",
            rates.front(), rates[rates.size() / 2], rates.back(),
            worst_spread);
    // What the cpus managed while compressing, added up, against what
    // the same rep delivered: the gap is everything that is not
    // compression -- reading, waiting, and the parts of the file no cpu
    // was working on at that moment.
    const double sum = std::accumulate(rates.begin(), rates.end(), 0.0);
    if (rep_gib_s > 0.0 && sum > 0.0) {
      println(stdout,
              "      sum of per-cpu rates {:.2f} GiB/s; that rep delivered "
              "{:.2f} GiB/s, {:.1f}% of it",
              sum, rep_gib_s, 100.0 * rep_gib_s / sum);
    }
  }
}

// PATH with the row's label before the extension when both rows run.
std::string trace_file_name(const std::string& path, const char* label,
                            bool both_rows) {
  if (!both_rows) {
    return path;
  }
  const std::filesystem::path p(path);
  return (p.parent_path() /
          (p.stem().string() + "." + label + p.extension().string()))
      .string();
}

// The pipeline with nothing behind it: the reader hands back buffers that
// were filled once and never touched again, so what is left in the
// measurement is the engine, the window fan-out and the fold. This is the
// hash-bound ceiling the device rows are read against, and the only
// configuration in which the tracer's own cost is visible.
//
// The filler is one byte repeated: BLAKE3's rate is data-independent,
// and every slot holds the same window anyway, so a pseudo-random pattern
// would detect no more than a constant does. It is not zero, so that a
// zeroed buffer the engine never filled hashes differently from one it
// did; the digest check below is what proves the loop absorbed what it
// claims to have read.
constexpr std::byte null_filler{0xa5};

// --threads resolved to a scheduler (b3tool::compute_pool, one_thread::pooled:
// a pool at exactly that size, one included, since a count of one is a
// measurement here rather than the sequential path).
//
// The option exists as a DIAGNOSTIC for the sync-tier oversubscription
// question. The pread fallback's reader is an implicit extra thread the
// pool does not know about, so 11 runnable threads on a 10-core phone.
// Sweep N-1/N/N+1 to separate reader starvation from other shortfalls.
[[nodiscard]] inline b3tool::compute_pool engine_threads(unsigned threads) {
  return b3tool::compute_pool{threads, b3tool::one_thread::pooled};
}

// The window x qd pacing matrix: same measurement as the main rows, swept.
void io_sweep(const std::string& path, std::uint64_t bytes,
              blake3pp::hash_file_options opts, int reps, double cooldown_s,
              bool seq_only, unsigned pool_threads) {
  constexpr std::size_t windows[] = {8, 16, 32, 64};
  constexpr unsigned depths[] = {4, 8, 16, 32};

  const bool cold = drop_caches();
  println(stdout,
          "window x qd sweep: {} hash of {:.0f} MiB, best of {}, {}\n"
          "cache drops {} ({})\n",
          seq_only ? "sequential" : "parallel",
          static_cast<double>(bytes) / (1024.0 * 1024.0), reps,
          opts.io == blake3pp::io_mode::direct ? "direct I/O" : "--no-direct",
          cold ? "active" : "unavailable",
          cold ? "before every rep"
               : "needs root or elevation; direct I/O bypasses the page "
                 "cache anyway, but metadata/readahead state stays warm");

  std::printf("  %10s", "window\\qd");
  for (const unsigned qd : depths) {
    std::printf("  qd=%-2u        ", qd);
  }
  std::printf("\n");

  b3tool::cooldown cooldown(cooldown_s);
  auto engine = engine_threads(pool_threads);
  auto sched = engine.scheduler();
  double best_gibs = 0.0;
  double default_gibs = 0.0;
  std::size_t best_w = 0;
  unsigned best_qd = 0;

  for (const std::size_t w : windows) {
    std::printf("  %6zu MiB", w);
    for (const unsigned qd : depths) {
      cooldown();
      opts.window_bytes = w * 1024 * 1024;
      opts.queue_depth = qd;
      const double secs = best_cold_seconds(reps, cold, [&] {
        if (seq_only) {
          (void)blake3pp::hash_file(path.c_str(), opts);
        } else {
          (void)blake3pp::hash_file(path.c_str(), sched, opts);
        }
      });
      const double gibs =
          b3tool::gib_per_s(bytes, secs);
      std::printf("  %s",
                  b3tool::rate(bytes, secs).c_str());
      std::fflush(stdout);
      if (gibs > best_gibs) {
        best_gibs = gibs;
        best_w = w;
        best_qd = qd;
      }
      if (w == 8 && qd == 4) {
        default_gibs = gibs;
      }
    }
    std::printf("\n");
  }

  println(stdout,
          "\n  best: window {} MiB, qd {} ({:.2f} GiB/s), {:+.0f}% vs the "
          "8 MiB x qd4 default ({:.2f} GiB/s)",
          best_w, best_qd, best_gibs,
          default_gibs > 0.0 ? 100.0 * (best_gibs / default_gibs - 1.0) : 0.0,
          default_gibs);
  println(stdout,
          "  (a basin, not a slope: oversized windows fight the hash for "
          "cache, over-deep queues add latency)");
}

// The settings every workload below reads, as main() parsed them.
struct bench_settings {
  blake3pp::hash_file_options opts;
  int reps = 3;
  double cooldown_s = 5.0;
  unsigned pool_threads = 0;
  bool seq_only = false;
  bool sweep = false;
  double null_rate = 0;
  unsigned null_knee = 1;
  std::string trace_path;
  bool trace_agents = false;
};

// The read pipeline with nothing behind it: --null-source.
int run_null_source(double gib, const bench_settings& s) {
  const blake3pp::hash_file_options& opts = s.opts;
  const std::uint64_t total = b3tool::gib_bytes(gib);
  const std::size_t win =
      blake3pp::detail::rounded_window_bytes(opts.window_bytes);
  const unsigned threads =
      s.pool_threads != 0 ? s.pool_threads
                          : std::thread::hardware_concurrency();
  std::vector<blake3pp::window_record> window_records;
  std::vector<blake3pp::agent_record> agent_records;
  std::optional<blake3pp::trace_buffer> trace;
  blake3pp::file_io_options io_opts{
      .window_bytes = opts.window_bytes,
      .queue_depth = opts.queue_depth,
      .io = opts.io,
      .submit = opts.submit,
      .windows_api = opts.windows_api};
  const b3tool::modelled_device dev =
      b3tool::modelled_device::at_rate(s.null_rate, s.null_knee, win);
  if (!s.trace_path.empty()) {
    const std::uint64_t n = b3tool::trace_windows(total, win);
    window_records.resize(b3tool::trace_storage(n));
    if (s.trace_agents) {
      agent_records.resize(b3tool::trace_storage(n, threads));
    }
    trace.emplace(std::span{window_records}, std::span{agent_records});
    io_opts.trace = &*trace;
  }
  const std::vector<std::byte> pattern(win, null_filler);
  println(stdout,
          "null source: {:.2f} GiB, window {} MiB, qd {}, {} threads",
          gib, win >> 20, opts.queue_depth, threads);
  if (dev.active()) {
    println(stdout,
            "  device: {:.1f} GiB/s, knee at qd {} ({:.3f} ms service, "
            "{:.3f} ms latency)",
            s.null_rate, s.null_knee, ms_of(dev.service()),
            ms_of(dev.latency()));
  }
  // The arena the pool draws its work from, resolved the way every
  // read entry point resolves it: from this machine's thread count.
  const blake3pp::detail::pipeline_plan plan =
      blake3pp::detail::plan_pipeline(
          0, opts.window_bytes, opts.queue_depth, false, total,
          blake3pp::detail::read_plan_budget_bytes(threads,
                                                   opts.window_bytes));

  // The digest this must produce: the same bytes, hashed in memory.
  blake3pp::hasher expect;
  for (std::uint64_t done = 0; done < total;) {
    const auto n = static_cast<std::size_t>(
        std::min<std::uint64_t>(win, total - done));
    expect.update(std::span<const std::byte>{pattern.data(), n});
    done += n;
  }
  const blake3pp::digest want = expect.finalize();

  auto engine = engine_threads(threads);
  auto sched = engine.scheduler();
  b3tool::cooldown cooldown(s.cooldown_s, /*skip_first=*/true);
  blake3pp::digest got{};
  kernel_deltas kernel;
  // Per rep, outside the clock: a fresh driver, file and hasher, the
  // trace emptied and the counters read; timed, the pipeline and the
  // finalize.
  kernel_counters kernel_before;
  std::optional<null_driver> drv;
  std::optional<null_driver::file> nf;
  std::optional<blake3pp::hasher> h;
  const b3bench::rep_times t = b3bench::cold_rep_times(
      s.reps, /*cold=*/false,
      [&] {
        blake3pp::detail::run_window_pipeline<blake3pp::default_stack_budget>(
            *h, *drv, *nf, sched, plan, {}, io_opts.trace);
        got = h->finalize();
      },
      [&] {
        cooldown();
        if (trace) {
          trace->clear();
        }
        kernel_before = read_kernel_counters();
        drv.emplace(blake3pp::detail::io_driver_options{
                        .async = true,
                        .offload_submit =
                            opts.submit == blake3pp::submit_mode::offload,
                        .ioring = opts.windows_api ==
                                  blake3pp::windows_engine::ioring},
                    plan.reads_in_flight, total, null_filler,
                    plan.window_bytes * plan.windows, dev);
        nf.emplace(*drv);
        h.emplace();
      },
      [&] {
        kernel = kernel_delta(kernel_before, read_kernel_counters());
        h.reset();
        nf.reset();
        drv.reset();
      });
  println(stdout, "{:<10} {}   ({}...)  [{}]", "null",
          b3tool::rate(total, t.best),
          got.to_hex().substr(0, 16),
          got == want ? "digest matches the in-memory hash"
                      : "DIGEST MISMATCH");
  if (trace) {
    print_trace_summary(*trace, threads, 0.0,
                        b3tool::gib_per_s(total, t.last), &kernel);
    const std::string file = trace_file_name(s.trace_path, "null", false);
    if (b3tool::write_chrome_trace(file, *trace, "blake3pp_bench_file null",
                           threads)) {
      println(stdout, "    trace written to {}", file);
    }
  }
  return got == want ? 0 : 1;
}

// The write pipeline with the device removed: windows are generated on
// the pool and handed to a sink that completes them from poll(). What
// is left is the generator, the chain and the loop -- the ceiling a
// real drive is measured against, the mirror of --null-source.
int run_null_sink(double gib, const bench_settings& s) {
  const blake3pp::hash_file_options& opts = s.opts;
  const std::uint64_t total = b3tool::gib_bytes(gib);
  const std::size_t win =
      blake3pp::detail::rounded_window_bytes(opts.window_bytes);
  const unsigned threads =
      s.pool_threads != 0 ? s.pool_threads
                          : std::thread::hardware_concurrency();
  const b3tool::modelled_device dev =
      b3tool::modelled_device::at_rate(s.null_rate, s.null_knee, win);
  const unsigned start_depth = blake3pp::detail::resolve_write_queue_depth(
      opts.queue_depth, opts.window_bytes, threads);
  println(stdout,
          "null sink: {:.2f} GiB, window {} MiB, qd {}, {} threads",
          gib, win >> 20, start_depth, threads);
  if (dev.active()) {
    println(stdout,
            "  device: {:.1f} GiB/s, knee at qd {} ({:.3f} ms service, "
            "{:.3f} ms latency)",
            s.null_rate, s.null_knee, ms_of(dev.service()),
            ms_of(dev.latency()));
  }
  blake3pp::trace_buffer sink_trace{std::span<blake3pp::window_record>{}};

  // The same generator blake3ppgen uses, so the fill costs what it
  // costs there: an extended output seeks in O(1), so each window
  // copies the reader and seeks its own offset.
  blake3pp::hasher seed;
  seed.update(std::span<const std::byte>{&null_filler, 1});
  const blake3pp::output_reader stream = seed.finalize_xof();

  auto engine = engine_threads(threads);
  auto sched = engine.scheduler();
  b3tool::cooldown cooldown(s.cooldown_s, /*skip_first=*/true);
  // Size the pool exactly as the write scope will ask for it, so its
  // reserve() is a no-op and no first-touch page fault lands inside the
  // clock. Per rep, outside the clock: a fresh driver and file; timed,
  // the write pipeline.
  const unsigned windows = static_cast<unsigned>(std::min<std::uint64_t>(
      blake3pp::detail::ceil_div(total, win), start_depth));
  std::optional<null_driver> drv;
  std::optional<null_driver::file> nf;
  const b3bench::rep_times t = b3bench::cold_rep_times(
      s.reps, /*cold=*/false,
      [&] {
        blake3pp::detail::run_write_pipeline(
            *drv, *nf, sched,
            [&stream](std::span<std::byte> out, std::uint64_t off) noexcept {
              blake3pp::output_reader rd = stream;
              rd.seek(off);
              blake3pp::fill(rd, out);
            },
            total,
            {.window_bytes = opts.window_bytes,
             .queue_depth = start_depth,
             .trace = &sink_trace,
             .generator_threads = threads});
      },
      [&] {
        cooldown();
        drv.emplace(blake3pp::detail::io_driver_options{
                        .async = true,
                        .offload_submit =
                            opts.submit == blake3pp::submit_mode::offload,
                        .ioring = opts.windows_api ==
                                  blake3pp::windows_engine::ioring},
                    windows, total, null_filler, win * windows, dev);
        nf.emplace(*drv);
      },
      [&] {
        nf.reset();
        drv.reset();
      });
  println(stdout, "{:<10} {}", "null sink", b3tool::rate(total, t.best));
  {
    const auto& d = sink_trace.driver();
    println(stdout,
            "  device: {:.3f} ms per window over {} writes, generator "
            "starved {:.3f} s",
            d.transfers_landed > 0
                ? ms_of(d.device_wait) /
                      static_cast<double>(d.transfers_landed)
                : 0.0,
            d.transfers_landed, seconds_of(d.starved));
  }
  return 0;
}

// A real file: the device ceiling, then the sequential and parallel rows,
// or with --io-sweep the window x qd matrix.
int run_file(const std::string& path, const bench_settings& s) {
  blake3pp::hash_file_options opts = s.opts;
  std::uint64_t bytes = 0;
  {
    blake3pp::detail::file_reader probe(
        path.c_str(),
        {.window_bytes = opts.window_bytes,
         .queue_depth = opts.queue_depth,
         .direct_io = opts.io == blake3pp::io_mode::direct,
         .engine = blake3pp::detail::engine_of(opts)});
    bytes = probe.file_size();
    println(stdout, "file: {} ({:.1f} MiB), backend: {}, window {} MiB, qd {}",
            path, static_cast<double>(bytes) / (1024.0 * 1024.0),
            probe.backend(), opts.window_bytes >> 20, opts.queue_depth);
  }
  if (s.sweep) {
    io_sweep(path, bytes, opts, s.reps, s.cooldown_s, s.seq_only,
             s.pool_threads);
    return 0;
  }

  // Trace storage sized for the file: one record per window as the
  // reader rounds it, plus one, and with agents one record per pool
  // thread per window, since a bulk invocation is at most one per thread.
  const std::uint64_t n_windows = b3tool::trace_windows(bytes, opts.window_bytes);
  std::vector<blake3pp::window_record> window_records;
  std::vector<blake3pp::agent_record> agent_records;
  std::optional<blake3pp::trace_buffer> trace;
  const unsigned threads_for_trace =
      s.pool_threads != 0 ? s.pool_threads
                          : std::thread::hardware_concurrency();
  if (!s.trace_path.empty()) {
    window_records.resize(b3tool::trace_storage(n_windows));
    if (s.trace_agents) {
      agent_records.resize(b3tool::trace_storage(n_windows, threads_for_trace));
    }
    trace.emplace(std::span{window_records}, std::span{agent_records});
    opts.trace = &*trace;
    println(stdout, "trace: {} window records{}, JSON to {}",
            window_records.size(),
            s.trace_agents
                ? std::format(" and {} agent records", agent_records.size())
                : std::string{},
            s.trace_path);
  }

  const bool cold = drop_caches();
  println(stdout, "cache: {}",
          cold ? "dropped before every rep"
          : opts.io == blake3pp::io_mode::direct
              ? "not dropped (needs root or elevation); one untimed direct "
                "pass first, so every timed pass meets the same cache"
              : "NOT DROPPED (needs root or elevation): with --no-direct, "
                "every rep after the first reads RAM, not the device");

  // The raw-io pass below runs unconditionally and heats the machine, so
  // the first hashing measurement must cool down too.
  b3tool::cooldown cooldown(s.cooldown_s, /*skip_first=*/false);

  // The control group: the identical pipeline delivering windows that are
  // released unread. This is the device ceiling as seen through this
  // backend, window and qd, and every hash row below is a fraction of it.
  const auto raw_pass = [&] {
    blake3pp::detail::file_reader r(
        path.c_str(),
        {.window_bytes = opts.window_bytes,
         .queue_depth = opts.queue_depth,
         .direct_io = opts.io == blake3pp::io_mode::direct,
         .engine = blake3pp::detail::engine_of(opts)});
    auto w = r.next();
    while (w.has_value()) {
      r.release(w.value());
      w = r.next();
    }
  };
  // Direct I/O does not always bypass the cache: FreeBSD's UFS serves a
  // direct read of cached data from the cache and does not keep it, so
  // without a drop the first timed pass would read RAM and every later
  // one the device. One untimed pass leaves the cache as every timed pass
  // will find it.
  if (!cold && opts.io == blake3pp::io_mode::direct) {
    raw_pass();
  }
  const double raw_s = best_cold_seconds(s.reps, cold, raw_pass);
  println(stdout, "{:<10} {}   [device ceiling, no hashing]",
          "raw io", b3tool::rate(bytes, raw_s));

  // Each row: best of reps. When tracing, every rep starts from an empty
  // buffer and the io-wq workers are read before and after it, so what is
  // summarized and exported is the last rep alone, with that rep's own
  // rate beside it.
  // Every row hashes the same file, so their digests are one answer: the
  // first row's is what the rest are held to, and a disagreement makes the
  // run fail rather than print two hexes and a rate. Without it a wrong
  // parallel digest reads as a successful benchmark.
  blake3pp::digest expect{};
  bool have_expect = false;
  bool digests_agree = true;
  // One row's measurement: the fastest rep, which the row reports, and
  // the last rep, which the trace, the io-wq time and the counters were
  // read around. The trace itself stays in the shared buffer, which the
  // next measure() clears, so a row's report() comes before the next
  // row's measure().
  struct row_result {
    b3bench::rep_times t;
    blake3pp::digest d{};
    double iowq_cpu_s = 0.0;
    kernel_deltas kernel;
  };
  const auto measure = [&](auto&& fn) {
    cooldown();
    row_result r;
    std::map<std::string, std::uint64_t> iowq_before;
    kernel_counters kernel_before;
    r.t = b3bench::cold_rep_times(
        s.reps, cold, [&] { r.d = fn(); },
        [&] {
          if (trace) {
            trace->clear();
            iowq_before = iowq_cpu_ticks();
            kernel_before = read_kernel_counters();
          }
        },
        [&] {
          if (trace) {
            r.iowq_cpu_s = iowq_cpu_seconds(iowq_before, iowq_cpu_ticks());
            r.kernel = kernel_delta(kernel_before, read_kernel_counters());
          }
        });
    return r;
  };
  const auto report = [&](const char* label, const row_result& r) {
    const blake3pp::digest& d = r.d;
    const double best = r.t.best;
    println(stdout, "{:<10} {}   ({}...)  [{:3.0f}% of raw]", label,
            b3tool::rate(bytes, best),
            d.to_hex().substr(0, 16), 100.0 * raw_s / best);
    if (!have_expect) {
      expect = d;
      have_expect = true;
    } else if (d != expect) {
      digests_agree = false;
      println(stdout,
              "  DIGEST MISMATCH: {} hashed the same file as the row above "
              "and got {} instead of {}",
              label, d.to_hex(), expect.to_hex());
    }
    if (trace) {
      print_trace_summary(
          *trace, threads_for_trace, r.iowq_cpu_s,
          b3tool::gib_per_s(bytes, r.t.last), &r.kernel);
      const std::string file =
          trace_file_name(s.trace_path, label, !s.seq_only);
      if (b3tool::write_chrome_trace(file, *trace,
                             std::format("blake3pp_bench_file {}", label),
                             threads_for_trace)) {
        println(stdout, "    trace written to {}", file);
      } else {
        println(stderr, "    could not write {}", file);
      }
    }
  };

  report("seq",
         measure([&] { return blake3pp::hash_file(path.c_str(), opts); }));

  if (!s.seq_only) {
    auto engine = engine_threads(s.pool_threads);
    auto sched = engine.scheduler();
    println(stdout, "parallel:   {} threads, affinity mask: {}",
            engine.count(),
            b3tool::affinity_cpu_count() > 0
                ? std::format("{} cpus", b3tool::affinity_cpu_count())
                : std::string{"unknown"});
    report("parallel", measure([&] {
             return blake3pp::hash_file(path.c_str(), sched, opts);
           }));
  }
  return digests_agree ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  b3tool::tool_startup();
  std::string path;
  int reps = 3;
  double cooldown_s = 5.0;
  std::size_t make_mib = 0;
  unsigned pool_threads = b3tool::default_threads();
  bool seq_only = false;
  double null_gib = 0;
  double null_sink_gib = 0;
  bool inline_submit = false;
  bool no_async = false;
  bool no_direct = false;
  bool no_ioring = false;
  double null_rate = 0;
  unsigned null_knee = 1;
  blake3pp::hash_file_options opts;

  CLI::App app{
      "End-to-end file hashing throughput against the device ceiling.\n"
      "Measures the same windowed pipeline with and without hashing."};
  app.add_option("file", path, "file to hash");
  app.add_option("--make", make_mib,
                 "create a test file of this many MiB and use it");
  app.add_option("--reps", reps, "timed repetitions (best wins)")
      ->check(CLI::PositiveNumber)
      ->capture_default_str();
  app.add_option("--cooldown", cooldown_s,
                 "idle seconds between measurements (0 disables)")
      ->capture_default_str();
  app.add_option("--window", opts.window_bytes, "I/O window size in MiB")
      ->transform(b3tool::mib_to_bytes)
      ->default_str(std::to_string(opts.window_bytes >> 20));
  app.add_option("--qd", opts.queue_depth,
                 "I/O queue depth (the reader clamps it to its range)")
      ->capture_default_str();
  app.add_option("--null-rate", null_rate,
                 "give the synthetic source or sink a device of this many "
                 "GiB/s instead of completing immediately")
      ->check(CLI::PositiveNumber);
  app.add_option("--null-knee", null_knee,
                 "the queue depth at which that device saturates: its "
                 "propagation delay is set to (knee - 1) service times, so "
                 "throughput rises to this depth and is flat above it")
      ->check(CLI::Range(1u, 1024u));
  app.add_flag("--no-direct", no_direct,
               "keep the OS page cache (no O_DIRECT)");
  app.add_flag("--no-async", no_async,
               std::format("read synchronously ({}): the comparison arm "
                           "against the platform's async engine",
                           b3tool::no_async_note()));
  app.add_flag("--inline-submit", inline_submit,
               "issue each read inline in the submitting thread instead of "
               "on io_uring's workers (IOSQE_ASYNC off)");
  app.add_flag("--no-ioring", no_ioring,
               "Windows: read through the completion port instead of the "
               "I/O ring (the comparison arm)");
  app.add_option("--threads", pool_threads,
                 "parallel-engine threads (1 = a one-thread pool; default: "
                 "all); diagnostic: sweep N-1/N/N+1 to test whether the "
                 "sync-tier reader is starving as the N+1th runnable thread")
      ->check(b3tool::at_least_one_thread)
      ->capture_default_str();
  app.add_flag("--seq-only", seq_only, "skip the parallel measurement");
  app.add_option("--null-source", null_gib,
                 "hash this many GiB from a source that performs no I/O: the "
                 "pipeline's hash-bound ceiling, with no file and no device")
      ->check(b3tool::gib_size);
  app.add_option("--null-sink", null_sink_gib,
                 "write N GiB through the write pipeline into a sink that "
                 "completes immediately (the device-free ceiling)")
      ->check(b3tool::gib_size);
  bool sweep = false;
  auto* sweep_opt =
      app.add_flag("--io-sweep", sweep,
                   "sweep the window x qd pacing matrix (8-64 MiB x 4-32) "
                   "instead of the standard rows; the optimum is a device "
                   "property, run this per machine");
  std::string trace_path;
  bool trace_agents = false;
  auto* trace_opt =
      app.add_option("--trace", trace_path,
                     "record per-window timing; summarize the last rep of "
                     "each row and write it as Chrome trace JSON to PATH")
          ->excludes(sweep_opt);
  app.add_flag("--trace-agents", trace_agents,
               "with --trace: also record each pool agent's part of every "
               "window (parts, busy time, cpu)")
      ->needs(trace_opt);
  CLI11_PARSE(app, argc, argv);
  // The model is built per run, after the setup; a rate and knee it
  // cannot represent are refused here, before anything runs.
  try {
    (void)b3tool::modelled_device::at_rate(
        null_rate, null_knee,
        blake3pp::detail::rounded_window_bytes(opts.window_bytes));
  } catch (const std::out_of_range& e) {
    println(stderr, "--null-rate {} at --null-knee {}: {}", null_rate,
            null_knee, e.what());
    return b3tool::exit_usage;
  }

  opts.io = no_direct ? blake3pp::io_mode::buffered : blake3pp::io_mode::direct;
  opts.engine = no_async ? blake3pp::engine_mode::sync : blake3pp::engine_mode::async;
  opts.submit = inline_submit ? blake3pp::submit_mode::immediate : blake3pp::submit_mode::offload;
  opts.windows_api = no_ioring ? blake3pp::windows_engine::iocp : blake3pp::windows_engine::ioring;
  const bench_settings s{.opts = opts,
                         .reps = reps,
                         .cooldown_s = cooldown_s,
                         .pool_threads = pool_threads,
                         .seq_only = seq_only,
                         .sweep = sweep,
                         .null_rate = null_rate,
                         .null_knee = null_knee,
                         .trace_path = trace_path,
                         .trace_agents = trace_agents};
  if (null_gib > 0) {
    return run_null_source(null_gib, s);
  }
  if (null_sink_gib > 0) {
    return run_null_sink(null_sink_gib, s);
  }
  if (make_mib > 0) {
    path = make_test_file(make_mib);
    println(stdout, "created {} ({} MiB)", path, make_mib);
  }
  if (path.empty()) {
    println(stderr, "blake3pp_bench_file: give a FILE, or --make <MiB>");
    return b3tool::exit_usage;
  }

  return run_file(path, s);
}
