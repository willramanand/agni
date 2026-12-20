// Text positions, paths and URIs.
#include "lsp/positions.h"

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace crux::lsp {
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
// Display name for syntax-only work (symbols, formatting); never used to locate
// files.
std::string DisplayPath(const fs::path& path) {
  try {
    return path.string();
  } catch (const std::exception&) {
    return FromU8(path.generic_u8string());
  }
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
}  // namespace crux::lsp
