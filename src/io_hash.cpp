#include <blake3pp/detail/plan/pipeline_plan.hpp>
#include <blake3pp/detail/io/file_reader.hpp>
#include <blake3pp/detail/drivers/io_driver.hpp>
#include <blake3pp/detail/drivers/pipe_driver.hpp>
#include <blake3pp/io.hpp>
#include <blake3pp/trace.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace blake3pp {

detail::pipeline_plan detail::plan_file(const std::filesystem::path& path,
                                        const file_io_options& opts,
                                        std::uint64_t count) {
  std::error_code size_ec;
  const std::uintmax_t size = std::filesystem::file_size(path, size_ec);
  return plan_pipeline(count, opts.window_bytes, opts.queue_depth,
                       opts.io == io_mode::direct,
                       size_ec ? 0 : static_cast<std::uint64_t>(size),
                       read_plan_budget_bytes(std::thread::hardware_concurrency(),
                                              opts.window_bytes));
}

void update_file(hasher& h, const std::filesystem::path& path,
                 const file_io_options& opts) {
  // The same open-mode rule the pipeline's plan applies: a small file is
  // read through the page cache whatever was asked, and a size the
  // filesystem will not give counts as large.
  std::error_code size_ec;
  const std::uintmax_t size = std::filesystem::file_size(path, size_ec);
  const bool direct_io =
      opts.io == io_mode::direct &&
      detail::direct_io_worthwhile(size_ec ? 0 : static_cast<std::uint64_t>(size));
  detail::file_reader reader(path, {.window_bytes = opts.window_bytes,
                                    .queue_depth = opts.queue_depth,
                                    .direct_io = direct_io,
                                    .engine = detail::engine_of(opts)});
  trace_buffer* const trace = opts.trace;
  if (trace != nullptr) {
    set_read_backend(trace->driver(), reader.backend());
  }
  std::uint64_t index = 0;
  for (;;) {
    // The wait is timed before the record is claimed: the last next()
    // returns nothing, and that iteration gets no record.
    const trace_clock::time_point t_wait_begin =
        trace ? trace->now() : trace_clock::time_point{};
    auto w = reader.next();
    if (!w) {
      break;
    }
    window_record* const rec = trace ? trace->claim_window() : nullptr;
    if (rec) {
      rec->index = index;
      rec->bytes = w->bytes.size();
      rec->flags = w->last ? window_record::flag_last : 0;
      rec->t_wait_begin = t_wait_begin;
      rec->t_ready = trace->now();
    }
    // The file's last window may be its message's end: update_last() lets
    // the final chunk join a wide batch, and a caller that goes on
    // updating after the file loses only that batching.
    if (w->last) {
      h.update_last(w->bytes);
    } else {
      h.update(w->bytes);
    }
    if (rec) {
      rec->t_joined = rec->t_absorbed = trace->now();
    }
    reader.release(*w);
    if (rec) {
      rec->t_released = trace->now();
    }
    ++index;
  }
}

void update_file(hasher& h, const std::filesystem::path& path,
                 std::error_code& ec, const file_io_options& opts) noexcept {
  detail::with_error_code(ec, [&] { update_file(h, path, opts); });
}

file_io_probe probe_file_io(const std::filesystem::path& path,
                            const file_io_options& opts) {
  // The plan update_file() makes over a scheduler for a fresh hasher,
  // and the open it makes from that plan; the sequential form opens the
  // same way and differs only in the geometry it reads with.
  const detail::pipeline_plan plan = detail::plan_file(path, opts, 0);
  detail::io_driver drv(detail::engine_of(opts), plan.reads_in_flight);
  detail::io_driver::file file(drv, path, plan.direct_io);
  return {.file_bytes = file.size(),
          .window_bytes = plan.window_bytes,
          .reads_in_flight = plan.reads_in_flight,
          .windows = plan.windows,
          .io = plan.direct_io ? io_mode::direct : io_mode::buffered,
          .backend = std::string(file.name())};
}

file_io_probe probe_file_io(const std::filesystem::path& path,
                            std::error_code& ec,
                            const file_io_options& opts) noexcept {
  return detail::with_error_code(ec, [&] { return probe_file_io(path, opts); });
}

digest hash_file(const std::filesystem::path& path,
                 const hash_file_options& opts) {
  hasher h = detail::make_hasher(opts.mode, opts.a);
  update_file(h, path, opts);
  return h.finalize();
}

digest hash_file(const std::filesystem::path& path, std::error_code& ec,
                 const hash_file_options& opts) noexcept {
  return detail::with_error_code(ec, [&] { return hash_file(path, opts); });
}

namespace {

// The most one read asks for.
constexpr std::size_t stream_read_bytes = std::size_t{1} << 20;

// The read loop both update_stream() forms run. `delivered` counts as it
// goes, so the error_code form can say how far a failed run got.
void stream_into(hasher& h, stream_handle handle, std::uint64_t& delivered) {
  detail::stream_reader reader{handle};
  std::vector<std::byte> buf(stream_read_bytes);
  for (;;) {
    const std::size_t bound = reader.read_bound();
    const std::size_t ask = bound == 0 ? buf.size() : std::min(buf.size(), bound);
    const detail::stream_reader::result r =
        reader.read_some(std::span{buf}.first(ask));
    if (r.eof) {
      return;
    }
    h.update(std::span{buf}.first(r.bytes));
    delivered += r.bytes;
  }
}

}  // namespace

std::uint64_t update_stream(hasher& h, stream_handle handle) {
  std::uint64_t delivered = 0;
  stream_into(h, handle, delivered);
  return delivered;
}

std::uint64_t update_stream(hasher& h, stream_handle handle,
                            std::error_code& ec) noexcept {
  std::uint64_t delivered = 0;
  detail::with_error_code(ec, [&] { stream_into(h, handle, delivered); });
  return delivered;
}

}  // namespace blake3pp
