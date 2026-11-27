// blake3ppsum: a sha1sum-style checksum utility over the blake3pp engine.
//
//   blake3ppsum [OPTIONS] [FILE...]         print "<hex>  <file>" per file
//   blake3ppsum --check [OPTIONS] [LIST...] verify previously printed lines
//
// FILE of "-" (or no files) reads stdin. All three BLAKE3 modes are
// available (--keyed, --derive-key), plus extended output (--length), a
// pinned SIMD variant (--arch), compute threads (--threads) and the I/O
// pipeline knobs (--window/--qd/--no-direct).

#include <algorithm>
#include <array>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <ratio>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include <CLI/CLI.hpp>
#include <blake3pp/blake3pp.hpp>

#include "checksum_format.hpp"
#include "diagnosis_report.hpp"
#include "input_file.hpp"
#include "tool_common.hpp"
#include "trace_json.hpp"

namespace {

using b3cli::check_line;
using b3cli::escape_name;
using b3cli::line_name;
using b3cli::list_entry;
using b3cli::parse_check_line;

using b3tool::print;
using b3tool::println;
using b3tool::undiagnosable;
using b3tool::reading_label;
using b3tool::service_label;

// Trace windows allotted to an input whose size is not known up front: a
// pipe on standard input, and each checksum list under --check, whose
// files are named only as it is read. 64 GiB at the default window;
// records past it are counted as dropped.
constexpr std::size_t unsized_trace_windows = 16384;

// The size of one batch: files hashed over the context together and
// reported in input order. A digest that finishes behind a slower file
// waits in memory until that file is reported, and a checksum list is
// read one batch at a time, so these bound what a run holds. At the
// boundary between two batches the files in flight drain before the next
// batch starts. A batch ends at batch_max_entries, or once it has
// batch_min_entries and its digests take batch_hex_bytes of hex.
constexpr std::size_t batch_max_entries = 4096;
constexpr std::size_t batch_min_entries = 64;
constexpr std::size_t batch_hex_bytes = std::size_t{64} << 20;

// The hex one digest of out_len bytes takes toward batch_hex_bytes, held
// at the budget: only reaching it matters, and --length is not bounded.
[[nodiscard]] constexpr std::size_t batch_hex_of(std::size_t out_len) noexcept {
  return out_len > batch_hex_bytes / 2 ? batch_hex_bytes : 2 * out_len;
}

// The size of standard input if it is a regular file (a redirect), or
// nothing for a pipe, a terminal or a device.
std::optional<std::uint64_t> stdin_file_size() noexcept {
#if defined(_WIN32)
  struct _stat64 st {};
  if (::_fstat64(0, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG) {
    return std::nullopt;
  }
#else
  struct stat st {};
  if (::fstat(0, &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::nullopt;
  }
#endif
  return static_cast<std::uint64_t>(st.st_size);
}

// What --check prints, from --quiet, --status and --ignore-missing.
struct check_policy {
  bool quiet = false;           // no OK lines
  bool status = false;          // no verdict lines, line warnings or summary
  bool ignore_missing = false;  // a file that does not exist is skipped
  bool zero = false;            // --zero: NUL-terminated records, names as
                                // they are
};

// How a digest line is written, from --no-names and --zero.
struct line_format {
  bool no_names = false;  // the digest alone
  bool zero = false;      // a NUL ends the line, and the name is unescaped
};

struct options {
  blake3pp::hash_file_options io;
  unsigned threads = b3tool::default_threads();
  bool check = false;
  check_policy policy;  // --quiet, --status, --ignore-missing
  std::size_t out_len = blake3pp::digest_size;
  std::uint64_t seek = 0;      // --seek: the output's first byte
  line_format format;          // --no-names, --zero
  bool raw = false;            // --raw: the output bytes, unencoded
  std::string files_from;      // --files-from: names, one per line
  std::string files0_from;     // --files0-from: names, NUL-terminated
  std::string key_file;        // --keyed: path to 32 raw bytes or 64 hex
  std::string derive_context;  // --derive-key
  std::string trace_path;      // --trace: Chrome trace JSON out
  bool trace_agents = false;   // --trace-agents
  bool diag = false;           // --diag: what limited the run
  bool verbose = false;        // -v: the settings the run took effect with
  std::size_t arena_bytes = 0;  // --arena: the window memory files share
  std::vector<std::string> files;
};


// Accepts a file holding either exactly 32 raw bytes or 64 hex characters
// (trailing whitespace tolerated); "-" reads the key from stdin, in which
// case the data must come from files.
std::array<std::byte, blake3pp::key_size> load_key(const std::string& source) {
  std::string content;
  if (source == "-") {
    // Read to the end the way the data path reads standard input, so a
    // non-blocking or interrupted read does not end the key early. Room
    // for the hex form plus four bytes of line ending and padding; input
    // that fills the buffer is longer than any key.
    blake3pp::detail::stream_reader reader{blake3pp::standard_input()};
    std::array<std::byte, 2 * blake3pp::key_size + 5> buf;
    std::size_t n = 0;
    for (;;) {
      if (n == buf.size()) {
        throw std::runtime_error("the key on standard input is too long");
      }
      const auto r = reader.read_some(std::span{buf}.subspan(n));
      if (r.eof) {
        break;
      }
      n += r.bytes;
    }
    content.assign(reinterpret_cast<const char*>(buf.data()), n);
  } else {
    std::ifstream in(source, std::ios::binary);
    if (!in) {
      const int e = errno;  // before the throw allocates the exception
      throw std::system_error(e, std::generic_category(), source);
    }
    content.assign(std::istreambuf_iterator<char>(in), {});
  }
  if (content.size() == blake3pp::key_size) {
    std::array<std::byte, blake3pp::key_size> key;
    for (std::size_t i = 0; i < key.size(); ++i) {
      key[i] = static_cast<std::byte>(static_cast<unsigned char>(content[i]));
    }
    return key;
  }
  content.erase(content.find_last_not_of(" \t\r\n") + 1);
  if (const auto parsed = blake3pp::digest::from_hex(content)) {
    return parsed.value().bytes;
  }
  throw std::runtime_error("key must be exactly 32 raw bytes or 64 hex characters");
}

// One file's outcome: a digest, or why there is none. `code` is set when
// the reason is an error code, so a file that does not exist can be told
// from one that could not be read.
struct result {
  std::string hex;
  std::string error;
  std::error_code code{};
};

// Whether a name converts to a std::filesystem::path. On Windows the
// conversion decodes the name in the process code page, UTF-8 under the
// tools' manifest, and throws on bytes that are not valid in it, as a
// checksum list written in another encoding may hold. Elsewhere a path is
// the name's bytes.
bool is_path(const std::string& name) noexcept {
#if defined(_WIN32)
  try {
    static_cast<void>(std::filesystem::path(name));
    return true;
  } catch (...) {
    return false;
  }
#else
  (void)name;
  return true;
#endif
}

// What --check found, summed over every list. 64-bit, so no list a
// machine can hold wraps a count back to zero.
struct check_counts {
  std::uint64_t malformed = 0;   // lines not in the checksum-line format
  std::uint64_t unreadable = 0;  // listed files that could not be read
  std::uint64_t mismatched = 0;  // files whose digest differs from the
                                 // listed one
  std::uint64_t bad_lists = 0;   // lists that could not be read, hold no
                                 // well-formed line, or under
                                 // --ignore-missing verified no file; each
                                 // reported on its own
  std::uint64_t verified = 0;    // files hashed and compared

  [[nodiscard]] bool failed() const noexcept {
    return malformed != 0 || unreadable != 0 || mismatched != 0 ||
           bad_lists != 0;
  }
};

// One listed file's verdict under --check, printed and counted the same
// way whichever path hashed it: why the file could not be read, on
// stderr, then the line for it on stdout, escaped as a digest line is or
// under --zero as it is and ended by a NUL. --status prints no verdict
// line and --quiet no OK line; why a file could not be read is printed
// either way. With --ignore-missing a file that does not exist is
// skipped: no line and no count. Returns whether it passed. A failed
// write to stdout throws std::system_error, which the caller turns into
// the end of the run.
bool report_check(const std::string& name, const std::string& expected,
                  const result& r, const check_policy& policy,
                  check_counts& counts) {
  const line_name n =
      policy.zero ? line_name{"", name} : escape_name(name);
  const char end = policy.zero ? '\0' : '\n';
  if (!r.error.empty()) {
    if (policy.ignore_missing &&
        r.code == std::errc::no_such_file_or_directory) {
      return true;
    }
    counts.unreadable++;
    println(stderr, "blake3ppsum: {}: {}", name, r.error);
    if (!policy.status) {
      print(stdout, "{}{}: FAILED open or read{}", n.prefix, n.text, end);
    }
    return false;
  }
  const bool ok = r.hex == expected;
  counts.verified++;
  if (!ok) {
    counts.mismatched++;
  }
  if (!policy.status && !(ok && policy.quiet)) {
    print(stdout, "{}{}: {}{}", n.prefix, n.text, ok ? "OK" : "FAILED", end);
  }
  return ok;
}

// One file's digest line, printed the same way whichever path hashed it:
// why the file could not be read, on stderr, or its line on stdout. With
// --no-names the line is the digest alone; with --zero it ends with a NUL
// and holds the name as it is. Returns whether it was hashed. A failed
// write to stdout throws std::system_error, which the caller turns into
// the end of the run.
bool report_digest(const std::string& name, const result& r,
                   const line_format& format) {
  if (!r.error.empty()) {
    println(stderr, "blake3ppsum: {}: {}", name, r.error);
    return false;
  }
  const char end = format.zero ? '\0' : '\n';
  if (format.no_names) {
    print(stdout, "{}{}", r.hex, end);
    return true;
  }
  const line_name n =
      format.zero ? line_name{"", name} : escape_name(name);
  print(stdout, "{}{}  {}{}", n.prefix, r.hex, n.text, end);
  return true;
}

// out_len bytes of h's output, from byte `seek` on.
[[nodiscard]] std::vector<std::byte> output_of(const blake3pp::hasher& h,
                                               std::uint64_t seek,
                                               std::size_t out_len) {
  std::vector<std::byte> out(out_len);
  if (seek == 0) {
    h.finalize(out);
  } else {
    blake3pp::output_reader reader = h.finalize_xof();
    reader.seek(seek);
    reader.fill(out);
  }
  return out;
}

#if defined(_MSC_VER)
// The engine's members carry an alignment, so MSVC pads the class and says
// so at its closing brace (C4324). The padding is intended.
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
class engine {
 public:
  explicit engine(const options& o) : opts_(o), pool_(o.threads) {
    // The mode goes into the options, which every library entry point
    // here takes; the parser makes --keyed and --derive-key exclusive. The
    // mode copies the key's 32 bytes and the context string.
    if (!opts_.key_file.empty()) {
      opts_.io.mode = blake3pp::hash_mode::keyed(load_key(opts_.key_file));
    } else if (!opts_.derive_context.empty()) {
      opts_.io.mode = blake3pp::hash_mode::derive_key(opts_.derive_context);
    }
  }

  // The requested output of stdin or a file: out_len bytes from --seek
  // on. Both go through the library's pipeline when a pool exists -- a
  // file through the platform's async reader, stdin through the stream
  // driver, which fills one window on this thread while the pool hashes
  // the ones before it. Without a pool each is read into the plain
  // hasher. Either way the mode comes from the options.
  std::vector<std::byte> hash_output(const std::string& path,
                                     std::size_t out_len) {
    blake3pp::hasher h = blake3pp::make_hasher(opts_.io);
    const auto t0 = std::chrono::steady_clock::now();
    pipelined_ = path == "-" ? hash_stdin(h) : hash_path(h, path);
    wall_ = std::chrono::steady_clock::now() - t0;
    return output_of(h, opts_.seek, out_len);
  }

  // hash_output() as hex.
  std::string hash_hex(const std::string& path, std::size_t out_len) {
    return blake3pp::to_hex(hash_output(path, out_len));
  }

  // hash_hex() as the batch reports a file: the digest, or why there is
  // none.
  [[nodiscard]] result hash_result(const std::string& path,
                                   std::size_t out_len) {
    result r;
    try {
      r.hex = hash_hex(path, out_len);
    } catch (const std::system_error& e) {
      r.error = e.what();
      r.code = e.code();
    } catch (const std::exception& e) {
      r.error = e.what();
    }
    return r;
  }

  // The last file's wall clock, and whether it took the pipeline. --diag
  // reads both: a run on the sequential path has no driver and no
  // counters to read.
  [[nodiscard]] std::chrono::nanoseconds wall() const noexcept {
    return wall_;
  }
  [[nodiscard]] bool pipelined() const noexcept { return pipelined_; }
  // The context the batches shared, or nothing when no batch ran.
  [[nodiscard]] const blake3pp::async::io_context* batch_context()
      const noexcept {
    return ctx_ ? &*ctx_ : nullptr;
  }
  // What the last stdin run did, for the geometry --diag reads its
  // figures against. Zeroed unless a stream was hashed.
  [[nodiscard]] const blake3pp::stream_report& stream() const noexcept {
    return stream_;
  }

  // Whether hash_many() would do anything the per-file loop does not.
  // Standard input has no file to hand to a context, and one file needs
  // no arena shared with anything, unless --arena sets one: then a single
  // file reads through the context too, so the arena bounds its windows.
  // A batch takes every name as a path up front, so a name that is not
  // one leaves the files to the per-file loop, which reports that name
  // alone as unreadable. The context always asks for the OS's async
  // engine, so --no-async leaves the files to the per-file loop too.
  [[nodiscard]] bool can_batch(const std::vector<std::string>& files) const {
    return pool_.parallel() && opts_.io.engine == blake3pp::engine_mode::async &&
           files.size() > (opts_.arena_bytes != 0 ? 0u : 1u) &&
           std::none_of(files.begin(), files.end(),
                        [](const std::string& f) { return f == "-"; }) &&
           std::all_of(files.begin(), files.end(), is_path);
  }

  // Whether a batch of `entries` files whose digests take `hex_bytes` of
  // hex in all is as large as one may be. A traced run is one batch: its
  // window records name a file by its index within the batch.
  [[nodiscard]] bool batch_full(std::size_t entries,
                                std::size_t hex_bytes) const noexcept {
    if (opts_.io.trace != nullptr) {
      return false;
    }
    return entries >= batch_max_entries ||
           (entries >= batch_min_entries && hex_bytes >= batch_hex_bytes);
  }

  // Several files over one context, a bounded number in flight at a
  // time, each outcome reported as its file completes and in input order.
  //
  // The gain over calling hash_hex() per file is the arena. The blocking
  // path allocates windows * window_bytes per call, takes the page faults
  // of its first pass over it, and lets no two files overlap. Here one
  // allocation serves every batch of the run, faults in once, and several
  // files are in flight at once.
  //
  // A file that fails carries its message instead of a digest, so one bad
  // file does not end the run. report(index, result) says whether that
  // file passed; whether any did not is returned. A write to stdout that
  // throws ends the run instead: it is stopped, counted as a failure, and
  // left to main()'s check of stdout to report.
  template <class Report>
  bool run_batch(std::span<const std::string> files,
                 std::span<const std::size_t> out_lens, Report report) {
    blake3pp::async::io_context& ctx = context();
    const std::vector<std::filesystem::path> paths(files.begin(), files.end());
    std::vector<std::optional<result>> out(files.size());
    std::size_t next = 0;  // the next outcome to report
    bool failed = false;
    bool write_failed = false;
    // The tracer is a type the sender carries, so the two spellings are
    // two instantiations of the same call.
    const auto run = [&](auto tracer) {
      auto work = blake3pp::async::async_update_files(
          ctx, paths, pool_.scheduler(), {.io = opts_.io.io},
          [this](std::size_t) { return blake3pp::make_hasher(opts_.io); },
          [&](std::size_t i, blake3pp::hasher& h,
              const blake3pp::async::file_outcome& o) noexcept {
            out[i] = describe(o, h, opts_.seek, out_lens[i]);
            if (write_failed) {
              return;
            }
            try {
              for (; next < out.size() && out[next].has_value(); ++next) {
                if (!report(next, *out[next])) {
                  failed = true;
                }
                // Reported is done with: a long --length is megabytes of
                // hex per file.
                out[next].reset();
              }
            } catch (const std::system_error&) {
              write_failed = true;
              ctx.request_stop();
            }
          },
          tracer);
      // A stopped run returns an empty optional; only the write failure
      // stops one.
      blake3pp::async::sync_wait(ctx, std::move(work));
    };
    if (opts_.io.trace != nullptr) {
      run(blake3pp::buffer_tracer{opts_.io.trace});
    } else {
      run(blake3pp::null_tracer{});
    }
    return failed || write_failed;
  }

  // The batches behind the printing path: one line per file. True when a
  // file failed. A failed write to stdout ends the run after its batch.
  bool hash_many(const std::vector<std::string>& files, std::size_t out_len) {
    bool failed = false;
    const std::span<const std::string> all{files};
    const std::size_t hex = batch_hex_of(out_len);
    for (std::size_t begin = 0;
         begin < all.size() && std::ferror(stdout) == 0;) {
      std::size_t n = 1;
      std::size_t batch_hex = hex;
      while (begin + n < all.size() && !batch_full(n, batch_hex)) {
        ++n;
        batch_hex = std::min(batch_hex + hex, batch_hex_bytes);
      }
      const std::span<const std::string> batch = all.subspan(begin, n);
      if (run_batch(batch, std::vector<std::size_t>(n, out_len),
                    [&](std::size_t i, const result& r) {
                      return report_digest(batch[i], r, opts_.format);
                    })) {
        failed = true;
      }
      begin += n;
    }
    return failed;
  }

  // One batch behind --check: each file's digest taken to the length of
  // the hex it is compared against. Failures go into counts.
  void verify_many(std::span<const std::string> files,
                   std::span<const std::string> expected,
                   const check_policy& policy, check_counts& counts) {
    std::vector<std::size_t> out_lens(files.size());
    for (std::size_t i = 0; i < files.size(); ++i) {
      out_lens[i] = expected[i].size() / 2;
    }
    run_batch(files, out_lens, [&](std::size_t i, const result& r) {
      return report_check(files[i], expected[i], r, policy, counts);
    });
  }

  // One file outside a batch, reported through `report` (true when it
  // passed). Under --arena, with a pool and async reads, a path goes
  // through a one-file batch of the run's context, so the arena bounds it
  // too, and "-" is refused: standard input reads through --qd windows.
  // Otherwise hash_result(). True when the file failed. A failed write to
  // stdout throws from `report` on the plain path and ends the batch on
  // the other, where std::ferror(stdout) tells.
  template <class Report>
  bool hash_one(const std::string& name, std::size_t out_len, Report report) {
    if (opts_.arena_bytes != 0 && pool_.parallel() && opts_.io.engine == blake3pp::engine_mode::async) {
      if (name == "-") {
        result r;
        r.error = "--arena applies to files; standard input reads through "
                  "--qd windows";
        return !report(r);
      }
      if (is_path(name)) {
        const std::array<std::string, 1> one{name};
        const std::array<std::size_t, 1> len{out_len};
        return run_batch(one, len, [&](std::size_t, const result& r) {
          return report(r);
        });
      }
    }
    return !report(hash_result(name, out_len));
  }

 private:
  static result describe(const blake3pp::async::file_outcome& o,
                         blake3pp::hasher& h, std::uint64_t seek,
                         std::size_t out_len) noexcept {
    result r;
    try {
      if (o.ok()) {
        r.hex = blake3pp::to_hex(output_of(h, seek, out_len));
      } else if (o.error) {
        r.error = o.error.message();
        r.code = o.error;
      } else if (o.stopped) {
        r.error = "cancelled";
      } else {
        std::rethrow_exception(o.exception);
      }
    } catch (const std::system_error& e) {
      r.error = e.what();
      r.code = e.code();
    } catch (const std::exception& e) {
      r.error = e.what();
    } catch (...) {
      r.error = "unknown failure";
    }
    return r;
  }

  // stdin into h: through the stream driver when there is a pool, read
  // on this thread when not. True when it took the pipeline.
  bool hash_stdin(blake3pp::hasher& h) {
    if (!pool_.parallel()) {
      read_stdin_into(h);
      return false;
    }
    // --qd reaches a stream as its window count: a stream has one
    // position and no device queue for a depth to set. Both defaults
    // are 4, so the default run is unchanged.
    stream_ = blake3pp::update_stream(
        h, blake3pp::standard_input(), pool_.scheduler(),
        {.window_bytes = opts_.io.window_bytes,
         .windows = opts_.io.queue_depth,
         .trace = opts_.io.trace});
    return true;
  }

  // A file into h, the same way. True when it took the pipeline.
  bool hash_path(blake3pp::hasher& h, const std::string& path) {
    if (pool_.parallel() && b3tool::worth_a_pool(path)) {
      blake3pp::update_file(h, path, pool_.scheduler(), opts_.io);
      return true;
    }
    blake3pp::update_file(h, path, opts_.io);
    return false;
  }

  // The sequential path's read of stdin, through the library's stream
  // reader. It retries a read interrupted by a signal (EINTR), waits out
  // a descriptor handed over non-blocking (EAGAIN), and on Windows bounds
  // its ask by what the pipe delivers. stdio's fread reports EINTR and
  // EAGAIN as errors, which would end the run with "Interrupted system
  // call" or "Resource temporarily unavailable".
  static void read_stdin_into(blake3pp::hasher& h) {
    blake3pp::detail::stream_reader reader{blake3pp::standard_input()};
    std::vector<std::byte> buf(b3tool::stream_buffer_bytes);
    for (;;) {
      const std::size_t bound = reader.read_bound();
      const std::size_t ask = bound == 0 ? buf.size() : std::min(buf.size(), bound);
      const blake3pp::detail::stream_reader::result r =
          reader.read_some(std::span{buf}.first(ask));
      if (r.eof) {
        return;
      }
      h.update(std::span{buf}.first(r.bytes));
    }
  }

  // The context every batch of the run shares, built on the first one.
  // An --arena the context could not take as asked -- fewer windows than
  // one file's reads, or more than the ceiling -- is said on stderr with
  // the arena it got.
  blake3pp::async::io_context& context() {
    if (!ctx_) {
      ctx_.emplace(blake3pp::async::io_context_options{
          .window_bytes = opts_.io.window_bytes,
          .queue_depth = opts_.io.queue_depth,
          .arena_bytes = opts_.arena_bytes,
          .io = opts_.io.io,
          .submit = opts_.io.submit,
          .windows_api = opts_.io.windows_api});
      const std::size_t window =
          blake3pp::detail::rounded_window_bytes(opts_.io.window_bytes);
      const std::size_t arena = window * ctx_->windows();
      if (opts_.arena_bytes != 0 &&
          arena / window != opts_.arena_bytes / window) {
        println(stderr,
                "blake3ppsum: --arena {} is {} window{} of {}; the arena is "
                "{} ({} windows)",
                b3tool::bytes_label(opts_.arena_bytes),
                opts_.arena_bytes / window,
                opts_.arena_bytes / window == 1 ? "" : "s",
                b3tool::bytes_label(window), b3tool::bytes_label(arena),
                ctx_->windows());
      }
    }
    return *ctx_;
  }

  options opts_;
  b3tool::compute_pool pool_;
  std::optional<blake3pp::async::io_context> ctx_;
  blake3pp::stream_report stream_{};
  std::chrono::nanoseconds wall_{};
  bool pipelined_ = false;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// --diag: what the run that just happened was limited by, from the
// counters it kept. One line of reading, four of figures, and, where the
// arena was the constraint, the default plan's arithmetic at this
// machine's thread count. The last line states what a plan would
// allocate; it predicts no rate.
void report_read_diagnosis(const blake3pp::diagnosis& r, unsigned threads,
                           unsigned hw_threads) {
  if (const auto why = undiagnosable(r, "blake3ppsum", "reads",
                                     "nothing to read -- the file went down the sequential "
                   "path, which has no driver to report");
      why) {
    println(stderr, "{}", *why);
    return;
  }
  println(stderr, "diagnosis: {}", reading_label(r));
  println(stderr, "  pool busy      {:5.1f}% of {} threads",
          100.0 * r.pool_busy, threads);
  println(stderr,
          "  arena          {} of {} windows in flight, {} each ({}), {} the "
          "queue depth of {}",
          r.windows_used, r.windows_planned,
          b3tool::bytes_label(r.window_bytes),
          b3tool::bytes_label(r.windows_planned * r.window_bytes),
          r.arena_is_depth ? "no wider than" : "wider than", r.depth);
  // The bytes outstanding at the device, as depth times window. A
  // device's rate depends on them: one four-drive PCIe 5 stripe reads
  // 38.8 GiB/s through the pipeline at the default 32 MiB outstanding
  // and 46.9 at 1 GiB. A device reading needs this figure beside it.
  println(stderr, "  in flight      {} x {} = {} outstanding at the device",
          r.device_depth, b3tool::bytes_label(r.window_bytes),
          b3tool::bytes_label(r.bytes_in_flight));
  // Where the engine holds fewer reads than the pipeline queued, the
  // device answered the engine's count, not the queue depth.
  if (r.device_depth < r.depth) {
    println(stderr,
            "                 (the queue depth is {}; this engine holds {} at "
            "a time, and each read waited {} for a slot)",
            r.depth, r.device_depth, service_label(r.mean_lane_wait));
  }
  println(stderr,
          "  device         {} per window over {} reads (min {}, {:.1f} of {} "
          "queued)",
          service_label(r.mean_service), r.transfers,
          service_label(r.min_service),
          r.device_queued * static_cast<double>(r.device_depth),
          r.device_depth);
  switch (r.label) {
    case blake3pp::bottleneck::hash:
      println(stderr,
              "  the pool was saturated: the hash is the constraint and I/O "
              "geometry will not move it.");
      break;
    case blake3pp::bottleneck::device:
      // Named at the geometry: a full queue is the device's answer at
      // the bytes this run kept outstanding, which is not its ceiling
      // (see the in-flight line above).
      println(stderr,
              "  the pool had a window whenever it wanted one and still did "
              "not saturate, and the device's queue was full at {} "
              "outstanding: it is the wall at this geometry.",
              b3tool::bytes_label(r.bytes_in_flight));
      break;
    case blake3pp::bottleneck::arena:
      println(stderr,
              "  the pool idled waiting for a window while the device was not "
              "queued.");
      break;
    case blake3pp::bottleneck::in_flight:
      println(stderr,
              "  the pool had windows to spare and the device served every "
              "read as if it were alone: what the run never had more of is "
              "the {} outstanding, which is the depth times the window.",
              b3tool::bytes_label(r.bytes_in_flight));
      break;
    case blake3pp::bottleneck::generator:
    case blake3pp::bottleneck::undecided:
      break;
  }
  if (r.label == blake3pp::bottleneck::arena ||
      r.second == blake3pp::bottleneck::arena) {
    // The default budget rule at this machine's thread count:
    // update_file() over a scheduler resolves it from
    // hardware_concurrency(), not from --threads. Printed only where it
    // would allocate more windows than this run had; otherwise the arena
    // line already says it.
    const std::size_t budget =
        blake3pp::detail::read_plan_budget_bytes(hw_threads, r.window_bytes);
    const std::size_t windows = budget / r.window_bytes;
    if (windows > r.windows_planned) {
      println(stderr,
              "  at {} hardware threads a {} window plans {} windows ({}).",
              hw_threads, b3tool::bytes_label(r.window_bytes), windows,
              b3tool::bytes_label(budget));
    }
  }
}

// Verifies the checksum lines of one list (see parse_check_line) of any
// digest length. Empty lines and lines starting with '#' are skipped, and
// one trailing carriage return is dropped from every line.
//
// The list is read one batch at a time (batch_full), and each batch is
// hashed before the next is read: with a compute pool and more than one
// file it goes through the run's context, as on the printing path.
// Malformed lines are reported as the list is read, so each prints
// before the results of the entries after it; --status leaves them out.
// A read error on the list, a list without one well-formed line, and
// under --ignore-missing a list none of whose files was verified, are
// reported and counted in bad_lists.
void run_check(engine& eng, b3cli::input_file& in, std::string_view list_name,
               const check_policy& policy, check_counts& counts) {
  const std::uint64_t verified_before = counts.verified;
  std::vector<std::string> names;
  std::vector<std::string> expected;
  std::size_t hex_bytes = 0;
  std::uint64_t listed = 0;
  // Verifies the entries read so far and clears them. False once stdout
  // has failed.
  const auto verify = [&] {
    if (eng.can_batch(names)) {
      eng.verify_many(names, expected, policy, counts);
    } else {
      // A failed read is the file's and the run goes on; a failed write
      // is stdout's, which ends the list and is left to main() to report.
      for (std::size_t i = 0; i < names.size() && std::ferror(stdout) == 0;
           ++i) {
        try {
          eng.hash_one(names[i], expected[i].size() / 2, [&](const result& r) {
            return report_check(names[i], expected[i], r, policy, counts);
          });
        } catch (const std::system_error&) {
          break;
        }
      }
    }
    names.clear();
    expected.clear();
    hex_bytes = 0;
    return std::ferror(stdout) == 0;
  };

  // Under --zero a record ends at a NUL and is taken as it is: no carriage
  // return is dropped, and none starts a comment.
  const char delim = policy.zero ? '\0' : '\n';
  std::string line;
  for (std::uint64_t line_no = 1; in.read_record(line, delim); ++line_no) {
    const std::optional<std::string_view> entry =
        policy.zero ? (line.empty() ? std::nullopt
                                    : std::optional<std::string_view>{line})
                    : list_entry(line);
    if (!entry) {
      continue;
    }
    std::optional<check_line> parsed = parse_check_line(*entry);
    if (!parsed) {
      if (!policy.status) {
        println(stderr, "blake3ppsum: {}:{}: malformed line", list_name,
                line_no);
      }
      counts.malformed++;
      continue;
    }
    hex_bytes += parsed->hex.size();
    names.push_back(std::move(parsed->name));
    expected.push_back(std::move(parsed->hex));
    ++listed;
    if (eng.batch_full(names.size(), hex_bytes) && !verify()) {
      return;
    }
  }
  if (in.error()) {
    println(stderr, "blake3ppsum: {}: read error: {}", list_name,
            in.error().message());
    counts.bad_lists++;
  } else if (listed == 0) {
    println(stderr, "blake3ppsum: {}: no properly formatted checksum lines found",
            list_name);
    counts.bad_lists++;
  }
  if (!verify()) {
    return;
  }
  if (policy.ignore_missing && listed != 0 &&
      counts.verified == verified_before) {
    println(stderr, "blake3ppsum: {}: no file was verified", list_name);
    counts.bad_lists++;
  }
}

// --check over every list: each list's verdicts, then the closing
// summary, which --status leaves out. True when anything failed.
bool run_checks(engine& eng, const std::vector<std::string>& lists,
                const check_policy& policy) {
  check_counts counts;
  for (const auto& f : lists) {
    // A list whose output could not be written ended early; the next one
    // would only fail the same way.
    if (std::ferror(stdout) != 0) {
      break;
    }
    // Binary, as standard input is: the parser drops the carriage return
    // of a CRLF line itself, on every platform.
    b3cli::input_file in;  // standard input until a path is opened
    if (f != "-" && !in.open(f)) {
      println(stderr, "blake3ppsum: {}: cannot open: {}", f,
              in.error().message());
      counts.bad_lists++;
      continue;
    }
    run_check(eng, in, f, policy, counts);
  }
  if (policy.status) {
    return counts.failed();
  }
  if (counts.malformed > 0) {
    println(stderr, "blake3ppsum: WARNING: {} {} improperly formatted",
            counts.malformed, counts.malformed == 1 ? "line is" : "lines are");
  }
  if (counts.unreadable > 0) {
    println(stderr, "blake3ppsum: WARNING: {} listed {} could not be read",
            counts.unreadable, counts.unreadable == 1 ? "file" : "files");
  }
  if (counts.mismatched > 0) {
    println(stderr, "blake3ppsum: WARNING: {} computed {} did NOT match",
            counts.mismatched,
            counts.mismatched == 1 ? "checksum" : "checksums");
  }
  return counts.failed();
}

// The printing mode: one digest line per file, in input order. True when
// a file failed or stdout did.
bool run_digests(engine& eng, const std::vector<std::string>& files,
                 std::size_t out_len, const line_format& format) {
  if (eng.can_batch(files)) {
    // Several files over one context: one arena, several in flight,
    // lines printed as files complete, in input order.
    return eng.hash_many(files, out_len);
  }
  bool failed = false;
  for (const auto& f : files) {
    // A failed write is stdout's, not the file's: main() reports it.
    try {
      if (eng.hash_one(f, out_len, [&](const result& r) {
            return report_digest(f, r, format);
          })) {
        failed = true;
      }
    } catch (const std::system_error&) {
      failed = true;
      break;
    }
    if (std::ferror(stdout) != 0) {
      failed = true;
      break;
    }
  }
  return failed;
}

// --files-from and --files0-from: the names a list holds, hashed and
// printed as FILE operands are, one batch at a time (batch_full) so that
// a list of any length runs in bounded memory; a traced run is one batch,
// whatever the list's length. A record ends at `delim`.
// A newline list drops one trailing carriage return from each name, so a
// CRLF list reads on every platform, and skips empty lines; in a NUL list
// an empty record is an error for that entry. "-" names standard input,
// except where `dash_refusal` says why it cannot: standard input holds
// the list or the key, or --arena is set.
// True when an entry failed, the list could not be read or stdout failed.
bool run_list(engine& eng, b3cli::input_file& in, std::string_view list_name,
              char delim, std::string_view dash_refusal, std::size_t out_len,
              const line_format& format) {
  bool failed = false;
  std::vector<std::string> names;
  std::size_t hex_bytes = 0;
  // Hashes the names read so far and clears them. False once stdout has
  // failed.
  const auto flush = [&] {
    if (run_digests(eng, names, out_len, format)) {
      failed = true;
    }
    names.clear();
    hex_bytes = 0;
    return std::ferror(stdout) == 0;
  };
  std::string name;
  for (std::uint64_t record = 1; in.read_record(name, delim); ++record) {
    if (delim == '\n') {
      if (name.ends_with('\r')) {
        name.pop_back();
      }
      if (name.empty()) {
        continue;
      }
    } else if (name.empty()) {
      println(stderr, "blake3ppsum: {}:{}: empty file name", list_name, record);
      failed = true;
      continue;
    }
    if (name == "-" && !dash_refusal.empty()) {
      println(stderr, "blake3ppsum: {}:{}: '-' cannot be read: {}", list_name,
              record, dash_refusal);
      failed = true;
      continue;
    }
    names.push_back(std::move(name));
    hex_bytes = std::min(hex_bytes + batch_hex_of(out_len), batch_hex_bytes);
    if (eng.batch_full(names.size(), hex_bytes) && !flush()) {
      return true;
    }
  }
  if (in.error()) {
    println(stderr, "blake3ppsum: {}: read error: {}", list_name,
            in.error().message());
    failed = true;
  }
  return !flush() || failed;
}

// -v: the settings the run took effect with, on stderr. First the kernel
// the hasher selected and the pool. Then, for one input, the path it took,
// the read rung it engaged (from the run's driver_stats, in `stats`) and
// the plan it read through (probe_file_io: the window, the read depth the
// plan asked for, which a synchronous rung serves one at a time, and the
// windows), or a stream's own geometry, or under --arena the context it
// read through; for several inputs, the context their batches shared. A
// batch's read rung is each file's own and is not reported.
void report_settings(const engine& eng, const options& o,
                     const blake3pp::trace_buffer* stats, bool single) {
  println(stderr, "blake3ppsum: kernel {} (--arch {}), {} thread{}",
          blake3pp::to_string(blake3pp::make_hasher(o.io).selected_arch()),
          blake3pp::to_string(o.io.a), o.threads, o.threads == 1 ? "" : "s");
  if (single && eng.batch_context() == nullptr) {
    const std::string& name = o.files.front();
    if (name == "-") {
      if (eng.pipelined()) {
        println(stderr, "blake3ppsum: -: stream, {} windows, {} of them",
                b3tool::bytes_label(eng.stream().window_bytes),
                eng.stream().windows_planned);
      } else {
        println(stderr, "blake3ppsum: -: read on this thread");
      }
      return;
    }
    std::error_code ec;
    const blake3pp::file_io_probe plan =
        blake3pp::probe_file_io(name, ec, o.io);
    if (ec) {
      return;
    }
    const std::string_view rung =
        stats != nullptr ? blake3pp::read_backend(stats->driver())
                         : std::string_view{};
    println(stderr, "blake3ppsum: {}: {}, {}, {} windows, planned read depth {}{}",
            name, eng.pipelined() ? "pipelined" : "sequential",
            rung.empty() ? std::string_view{"read rung not recorded"} : rung,
            b3tool::bytes_label(plan.window_bytes), plan.reads_in_flight,
            eng.pipelined()
                ? std::format(", {} window{} planned", plan.windows,
                              plan.windows == 1 ? "" : "s")
                : std::string{});
    return;
  }
  const blake3pp::async::io_context* ctx = eng.batch_context();
  if (ctx == nullptr) {
    println(stderr, "blake3ppsum: files hashed one at a time");
    return;
  }
  const std::size_t window =
      blake3pp::detail::rounded_window_bytes(ctx->options().window_bytes);
  const std::string arena = std::format(
      "{} windows of {} ({}), planned read depth {} per file", ctx->windows(),
      b3tool::bytes_label(window), b3tool::bytes_label(window * ctx->windows()),
      blake3pp::detail::clamp_queue_depth(ctx->options().queue_depth));
  if (single) {
    // One file under --arena: the context's arena, and the rung its read
    // engaged.
    const std::string_view rung =
        stats != nullptr ? blake3pp::read_backend(stats->driver())
                         : std::string_view{};
    println(stderr, "blake3ppsum: {}: through one context, {}, {}",
            o.files.front(),
            rung.empty() ? std::string_view{"read rung not recorded"} : rung,
            arena);
    return;
  }
  println(stderr,
          "blake3ppsum: batched over one context: {}; the read rung is each "
          "file's own and is not reported",
          arena);
}

// --raw: the one input's output bytes, unencoded. True when it failed;
// a failed write to stdout is left to main() to report.
bool run_raw(engine& eng, const std::string& file, std::size_t out_len) {
  std::vector<std::byte> out;
  try {
    out = eng.hash_output(file, out_len);
  } catch (const std::exception& e) {
    println(stderr, "blake3ppsum: {}: {}", file, e.what());
    return true;
  }
  return std::fwrite(out.data(), 1, out.size(), stdout) != out.size();
}

int run_main(int argc, char** argv) {
  b3tool::tool_startup();
  options o;
  constexpr std::size_t mib = std::size_t{1} << 20;
  bool no_direct = false;
  bool no_async = false;
  bool inline_submit = false;
  bool no_ioring = false;

  CLI::App app{
      "Print or check BLAKE3 checksums.\n"
      "With no FILE, or FILE of '-', read standard input."};
  app.set_version_flag("--version",
                       [] { return b3tool::version_text("blake3ppsum"); });

  auto* check_opt = app.add_flag("-c,--check", o.check, "read checksum lines from FILEs and verify them");
  app.add_flag("--quiet", o.policy.quiet, "with --check: print no line for a file that verified")->needs(check_opt);
  app.add_flag("--status", o.policy.status, "with --check: print no verdicts or warnings; the exit status says whether everything verified")->needs(check_opt);
  app.add_flag("--ignore-missing", o.policy.ignore_missing, "with --check: skip listed files that do not exist; a list with no file verified fails")->needs(check_opt);
  auto* keyed = app.add_option("--keyed", o.key_file, "keyed (MAC) mode; FILE holds the 32-byte key as raw bytes or 64 hex chars ('-' reads it from stdin)");
  auto* derive = app.add_option("--derive-key", o.derive_context, "key-derivation mode with this context string");
  keyed->excludes(derive);
  derive->excludes(keyed);

  app.add_option("--length", o.out_len, "output length in bytes (extended output)")
      ->check(CLI::Range(std::size_t{1}, mib))
      ->capture_default_str();
  app.add_option("--seek", o.seek, "start the output at this byte of the extended output")
      ->excludes(check_opt);
  app.add_flag("--no-names", o.format.no_names, "print the digest alone, without the file name")
      ->excludes(check_opt);
  auto* raw_opt = app.add_flag("--raw", o.raw, "write the output bytes unencoded instead of hex; one input only")
      ->excludes(check_opt);
  auto* from_opt = app.add_option("--files-from", o.files_from, "hash the files FILE names, one per line ('-' reads the list from standard input)")
      ->excludes(check_opt)->excludes(raw_opt);
  app.add_option("--files0-from", o.files0_from, "hash the files FILE names, each ended by a NUL ('-' reads the list from standard input)")
      ->excludes(check_opt)->excludes(raw_opt)->excludes(from_opt);
  app.add_flag("-z,--zero", o.format.zero, "end each output line with a NUL instead of a newline and write names unescaped; with --check, read list records ended by a NUL")
      ->excludes(raw_opt);

  app.add_option("--arch", o.io.a, "pin a SIMD variant")
      ->transform(b3tool::arch_transformer())
      ->default_str("auto");

  app.add_option("--threads", o.threads, "compute threads (1 = sequential; default: all)")
      ->check(b3tool::at_least_one_thread)
      ->default_str(b3tool::threads_default_str());

  app.add_option("--window", o.io.window_bytes, "I/O window size in MiB")
      ->transform(b3tool::mib_to_bytes)
      ->default_str(std::to_string(o.io.window_bytes / mib));

  auto* arena_opt = app.add_option("--arena", o.arena_bytes, "window memory, in MiB, shared by the files read at once (default: 128 MiB); at least --qd windows of --window bytes")
      ->transform(b3tool::mib_to_bytes)
      ->excludes(raw_opt);
  app.add_option("--qd", o.io.queue_depth, "I/O queue depth (the reader clamps it to its range)")
      ->capture_default_str();

  app.add_flag("--no-direct", no_direct, "keep the OS page cache (no O_DIRECT)");
  auto* no_async_opt = app.add_flag("--no-async", no_async, std::format("read synchronously ({})", b3tool::no_async_note()));
  app.add_flag("--inline-submit", inline_submit, "issue reads inline in the submitting thread, not on io_uring's workers");
  app.add_flag("--no-ioring", no_ioring, "Windows: read through the completion port instead of the I/O ring");
  auto* trace_opt = app.add_option("--trace", o.trace_path, "record per-window timing and write it as Chrome trace JSON to PATH (open in ui.perfetto.dev)");
  app.add_flag("--trace-agents", o.trace_agents, "with --trace: also record each pool agent's part of every window")->needs(trace_opt);
  app.add_flag("-v,--verbose", o.verbose, "report on stderr the settings the run took effect with: the kernel, the threads, and for one input its path, read rung and plan");
  auto* diag_opt = app.add_flag("--diag", o.diag, "report on stderr which side limited the run (the hash, the device, or the window arena between them); one FILE or '-', on the pipelined path");
  // A file under --arena reads through a context, which needs the async
  // engine and is not the run --diag describes.
  arena_opt->excludes(no_async_opt)->excludes(diag_opt);
  app.add_option("files", o.files, "files to hash (or checksum lists)");

  // CLI11 exits with a code of its own per error type; a wrong invocation
  // exits exit_usage like every other, and --help and --version exit 0.
  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& e) {
    return app.exit(e) == 0 ? 0 : b3tool::exit_usage;
  }

  o.io.io = no_direct ? blake3pp::io_mode::buffered : blake3pp::io_mode::direct;
  o.io.engine = no_async ? blake3pp::engine_mode::sync : blake3pp::engine_mode::async;
  o.io.submit = inline_submit ? blake3pp::submit_mode::immediate : blake3pp::submit_mode::offload;
  o.io.windows_api = no_ioring ? blake3pp::windows_engine::iocp : blake3pp::windows_engine::ioring;
  if (!blake3pp::is_available(o.io.a)) {
    println(stderr, "blake3ppsum: arch '{}' not available on this machine (auto -> {})", blake3pp::to_string(o.io.a), blake3pp::to_string(blake3pp::best_available()));
    return b3tool::exit_usage;
  }

  // With the key on standard input, no data may come from there: an
  // implicit "-" (no FILE operand and no list) or an explicit one. A
  // list's own "-" entries are refused as they are read.
  const bool from_list = !o.files_from.empty() || !o.files0_from.empty();
  if (o.key_file == "-" && ((o.files.empty() && !from_list) ||
                            std::find(o.files.begin(), o.files.end(), "-") != o.files.end())) {
    println(stderr, "blake3ppsum: with the key on stdin, data must come from files");
    return b3tool::exit_usage;
  }

  // BLAKE3's output is at most 2^64 - 1 bytes.
  if (o.seek > std::numeric_limits<std::uint64_t>::max() - o.out_len) {
    println(stderr, "blake3ppsum: --seek {} with --length {} runs past the "
            "end of BLAKE3's output", o.seek, o.out_len);
    return b3tool::exit_usage;
  }
  // Data from standard input does not read through the context: an
  // implicit "-" (no operand and no list) or an explicit one is refused;
  // a list's "-" entry is refused as the list is read. Under --check
  // standard input holds a list, whose files may read through the
  // context.
  if (o.arena_bytes != 0 && !o.check && o.files_from.empty() &&
      o.files0_from.empty() &&
      (o.files.empty() ||
       std::find(o.files.begin(), o.files.end(), "-") != o.files.end())) {
    println(stderr, "blake3ppsum: --arena applies to files; standard input "
            "reads through --qd windows");
    return b3tool::exit_usage;
  }
  if (o.raw && o.files.size() > 1) {
    println(stderr, "blake3ppsum: --raw takes one input");
    return b3tool::exit_usage;
  }
  o.policy.zero = o.format.zero;
  const std::string& list_path = !o.files_from.empty() ? o.files_from : o.files0_from;
  if (from_list && !o.files.empty()) {
    println(stderr, "blake3ppsum: --files-from and --files0-from take no FILE operands");
    return b3tool::exit_usage;
  }
  if (from_list && list_path == "-" && o.key_file == "-") {
    println(stderr, "blake3ppsum: with the key on stdin, the list must come from a file");
    return b3tool::exit_usage;
  }
  // Opened before any work starts, so a list that is not there is a usage
  // error. Binary, as standard input is: a newline list drops the carriage
  // return of a CRLF line itself, on every platform.
  b3cli::input_file list_in;  // standard input until a path is opened
  if (from_list && list_path != "-" && !list_in.open(list_path)) {
    println(stderr, "blake3ppsum: {}: cannot open: {}", list_path,
            list_in.error().message());
    return b3tool::exit_usage;
  }

  // --diag reads the counters of one run. A batch or a checksum list
  // would sum several runs into one record, so the combination is a
  // usage error.
  if (o.diag && (o.check || from_list || o.files.size() > 1)) {
    println(stderr,
            "blake3ppsum: --diag describes one run: give at most one FILE, "
            "and not --check or a list of files");
    return b3tool::exit_usage;
  }

  bool failed = false;
  try {
    // Trace storage is sized up front: one record per window of each
    // input, with a spare for the short first window. Standard input
    // redirected from a file is sized by fstat; a pipe, and every list
    // under --check, gets unsized_trace_windows. Records past the storage
    // are counted as dropped. The buffer outlives the engine, whose
    // operations record into it.
    std::vector<blake3pp::window_record> window_records;
    std::vector<blake3pp::agent_record> agent_records;
    std::optional<blake3pp::trace_buffer> trace;
    // --diag needs no per-window storage: every figure it reads is in
    // driver_stats, which a buffer with an empty window span still
    // collects, at a few clock reads per window and two per agent and no
    // allocation.
    // -v reads the engaged rung from the same counters, on a run of one
    // input: a buffer on a batch would make it one batch.
    const bool single = !o.check && !from_list && o.files.size() <= 1;
    if ((o.diag || (o.verbose && single)) && o.trace_path.empty()) {
      trace.emplace(std::span<blake3pp::window_record>{});
      o.io.trace = &*trace;
    }
    if (o.files.empty() && !from_list) {
      o.files.emplace_back("-");
    }
    if (!o.trace_path.empty()) {
      // A list of files is unsized, like a --check list: its files are
      // named only as it is read.
      std::uint64_t windows = from_list ? unsized_trace_windows : 0;
      for (const auto& f : o.files) {
        std::optional<std::uint64_t> size;
        if (o.check) {
          // The list's files are named only as it is read.
        } else if (f == "-") {
          size = stdin_file_size();
        } else {
          // A FIFO or device named on the command line has no size;
          // a path that is not there reads nothing.
          std::error_code ec;
          const std::uintmax_t n = std::filesystem::file_size(f, ec);
          if (!ec) {
            size = n;
          } else if (!std::filesystem::exists(f, ec)) {
            size = 0;
          }
        }
        const std::uint64_t file_windows =
            size ? b3tool::trace_windows(*size, o.io.window_bytes)
                 : unsized_trace_windows;
        windows += std::min(file_windows,
                            std::numeric_limits<std::uint64_t>::max() - windows);
      }
      window_records.resize(b3tool::trace_storage(windows));
      if (o.trace_agents) {
        agent_records.resize(b3tool::trace_storage(windows, o.threads));
      }
      trace.emplace(std::span{window_records}, std::span{agent_records});
      o.io.trace = &*trace;
    }
    engine eng(o);

    // Written on every way out of the run, --check included.
    const auto write_trace = [&] {
      if (trace && !o.trace_path.empty()) {
        if (b3tool::write_chrome_trace(o.trace_path, *trace, "blake3ppsum",
                                       o.threads)) {
          println(stderr,
                  "blake3ppsum: trace: {} window records{}{}, JSON to {}",
                  trace->windows().size(),
                  o.trace_agents
                      ? std::format(" and {} agent records",
                                    trace->agents().size())
                      : std::string{},
                  trace->dropped_windows() > 0
                      ? std::format(" ({} dropped)", trace->dropped_windows())
                      : std::string{},
                  o.trace_path);
        } else {
          println(stderr, "blake3ppsum: could not write {}", o.trace_path);
          failed = true;
        }
      }
    };

    // The run itself. Past this point a failure is the work's, not the
    // invocation's: it exits 1, and the trace is written either way.
    try {
      const std::string_view dash_refusal =
          list_path == "-"     ? "standard input holds the list"
          : o.key_file == "-"  ? "standard input holds the key"
          : o.arena_bytes != 0 ? "--arena applies to files"
                               : "";
      if (o.check       ? run_checks(eng, o.files, o.policy)
          : o.raw       ? run_raw(eng, o.files.front(), o.out_len)
          : from_list   ? run_list(eng, list_in, list_path,
                                   o.files_from.empty() ? '\0' : '\n',
                                   dash_refusal, o.out_len, o.format)
                        : run_digests(eng, o.files, o.out_len, o.format)) {
        failed = true;
      }
      if (!o.check) {
        if (o.diag) {
          const unsigned hw_threads = b3tool::default_threads();
          std::size_t window = 0;
          unsigned windows = 0;
          if (o.files.front() == "-") {
            // The stream's geometry as the run settled it. A stream fills one
            // window at a time, so the device side of the diagnosis is the
            // stream itself.
            window = eng.stream().window_bytes;
            windows = eng.stream().windows_planned;
          } else {
            // The plan update_file() made, which probe_file_io() reports:
            // the arena figure is read against its window count.
            std::error_code probe_ec;
            const blake3pp::file_io_probe probe =
                blake3pp::probe_file_io(o.files.front(), probe_ec, o.io);
            window = probe.window_bytes;
            windows = probe.windows;
          }
          report_read_diagnosis(
              eng.pipelined()
                  ? blake3pp::diagnose_read(trace->driver(), eng.wall(),
                                            o.threads, windows, window)
                  : blake3pp::diagnosis{},
              o.threads, hw_threads);
          if (o.files.front() == "-" && eng.pipelined()) {
            // What the diagnosis cannot show about a stream run: how the
            // windows ended, the pipe buffer the OS granted, and what the
            // reader did before each read.
            for (const auto& line : b3tool::stream_lines(eng.stream())) {
              println(stderr, "{}", line);
            }
          }
        }
      }
      if (o.verbose) {
        report_settings(eng, o, trace ? &*trace : nullptr, single);
      }
    } catch (const std::exception& e) {
      println(stderr, "blake3ppsum: {}", e.what());
      failed = true;
    }
    write_trace();
  } catch (const std::exception& e) {
    println(stderr, "blake3ppsum: {}", e.what());
    return b3tool::exit_usage;
  }

  return failed ? b3tool::exit_failure : 0;
}

}  // namespace

// The digest lines go out through a buffered stdout, so a write into a
// pipe whose reader has gone (with SIGPIPE ignored, and on Windows, which
// has no SIGPIPE) fails at a flush, and the flush at exit is silent.
// Flushing here and checking the stream's error state turns that into a
// failed run on every path.
int main(int argc, char** argv) {
  const int rc = run_main(argc, argv);
  errno = 0;
  if (std::fflush(stdout) != 0 || std::ferror(stdout) != 0) {
    const int e = errno;
    println(stderr, "blake3ppsum: write error on standard output{}{}",
            e != 0 ? ": " : "", e != 0 ? std::generic_category().message(e) : "");
    return rc == 0 ? b3tool::exit_failure : rc;
  }
  return rc;
}
