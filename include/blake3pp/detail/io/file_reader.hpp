#pragma once

// The portable boundary over OS-native file reading: one interface over
// the fastest backend the platform and the filesystem allow, decided at
// runtime. src/io/native.hpp names the backend each OS gets (io_uring,
// the Windows I/O ring or completion port, libdispatch, FreeBSD AIO,
// POSIX pread, or stdio), each backend's header says what it degrades
// to when the cache bypass or the asynchronous facility is refused, and
// backend() names the engine a reader actually engaged.
//
// The model: the file is a sequence of fixed-size windows. queue_depth
// buffers are allocated once at construction, and that is the only
// allocation. Windows are delivered strictly in file order, while later
// ones stream in behind them.
//
// release() recycles a buffer, and that is what creates the backpressure:
// at most queue_depth windows are ever in flight or held. Not
// thread-safe, so drive it from one pipeline thread.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include <blake3pp/detail/drivers/driver.hpp>
#include <blake3pp/detail/plan/io_geometry.hpp>

namespace blake3pp::detail {

struct file_reader_options {
  // Rounded by rounded_window_bytes: a power of two in
  // [min_window_bytes, max_window_bytes].
  std::size_t window_bytes = default_window_bytes;
  unsigned queue_depth = default_queue_depth;  // clamped by clamp_queue_depth
  bool direct_io = true;     // try O_DIRECT; silently degrade if refused
  // The engine to try. offload_submit matters most for reads: issuing a
  // large direct read is real CPU work (pinning pages, building and
  // queueing the bios) that would otherwise land on the thread that also
  // waits for the hash; see src/io/linux/io_uring.hpp. The engaged rung is
  // in backend().
  io_engine_options engine{};
};

class file_reader {
 public:
  // Throws std::system_error if the file cannot be opened or statted.
  // std::filesystem::path is the canonical currency: it carries the
  // platform's native encoding, which is what makes the Windows backend
  // implementable without an API break.
  file_reader(const std::filesystem::path& path,
              const file_reader_options& opts);
  ~file_reader();
  file_reader(const file_reader&) = delete;
  file_reader& operator=(const file_reader&) = delete;

  struct window {
    std::span<const std::byte> bytes;  // window_bytes, but for the last
    std::uint64_t offset;  // byte offset within the file
    bool last;             // reaches end of file
    unsigned slot;         // buffer slot; hand back via release()
  };

  [[nodiscard]] std::uint64_t file_size() const noexcept;

  // Next window in file order; blocks until its read completes. Empty at
  // EOF. Throws std::system_error on read failure. The data stays valid
  // until release() of this window (or destruction).
  std::optional<window> next();

  // Recycles the buffer slot, allowing the next pending window's read to
  // be issued into it.
  void release(const window& w) noexcept;

  // Which mechanism was actually engaged, e.g. "io_uring+direct",
  // "iocp+direct", "gcd+nocache", "pread", "readfile", "stdio".
  [[nodiscard]] std::string_view backend() const noexcept;

 private:
  struct impl;
  // unique_ptr over an incomplete type: legal because the destructor is
  // only DECLARED here and defined in the TU where impl is complete. That
  // also keeps this class non-movable by default, which is deliberate:
  // outstanding windows/buffers hold the slot indices this object owns.
  std::unique_ptr<impl> impl_;
};

}  // namespace blake3pp::detail
