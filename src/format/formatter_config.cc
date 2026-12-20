#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

#include "format/formatter.h"
#include "platform/files.h"
#ifndef TOML_EXCEPTIONS
#define TOML_EXCEPTIONS 0
#endif
#include "toml_include.hpp"

namespace crux {
namespace fs = std::filesystem;
std::expected<FormatConfiguration, FormatError> ReadFormatConfiguration(
    const fs::path& logical_file, const fs::path& explicit_config) {
  FormatConfiguration result;
  std::error_code ec;
  if (!explicit_config.empty()) {
    const auto abs = fs::absolute(explicit_config, ec);
    if (ec) {
      return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    result.path = abs.lexically_normal();
    if (!fs::is_regular_file(result.path, ec)) {
      return std::unexpected(FormatError("FMT0001",
                                         "missing formatter configuration: " +
                                             result.path.string()));
    }
  } else {
    const auto abs = fs::absolute(logical_file, ec);
    if (ec) {
      return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    auto directory = abs.lexically_normal().parent_path();
    for (;;) {
      const auto candidate = directory / "agni-fmt.toml";
      const bool exists = fs::exists(candidate, ec);
      if (ec) {
        return std::unexpected(FormatError("FMT0002", ec.message()));
      }
      if (exists) {
        if (!fs::is_regular_file(candidate, ec) || ec) {
          return std::unexpected(FormatError(
              "FMT0001",
              "formatter configuration is not a file: " + candidate.string()));
        }
        result.path = candidate;
        break;
      }
      const auto parent = directory.parent_path();
      if (parent == directory) {
        break;
      }
      directory = parent;
    }
  }
  if (result.path.empty()) {
    return result;
  }
  // Bounded by the bytes read, not the stat size (a /proc-style file reports
  // 0).
  const auto input = ReadBounded(result.path, 65536);
  if (input.status == BoundedRead::kTooLarge) {
    return std::unexpected(FormatError("FMT0001",
                                       "formatter configuration exceeds 64 KiB: " +
                                           result.path.string()));
  }
  if (input.status != BoundedRead::kOk) {
    return std::unexpected(FormatError("FMT0001",
                                       "cannot read formatter configuration: " +
                                           result.path.string()));
  }
  toml::parse_result parsed = toml::parse(input.text, result.path.string());
  if (!parsed) {
    return std::unexpected(
        FormatError("FMT0001", "invalid formatter TOML: " +
                                   std::string(parsed.error().description())));
  }
  const toml::table& table = parsed.table();
  for (const auto& [key, value] : table) {
    const std::string name{key.str()};
    auto invalid = [&]() {
      return std::unexpected(
          FormatError("FMT0001", "invalid formatter setting '" + name +
                                     "' in " + result.path.string()));
    };
    if (name == "indent_width" || name == "line_width") {
      const auto number = value.value<int64_t>();
      const int64_t minimum = name == "indent_width" ? 1 : 40;
      const int64_t maximum = name == "indent_width" ? 16 : 240;
      if (!value.is_integer() || !number || *number < minimum ||
          *number > maximum) {
        return invalid();
      }
      (name == "indent_width" ? result.options.indent_width
                              : result.options.line_width) =
          static_cast<size_t>(*number);
    } else if (name == "use_tabs") {
      const auto boolean = value.value<bool>();
      if (!value.is_boolean() || !boolean) {
        return invalid();
      }
      result.options.use_tabs = *boolean;
    } else if (name == "brace_style") {
      const auto text = value.value<std::string>();
      if (!text || (*text != "attached" && *text != "next_line")) {
        return invalid();
      }
      result.options.braces = *text == "attached" ? FormatOptions::kAttached
                                                  : FormatOptions::kNextLine;
    } else if (name == "wrap") {
      const auto text = value.value<std::string>();
      if (!text ||
          (*text != "width" && *text != "preserve" && *text != "always")) {
        return invalid();
      }
      result.options.wrapping = *text == "width"      ? FormatOptions::kWidth
                                : *text == "preserve" ? FormatOptions::kPreserve
                                                      : FormatOptions::kAlways;
    } else if (name == "trailing_commas") {
      const auto text = value.value<std::string>();
      if (!text || (*text != "preserve" && *text != "multiline")) {
        return invalid();
      }
      result.options.commas = *text == "preserve" ? FormatOptions::kKeep
                                                  : FormatOptions::kMultiline;
    } else if (name == "newline") {
      const auto text = value.value<std::string>();
      if (!text || (*text != "auto" && *text != "lf" && *text != "crlf")) {
        return invalid();
      }
      result.options.newline = *text == "auto" ? FormatOptions::kAuto
                               : *text == "lf" ? FormatOptions::kLf
                                               : FormatOptions::kCrlf;
    } else {
      return std::unexpected(
          FormatError("FMT0001", "unknown formatter setting '" + name +
                                     "' in " + result.path.string()));
    }
  }
  return result;
}
}  // namespace crux
