#include "cache/StdlibFormat.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/StdlibCount.hpp"

namespace Agni {

using cache_internal::ParseU64;
namespace {

constexpr std::string_view kObjMetaHeader = "crux-std-obj-1\n";
constexpr std::string_view kObjMetaMacDomain = "crux-std-obj-mac-1\n";
constexpr std::string_view kCalleesHeader = "crux-std-callees-1\n";
constexpr std::string_view kCalleesMacDomain = "crux-std-callees-mac-1\n";
constexpr size_t kHexSize = 2 * k_HashSize;

std::optional<Digest> ParseHex64(std::string_view text) {
  if (text.size() != kHexSize) {
    return std::nullopt;
  }
  Digest out{};
  for (size_t i = 0; i < k_HashSize; ++i) {
    unsigned val = 0;
    for (size_t j = 0; j < 2; ++j) {
      const char c = text[2 * i + j];
      unsigned nib = 0;
      if (c >= '0' && c <= '9') {
        nib = static_cast<unsigned>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        nib = static_cast<unsigned>(c - 'a' + 10);
      } else {
        return std::nullopt;
      }
      val = (val << 4U) | nib;
    }
    out[i] = static_cast<unsigned char>(val);
  }
  return out;
}

std::optional<std::string_view> NextLine(std::string_view& rest) {
  const auto nl = rest.find('\n');
  if (nl == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = rest.substr(0, nl);
  rest.remove_prefix(nl + 1);
  return line;
}

Digest ObjMetaMac(const Digest& secret, std::string_view body) {
  Hasher h(secret);
  h.Update(kObjMetaMacDomain).Update(body);
  return h.GetDigest();
}

Digest CalleesMac(const Digest& secret, std::string_view body) {
  Hasher h(secret);
  h.Update(kCalleesMacDomain).Update(body);
  return h.GetDigest();
}

}  // namespace

std::string FormatStdObjectMeta(const Digest& secret,
                                const StdObjectMeta& meta) {
  const std::string body = "size " + std::to_string(meta.size) + "\nblake3 " +
                           ToHex(meta.blake3) + '\n';
  return std::string(kObjMetaHeader) + "mac " +
         ToHex(ObjMetaMac(secret, body)) + '\n' + body;
}

std::optional<StdObjectMeta> ParseStdObjectMeta(const Digest& secret,
                                                std::string_view bytes) {
  if (bytes.size() > kStdCacheMaxMetaBytes ||
      !bytes.starts_with(kObjMetaHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kObjMetaHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded_mac = ParseHex64(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  if (!DigestEqual(*recorded_mac, ObjMetaMac(secret, bytes))) {
    return std::nullopt;
  }
  const auto size_line = NextLine(bytes);
  const auto hash_line = NextLine(bytes);
  if (!size_line || !hash_line || !bytes.empty() ||
      !size_line->starts_with("size ") || !hash_line->starts_with("blake3 ")) {
    return std::nullopt;
  }
  const auto size = ParseU64(size_line->substr(5), kStdCacheMaxObjBytes);
  const auto blake3 = ParseHex64(hash_line->substr(7));
  if (!size || !blake3) {
    return std::nullopt;
  }
  return StdObjectMeta{*size, *blake3};
}

std::string FormatStdCallees(const Digest& secret,
                             const std::vector<std::string>& callees) {
  std::string body = "count " + std::to_string(callees.size()) + '\n';
  for (const auto& name : callees) {
    body += "fn ";
    body += name;
    body += '\n';
  }
  return std::string(kCalleesHeader) + "mac " +
         ToHex(CalleesMac(secret, body)) + '\n' + body;
}

std::optional<std::vector<std::string>> ParseStdCallees(const Digest& secret,
                                                        std::string_view bytes,
                                                        size_t max_bytes) {
  const size_t limit = std::min(max_bytes, kStdCacheMaxCalleesBytes);
  if (bytes.size() > limit || !bytes.starts_with(kCalleesHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kCalleesHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded_mac = ParseHex64(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  if (!DigestEqual(*recorded_mac, CalleesMac(secret, bytes))) {
    return std::nullopt;
  }
  const auto count_line = NextLine(bytes);
  if (!count_line || !count_line->starts_with("count ")) {
    return std::nullopt;
  }
  // Every `fn <name>\n` line is at least 5 bytes ("fn x\n"); bound before
  // reserving.
  const auto count = ParseU64(count_line->substr(6), bytes.size() / 5);
  if (!count) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  out.reserve(static_cast<size_t>(*count));
  for (uint64_t i = 0; i < *count; ++i) {
    const auto line = NextLine(bytes);
    if (!line || !line->starts_with("fn ") || line->size() == 3) {
      return std::nullopt;
    }
    const auto name = line->substr(3);
    if (!out.empty() && !(out.back() < name)) {
      return std::nullopt;
    }
    out.emplace_back(name);
  }
  if (!bytes.empty()) {
    return std::nullopt;
  }
  return out;
}

}  // namespace Agni
