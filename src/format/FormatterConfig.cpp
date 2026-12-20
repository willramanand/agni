#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "format/Formatter.hpp"
#include "platform/Files.hpp"
#include "toml_include.hpp"

namespace Agni {
namespace fs = std::filesystem;

std::expected<std::string, FormatError> DisplayFormatPath(
    const fs::path& path) {
#ifdef _WIN32
  const std::wstring& wide = path.native();
  if (wide.empty()) {
    return std::string();
  }
  for (size_t i = 0; i < wide.size(); ++i) {
    const wchar_t c = wide[i];
    if (c >= 0xd800 && c <= 0xdbff) {
      if (i + 1 >= wide.size() || wide[i + 1] < 0xdc00 ||
          wide[i + 1] > 0xdfff) {
        return std::unexpected(FormatError(
            "FMT0002",
            "No mapping for the Unicode character exists in the target "
            "multi-byte code page."));
      }
      ++i;
    } else if (c >= 0xdc00 && c <= 0xdfff) {
      return std::unexpected(FormatError(
          "FMT0002",
          "No mapping for the Unicode character exists in the target "
          "multi-byte code page."));
    }
  }
  const UINT codepage = AreFileApisANSI() ? GetACP() : GetOEMCP();
  const bool is_utf8 = codepage == CP_UTF8;
  const DWORD flags = is_utf8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
  BOOL unmapped = FALSE;
  BOOL* used_default = is_utf8 ? nullptr : &unmapped;
  const int size = WideCharToMultiByte(codepage, flags, wide.data(),
                                       static_cast<int>(wide.size()), nullptr,
                                       0, nullptr, used_default);
  if (size <= 0 || unmapped) {
    return std::unexpected(FormatError(
        "FMT0002",
        "No mapping for the Unicode character exists in the target multi-byte "
        "code page."));
  }
  std::string out(static_cast<size_t>(size), '\0');
  const int written =
      WideCharToMultiByte(codepage, flags, wide.data(),
                          static_cast<int>(wide.size()), out.data(), size,
                          nullptr, used_default);
  if (written <= 0 || unmapped) {
    return std::unexpected(FormatError(
        "FMT0002",
        "No mapping for the Unicode character exists in the target multi-byte "
        "code page."));
  }
  return out;
#else
  return path.string();
#endif
}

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
    const bool is_file = fs::is_regular_file(result.path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory &&
        ec != std::errc::not_a_directory) {
      return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    if (!is_file) {
      const auto path_text = DisplayFormatPath(result.path);
      if (!path_text) {
        return std::unexpected(path_text.error());
      }
      return std::unexpected(
          FormatError("FMT0001", "missing formatter configuration: " +
                                     *path_text));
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
        const bool is_file = fs::is_regular_file(candidate, ec);
        if (ec && ec != std::errc::no_such_file_or_directory &&
            ec != std::errc::not_a_directory) {
          return std::unexpected(FormatError("FMT0002", ec.message()));
        }
        if (!is_file) {
          const auto path_text = DisplayFormatPath(candidate);
          if (!path_text) {
            return std::unexpected(path_text.error());
          }
          return std::unexpected(FormatError(
              "FMT0001",
              "formatter configuration is not a file: " + *path_text));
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
  const auto path_text = DisplayFormatPath(result.path);
  if (!path_text) {
    return std::unexpected(path_text.error());
  }
  // Bounded by the bytes read, not the stat size (a /proc-style file reports
  // 0).
  const auto input = ReadBounded(result.path, 65536);
  if (input.status == BoundedRead::kTooLarge) {
    return std::unexpected(FormatError(
        "FMT0001", "formatter configuration exceeds 64 KiB: " + *path_text));
  }
  if (input.status != BoundedRead::kOk) {
    return std::unexpected(FormatError(
        "FMT0001", "cannot read formatter configuration: " + *path_text));
  }
  auto parsed = TryParseToml(input.text, *path_text);
  if (!parsed) {
    return std::unexpected(FormatError(
        "FMT0001", "invalid formatter TOML: " + parsed.error().description));
  }
  const toml::table& table = *parsed;
  for (const auto& [key, value] : table) {
    const std::string name{key.str()};
    auto invalid = [&]() {
      return std::unexpected(FormatError(
          "FMT0001",
          "invalid formatter setting '" + name + "' in " + *path_text));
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
      return std::unexpected(FormatError(
          "FMT0001",
          "unknown formatter setting '" + name + "' in " + *path_text));
    }
  }
  return result;
}
}  // namespace Agni
