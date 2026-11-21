#pragma once

// Temporary files for the tests: the per-process part of their names, so
// suites that ctest runs in parallel never share a file, and the two
// fixtures built on it.
//
// The pid keeps concurrent processes apart even where random_device
// returns the same value every time, as libstdc++'s does on a CPU whose
// RDSEED reports success with a zero (AMD-SB-7055). random_device keeps
// them apart where the pid is fixed, as it is under Emscripten.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <random>
#include <span>
#include <string>
#include <system_error>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace b3test {

[[nodiscard]] inline const std::string& process_salt() {
  static const std::string salt = [] {
#if defined(_WIN32)
    const auto pid = ::_getpid();
#else
    const auto pid = ::getpid();
#endif
    return std::to_string(pid) + "_" + std::to_string(std::random_device{}());
  }();
  return salt;
}

// A fresh name in the temporary directory, unique within the process.
[[nodiscard]] inline std::filesystem::path next_temp_path() {
  static std::atomic<unsigned> counter{0};
  return std::filesystem::temp_directory_path() /
         ("blake3pp_test_" + process_salt() + "_" +
          std::to_string(counter.fetch_add(1)));
}

// A path in the temporary directory with nothing there yet, removed with
// the object if something was created at it.
class temp_path {
 public:
  temp_path() : path(next_temp_path()) {}
  ~temp_path() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
  temp_path(const temp_path&) = delete;
  temp_path& operator=(const temp_path&) = delete;

  const std::filesystem::path path;
};

// A file in the temporary directory holding `content`, removed with the
// object.
class temp_file {
 public:
  explicit temp_file(std::span<const std::byte> content)
      : path(next_temp_path()) {
    // ostream::write wants char, so the bytes are converted rather than
    // reinterpreted: one transform and one bulk write.
    std::string chars(content.size(), '\0');
    std::ranges::transform(content, chars.begin(),
                           [](std::byte b) { return static_cast<char>(b); });
    std::ofstream out(path, std::ios::binary);
    out.write(chars.data(), static_cast<std::streamsize>(chars.size()));
  }
  ~temp_file() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
  temp_file(const temp_file&) = delete;
  temp_file& operator=(const temp_file&) = delete;

  const std::filesystem::path path;
};

}  // namespace b3test
