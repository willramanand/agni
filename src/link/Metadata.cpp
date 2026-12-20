#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/products.h"
#include "link/CacheFiles.hpp"
#include "link/DevDeps.hpp"
#include "link/ParseDecimal.hpp"
#include "link/SortUnique.hpp"
#include "link/StdBundle.hpp"

namespace Agni {

namespace {
constexpr std::string_view kStdBundleMetaHeader = "crux-std-bundle-meta-1\n";
constexpr std::size_t kHexSize = k_HashSize * 2;

Digest StdBundleMetaMac(const Digest& secret, std::string_view body) {
  Hasher h(secret);
  h.Update("crux-std-bundle-meta-mac-1\n");
  h.Update(body);
  return h.GetDigest();
}

std::optional<Digest> ParseBundleHex64(std::string_view text) {
  if (text.size() != kHexSize) {
    return std::nullopt;
  }
  Digest out{};
  for (std::size_t i = 0; i < k_HashSize; ++i) {
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
      }
      return -1;
    };
    const int hi = nibble(text[2 * i]);
    const int lo = nibble(text[2 * i + 1]);
    if (hi < 0 || lo < 0) {
      return std::nullopt;
    }
    out[i] = static_cast<unsigned char>((hi << 4) | lo);
  }
  return out;
}

constexpr std::string_view kDevDepsMetaHeader = "crux-dev-deps-meta-1\n";
Digest DevDepsMetaMac(const Digest& secret, std::string_view body) {
  Hasher h(secret);
  h.Update("crux-dev-deps-meta-mac-1\n");
  h.Update(body);
  return h.GetDigest();
}
}  // namespace
Digest StdBundleKey(const Digest& secret, std::string_view triple,
                    std::string_view arch,
                    const std::vector<StdBundleMember>& members) {
  Hasher h(secret);
  h.Update("crux-std-bundle-1\n");
  auto push_field = [&](std::string_view field) {
    const std::string len = std::to_string(field.size());
    h.Update(len).Update(":").Update(field).Update("\n");
  };
  push_field(triple);
  push_field(arch);
  const std::string count = std::to_string(members.size());
  h.Update(count).Update("\n");
  for (const auto& m : members) {
    h.Update(m.cgu_key.data(), m.cgu_key.size());
    h.Update(m.product_digest.data(), m.product_digest.size());
  }
  return h.GetDigest();
}

std::string FormatStdBundleMeta(const Digest& secret,
                                const FileDigest& digest) {
  const std::string body = "size " + std::to_string(digest.size) +
                           "\nproduct " + ToHex(digest.digest) + '\n';
  return std::string(kStdBundleMetaHeader) + "mac " +
         ToHex(StdBundleMetaMac(secret, body)) + '\n' + body;
}

std::optional<FileDigest> ParseStdBundleMeta(const Digest& secret,
                                             std::string_view bytes) {
  if (bytes.size() > kStdBundleMaxMetaBytes ||
      !bytes.starts_with(kStdBundleMetaHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kStdBundleMetaHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded_mac =
      ParseBundleHex64(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  if (!DigestEqual(*recorded_mac, StdBundleMetaMac(secret, bytes))) {
    return std::nullopt;
  }
  const auto nl1 = bytes.find('\n');
  if (nl1 == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view size_line = bytes.substr(0, nl1);
  bytes.remove_prefix(nl1 + 1);
  const auto nl2 = bytes.find('\n');
  if (nl2 == std::string_view::npos || nl2 + 1 != bytes.size()) {
    return std::nullopt;
  }
  const std::string_view prod_line = bytes.substr(0, nl2);
  if (!size_line.starts_with("size ") || !prod_line.starts_with("product ")) {
    return std::nullopt;
  }
  const auto size =
      link_internal::ParseBundleU64(size_line.substr(5), kStdBundleMaxBytes);
  const auto prod = ParseBundleHex64(prod_line.substr(8));
  if (!size || !prod) {
    return std::nullopt;
  }
  return FileDigest{*prod, *size};
}

Digest DevDepsKey(const Digest& secret, const DevDepsKeyInput& input) {
  Hasher h(secret);
  h.Update("crux-dev-deps-3\n");
  auto push_field = [&](std::string_view field) {
    const std::string len = std::to_string(field.size());
    h.Update(len).Update(":").Update(field).Update("\n");
  };
  push_field(input.triple);
  push_field(input.arch);
  push_field(input.debug_name);
  push_field(input.linker_identity);
  push_field(input.runtime_fp);
  push_field(input.int128_fp);
  push_field(input.include_runtime ? "rt=1" : "rt=0");

  std::vector<std::string> sys_sorted = input.system_links;
  link_internal::SortUniqueStrings(sys_sorted);
  h.Update("sys:").Update(std::to_string(sys_sorted.size())).Update("\n");
  for (const auto& s : sys_sorted) {
    push_field(s);
  }

  std::vector<StdBundleMember> std_sorted = input.std_members;
  std::sort(std_sorted.begin(), std_sorted.end(),
            [](const StdBundleMember& a, const StdBundleMember& b) {
              if (a.cgu_key != b.cgu_key) {
                return a.cgu_key < b.cgu_key;
              }
              return a.product_digest < b.product_digest;
            });
  h.Update("std:").Update(std::to_string(std_sorted.size())).Update("\n");
  for (const auto& m : std_sorted) {
    h.Update(m.cgu_key.data(), m.cgu_key.size());
    h.Update(m.product_digest.data(), m.product_digest.size());
  }

  std::vector<DevDepsVendorMember> vendor_sorted = input.vendor_members;
  std::sort(vendor_sorted.begin(), vendor_sorted.end(),
            [](const DevDepsVendorMember& a, const DevDepsVendorMember& b) {
              if (a.name != b.name) {
                return a.name < b.name;
              }
              return a.raw_digest < b.raw_digest;
            });
  h.Update("vendor:").Update(std::to_string(vendor_sorted.size())).Update("\n");
  for (const auto& v : vendor_sorted) {
    push_field(v.name);
    push_field(v.raw_digest);
  }
  return h.GetDigest();
}

std::string FormatDevDepsMeta(const Digest& secret, const DevDepsMeta& meta) {
  const std::string body = "dll_size " + std::to_string(meta.dll.size) +
                           "\ndll_product " + ToHex(meta.dll.digest) +
                           "\nlib_size " + std::to_string(meta.implib.size) +
                           "\nlib_product " + ToHex(meta.implib.digest) + '\n';
  return std::string(kDevDepsMetaHeader) + "mac " +
         ToHex(DevDepsMetaMac(secret, body)) + '\n' + body;
}

std::optional<DevDepsMeta> ParseDevDepsMeta(const Digest& secret,
                                            std::string_view bytes) {
  if (bytes.size() > kDevDepsMaxMetaBytes ||
      !bytes.starts_with(kDevDepsMetaHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kDevDepsMetaHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded_mac =
      ParseBundleHex64(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded_mac) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  if (!DigestEqual(*recorded_mac, DevDepsMetaMac(secret, bytes))) {
    return std::nullopt;
  }
  auto next_line = [&]() -> std::optional<std::string_view> {
    const auto nl = bytes.find('\n');
    if (nl == std::string_view::npos) {
      return std::nullopt;
    }
    const std::string_view line = bytes.substr(0, nl);
    bytes.remove_prefix(nl + 1);
    return line;
  };
  const auto l1 = next_line();
  const auto l2 = next_line();
  const auto l3 = next_line();
  const auto l4 = next_line();
  if (!l1 || !l2 || !l3 || !l4 || !bytes.empty()) {
    return std::nullopt;
  }
  if (!l1->starts_with("dll_size ") || !l2->starts_with("dll_product ") ||
      !l3->starts_with("lib_size ") || !l4->starts_with("lib_product ")) {
    return std::nullopt;
  }
  const auto dll_size =
      link_internal::ParseBundleU64(l1->substr(9), kDevDepsMaxBytes);
  const auto dll_prod = ParseBundleHex64(l2->substr(12));
  const auto lib_size =
      link_internal::ParseBundleU64(l3->substr(9), kDevDepsMaxBytes);
  const auto lib_prod = ParseBundleHex64(l4->substr(12));
  if (!dll_size || *dll_size == 0 || !dll_prod || !lib_size || !lib_prod) {
    return std::nullopt;
  }
  return DevDepsMeta{FileDigest{*dll_prod, *dll_size},
                     FileDigest{*lib_prod, *lib_size}};
}

}  // namespace Agni
