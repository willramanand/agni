#include "cache/stdlib_format.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"
#include "cache/stdlib_count.h"
#include "hash.hpp"

namespace crux {

using cache_internal::parse_u64;
namespace {

constexpr std::string_view obj_meta_header = "crux-std-obj-1\n";
constexpr std::string_view obj_meta_mac_domain = "crux-std-obj-mac-1\n";
constexpr std::string_view callees_header = "crux-std-callees-1\n";
constexpr std::string_view callees_mac_domain = "crux-std-callees-mac-1\n";
constexpr size_t hex_size = 2 * hash_size;

std::optional<Digest> parse_hex64(std::string_view text) {
  if (text.size() != hex_size) {
    return std::nullopt;
  }
  Digest out{};
  for (size_t i = 0; i < hash_size; ++i) {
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

std::optional<std::string_view> next_line(std::string_view& rest) {
  const auto nl = rest.find('\n');
  if (nl == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = rest.substr(0, nl);
  rest.remove_prefix(nl + 1);
  return line;
}

Digest obj_meta_mac(const Digest& secret, std::string_view body) {
  Hasher h(secret);
  h.update(obj_meta_mac_domain).update(body);
  return h.digest();
}

Digest callees_mac(const Digest& secret, std::string_view body) {
  Hasher h(secret);
  h.update(callees_mac_domain).update(body);
  return h.digest();
}

}  // namespace

std::string format_std_object_meta(const Digest& secret,
                                   const StdObjectMeta& meta) {
  const std::string body = "size " + std::to_string(meta.size) + "\nblake3 " +
                           to_hex(meta.blake3) + '\n';
  return std::string(obj_meta_header) + "mac " +
         to_hex(obj_meta_mac(secret, body)) + '\n' + body;
}

std::optional<StdObjectMeta> parse_std_object_meta(const Digest& secret,
                                                   std::string_view bytes) {
  if (bytes.size() > std_cache_max_meta_bytes ||
      !bytes.starts_with(obj_meta_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(obj_meta_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_size + 1 ||
      !bytes.starts_with(mac_tag) || bytes[mac_tag.size() + hex_size] != '\n') {
    return std::nullopt;
  }
  const auto recorded_mac = parse_hex64(bytes.substr(mac_tag.size(), hex_size));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_size + 1);
  if (!DigestEqual(*recorded_mac, obj_meta_mac(secret, bytes))) {
    return std::nullopt;
  }
  const auto size_line = next_line(bytes);
  const auto hash_line = next_line(bytes);
  if (!size_line || !hash_line || !bytes.empty() ||
      !size_line->starts_with("size ") || !hash_line->starts_with("blake3 ")) {
    return std::nullopt;
  }
  const auto size = parse_u64(size_line->substr(5), std_cache_max_obj_bytes);
  const auto blake3 = parse_hex64(hash_line->substr(7));
  if (!size || !blake3) {
    return std::nullopt;
  }
  return StdObjectMeta{*size, *blake3};
}

std::string format_std_callees(const Digest& secret,
                               const std::vector<std::string>& callees) {
  std::string body = "count " + std::to_string(callees.size()) + '\n';
  for (const auto& name : callees) {
    body += "fn ";
    body += name;
    body += '\n';
  }
  return std::string(callees_header) + "mac " +
         to_hex(callees_mac(secret, body)) + '\n' + body;
}

std::optional<std::vector<std::string>> parse_std_callees(
    const Digest& secret, std::string_view bytes, size_t max_bytes) {
  const size_t limit = std::min(max_bytes, std_cache_max_callees_bytes);
  if (bytes.size() > limit || !bytes.starts_with(callees_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(callees_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_size + 1 ||
      !bytes.starts_with(mac_tag) || bytes[mac_tag.size() + hex_size] != '\n') {
    return std::nullopt;
  }
  const auto recorded_mac = parse_hex64(bytes.substr(mac_tag.size(), hex_size));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_size + 1);
  if (!DigestEqual(*recorded_mac, callees_mac(secret, bytes))) {
    return std::nullopt;
  }
  const auto count_line = next_line(bytes);
  if (!count_line || !count_line->starts_with("count ")) {
    return std::nullopt;
  }
  // Every `fn <name>\n` line is at least 5 bytes ("fn x\n"); bound before
  // reserving.
  const auto count = parse_u64(count_line->substr(6), bytes.size() / 5);
  if (!count) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  out.reserve(static_cast<size_t>(*count));
  for (uint64_t i = 0; i < *count; ++i) {
    const auto line = next_line(bytes);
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

}  // namespace crux
