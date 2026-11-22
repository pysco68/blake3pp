#pragma once

// A file, or standard input, read through C stdio so that a failed read
// is reported as one; a std::istream reports a read error as the end of
// the input. Records ended by a delimiter, for the lists blake3ppsum
// reads, and chunks of bytes, for the file blake3ppgen --verify compares.

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>

namespace b3cli {

class input_file {
 public:
  // Standard input, which is never closed.
  input_file() noexcept = default;
  input_file(const input_file&) = delete;
  input_file& operator=(const input_file&) = delete;
  ~input_file() {
    if (owned_ != nullptr) {
      std::fclose(owned_);
    }
  }

  // Reads `path`, binary, instead of standard input. False, with error()
  // set, when it cannot be opened, or on Windows when the name does not
  // convert to a path.
  [[nodiscard]] bool open(const std::string& path) noexcept {
    std::filesystem::path native;
    try {
      native = std::filesystem::path(path);
    } catch (...) {
      ec_ = std::make_error_code(std::errc::invalid_argument);
      return false;
    }
    // The Microsoft CRT deprecates fopen and _wfopen in favour of fopen_s
    // and _wfopen_s, which open without sharing; the sharing open is the
    // call meant here. On Windows the path's narrow form is the ANSI code
    // page's, which cannot name every file, so the wide one is opened.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
#if defined(_WIN32)
    owned_ = ::_wfopen(native.c_str(), L"rb");
#else
    owned_ = std::fopen(native.c_str(), "rb");
#endif
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif
    if (owned_ == nullptr) {
      ec_ = std::error_code(errno != 0 ? errno : EIO, std::generic_category());
      return false;
    }
    f_ = owned_;
    return true;
  }

  // One record into `out`, without its `delim`; a last record with no
  // delimiter counts. False at the end of the input or on a read error,
  // which error() tells apart; a record cut short by the error is
  // dropped.
  [[nodiscard]] bool read_record(std::string& out, char delim) {
    out.clear();
    for (;;) {
      const int c = std::getc(f_);
      if (c == EOF) {
        note_error();
        return !ec_ && !out.empty();
      }
      if (c == delim) {
        return true;
      }
      out.push_back(static_cast<char>(c));
    }
  }

  // Up to out.size() bytes into `out`, returning how many. Fewer than
  // asked is the end of the input or a read error, which error() tells
  // apart.
  [[nodiscard]] std::size_t read(std::span<std::byte> out) noexcept {
    const std::size_t n = std::fread(out.data(), 1, out.size(), f_);
    if (n < out.size()) {
      note_error();
    }
    return n;
  }

  // The error of the open or of the first read that fell short; none
  // otherwise.
  [[nodiscard]] std::error_code error() const noexcept { return ec_; }

 private:
  void note_error() noexcept {
    if (!ec_ && std::ferror(f_) != 0) {
      ec_ = std::error_code(errno != 0 ? errno : EIO, std::generic_category());
    }
  }

  std::FILE* f_ = stdin;
  std::FILE* owned_ = nullptr;
  std::error_code ec_;
};

}  // namespace b3cli
