// Text positions, paths and URIs.
#include "lsp/Positions.hpp"

#include <array>
#include <climits>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Agni::lsp {
namespace {
int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}
}  // namespace
size_t SequenceLength(unsigned char lead) {
  if (lead < 0x80) {
    return 1;
  }
  if (lead >= 0xf0) {
    return 4;
  }
  if (lead >= 0xe0) {
    return 3;
  }
  return lead >= 0xc0 ? 2 : 1;
}
std::string LowerAscii(std::string text) {
  for (auto& c : text) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return text;
}
std::string FromU8(const std::u8string& text) {
  return {text.begin(), text.end()};
}
std::expected<std::string, std::string> TryPathString(const fs::path& path) {
#ifdef _WIN32
  const std::wstring& wide = path.native();
  if (wide.empty()) {
    return std::string();
  }
  if (wide.size() > static_cast<size_t>(INT_MAX)) {
    return std::unexpected(
        std::string("path length exceeds Windows conversion limit"));
  }
  for (size_t i = 0; i < wide.size(); ++i) {
    const wchar_t c = wide[i];
    if (c >= 0xd800 && c <= 0xdbff) {
      if (i + 1 >= wide.size() || wide[i + 1] < 0xdc00 ||
          wide[i + 1] > 0xdfff) {
        return std::unexpected(std::string(
            "No mapping for the Unicode character exists in the target "
            "multi-byte code page."));
      }
      ++i;
    } else if (c >= 0xdc00 && c <= 0xdfff) {
      return std::unexpected(std::string(
          "No mapping for the Unicode character exists in the target "
          "multi-byte code page."));
    }
  }
  const UINT codepage = AreFileApisANSI() ? GetACP() : GetOEMCP();
  // UTF-8 (65001) and GB18030 (54936) disallow WC_NO_BEST_FIT_CHARS and
  // lpUsedDefaultChar in WideCharToMultiByte.
  const bool no_default_char = codepage == CP_UTF8 || codepage == 54936;
  const DWORD flags =
      no_default_char ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
  BOOL unmapped = FALSE;
  BOOL* used_default = no_default_char ? nullptr : &unmapped;
  const int size = WideCharToMultiByte(codepage, flags, wide.data(),
                                       static_cast<int>(wide.size()), nullptr,
                                       0, nullptr, used_default);
  if (size <= 0 || unmapped) {
    return std::unexpected(std::string(
        "No mapping for the Unicode character exists in the target "
        "multi-byte code page."));
  }
  std::string out(static_cast<size_t>(size), '\0');
  const int written =
      WideCharToMultiByte(codepage, flags, wide.data(),
                          static_cast<int>(wide.size()), out.data(), size,
                          nullptr, used_default);
  if (written <= 0 || unmapped) {
    return std::unexpected(std::string(
        "No mapping for the Unicode character exists in the target "
        "multi-byte code page."));
  }
  return out;
#else
  return path.string();
#endif
}
// Display name for syntax-only work (symbols, formatting); never used to locate
// files.
std::string DisplayPath(const fs::path& path) {
  auto converted = TryPathString(path);
  return converted ? std::move(*converted) : FromU8(path.generic_u8string());
}
std::string PathKey(const fs::path& path) {
  std::error_code error;
  auto normal = fs::weakly_canonical(path, error);
  if (error) {
    normal = fs::absolute(path, error).lexically_normal();
  }
  auto key = FromU8(normal.generic_u8string());
#ifdef _WIN32
  key = LowerAscii(std::move(key));
#endif
  return key;
}
std::optional<fs::path> UriPath(const std::string& uri) {
  if (LowerAscii(uri.substr(0, 7)) != "file://") {
    return {};
  }
  std::string decoded;
  for (size_t i = 7; i < uri.size(); ++i) {
    if (uri[i] == '%' && i + 2 < uri.size() && HexValue(uri[i + 1]) >= 0 &&
        HexValue(uri[i + 2]) >= 0) {
      decoded +=
          static_cast<char>(HexValue(uri[i + 1]) * 16 + HexValue(uri[i + 2]));
      i += 2;
    } else if (uri[i] == '?' || uri[i] == '#') {
      break;
    } else {
      decoded += uri[i];
    }
  }
  if (decoded.empty() || decoded.find('\0') != std::string::npos) {
    return {};
  }
  if (decoded[0] != '/') {
    decoded = "//" + decoded;  // file://server/share UNC authority
  }
#ifdef _WIN32
  if (decoded.size() >= 3 && decoded[0] == '/' && decoded[2] == ':') {
    decoded.erase(0, 1);
  }
#endif
  return fs::path(std::u8string(decoded.begin(), decoded.end()))
      .lexically_normal();
}
std::string PathUri(const fs::path& path) {
  static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5',
                                                '6', '7', '8', '9', 'A', 'B',
                                                'C', 'D', 'E', 'F'};
  const auto generic = FromU8(path.generic_u8string());
  std::string encoded;
  for (char raw : generic) {
    const auto c = static_cast<unsigned char>(raw);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
        c == '~' || c == '/' || c == ':') {
      encoded += raw;
    } else {
      encoded += '%';
      encoded += kHex[c >> 4U];
      encoded += kHex[c & 0xfU];
    }
  }
  if (encoded.starts_with("//")) {
    return "file:" + encoded;
  }
  return encoded.starts_with('/') ? "file://" + encoded : "file:///" + encoded;
}
}  // namespace Agni::lsp
