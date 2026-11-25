#pragma once

// The checksum-list format blake3ppsum writes and --check reads: the GNU
// sha256sum and b3sum line, with its filename escaping. Parsing and
// formatting only; reading files and reporting verdicts are sum.cpp's.

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace b3cli {

// A name as a digest line writes it, in the GNU sha256sum and b3sum form:
// a name holding a backslash, a newline or a carriage return has them
// written as "\\", "\n" and "\r", and the line starts with a backslash
// (prefix). Any other name is written unchanged with an empty prefix.
struct line_name {
  std::string_view prefix;
  std::string text;
};

[[nodiscard]] inline line_name escape_name(std::string_view name) {
  if (name.find_first_of("\\\n\r") == std::string_view::npos) {
    return {"", std::string{name}};
  }
  line_name out{"\\", {}};
  for (const char c : name) {
    switch (c) {
      case '\\': out.text += "\\\\"; break;
      case '\n': out.text += "\\n"; break;
      case '\r': out.text += "\\r"; break;
      default: out.text += c; break;
    }
  }
  return out;
}

// One checksum line in the GNU sha256sum and b3sum format: an optional
// leading backslash, the hex digest (all hex digits, even length), one
// space, then a space (text mode) or '*' (binary mode), then the name to
// the end of the line. On a line with the leading backslash the name is
// unescaped: "\\" is a backslash, "\n" a newline and "\r" a carriage
// return; any other escape is malformed. Nothing when the line is not in
// this format.
struct check_line {
  std::string hex;  // lowercase
  std::string name;
};

[[nodiscard]] inline std::optional<check_line> parse_check_line(std::string_view sv) {
  const bool escaped = sv.starts_with('\\');
  if (escaped) {
    sv.remove_prefix(1);
  }
  const std::size_t hex_end = sv.find(' ');
  if (hex_end == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view hex = sv.substr(0, hex_end);
  if (hex.size() < 2 || hex.size() % 2 != 0 ||
      !std::all_of(hex.begin(), hex.end(), [](char c) {
        return std::isxdigit(static_cast<unsigned char>(c)) != 0;
      })) {
    return std::nullopt;
  }
  std::string_view rest = sv.substr(hex_end + 1);
  if (rest.size() < 2 || (rest.front() != ' ' && rest.front() != '*')) {
    return std::nullopt;
  }
  rest.remove_prefix(1);
  check_line out;
  out.hex.reserve(hex.size());
  for (const char c : hex) {
    out.hex += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (!escaped) {
    out.name = rest;
    return out;
  }
  for (std::size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] != '\\') {
      out.name += rest[i];
      continue;
    }
    if (++i == rest.size()) {
      return std::nullopt;
    }
    switch (rest[i]) {
      case '\\': out.name += '\\'; break;
      case 'n': out.name += '\n'; break;
      case 'r': out.name += '\r'; break;
      default: return std::nullopt;
    }
  }
  return out;
}

// The checksum line a list's line holds, with one trailing carriage
// return dropped, so a CRLF list reads on every platform. Nothing for an
// empty line or a comment (a line starting with '#').
[[nodiscard]] inline std::optional<std::string_view> list_entry(
    std::string_view line) noexcept {
  if (line.ends_with('\r')) {
    line.remove_suffix(1);
  }
  if (line.empty() || line.starts_with('#')) {
    return std::nullopt;
  }
  return line;
}

}  // namespace b3cli
