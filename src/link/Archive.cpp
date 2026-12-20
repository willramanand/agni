#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/products.h"
#include "link/CoffBytes.hpp"
#include "link/ParseDecimal.hpp"
#include "link/StdBundle.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"

namespace Agni {
namespace fs = std::filesystem;

namespace {
void AppendBe32(std::string& out, std::uint32_t v) {
  out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
  out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(v & 0xFFU));
}

void AppendArHeader(std::string& out, std::string_view name, std::size_t size) {
  char header[60];
  std::memset(header, ' ', sizeof(header));
  const std::size_t name_len = std::min<std::size_t>(name.size(), 16);
  std::memcpy(header, name.data(), name_len);
  header[16] = '0';  // mtime
  header[28] = '0';  // uid
  header[34] = '0';  // gid
  // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar mode field
  std::memcpy(header + 40, "100644", 6);
  const std::string sz = std::to_string(size);
  // NOLINTNEXTLINE(bugprone-not-null-terminated-result): fixed ar size field
  std::memcpy(header + 48, sz.data(), std::min<std::size_t>(sz.size(), 10));
  header[58] = '`';
  header[59] = '\n';
  out.append(header, sizeof(header));
}

// Extracts defined external symbol names from a regular COFF object file.
// Returns false if the object is BigObj, malformed, or contains `.CRT$` /
// `.drectve` sections (caller falls back cleanly to linking loose object
// files).
bool ExtractCoffDefinedExternals(std::string_view bytes,
                                 std::vector<std::string_view>& out) {
  if (bytes.size() < 20) {
    return false;
  }
  const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
  const std::uint16_t machine = link_internal::ReadLe16(raw + 0);
  const std::uint16_t num_sections = link_internal::ReadLe16(raw + 2);
  const std::uint32_t sym_offset = link_internal::ReadLe32(raw + 8);
  const std::uint32_t num_symbols = link_internal::ReadLe32(raw + 12);
  const std::uint16_t opt_header_size = link_internal::ReadLe16(raw + 16);
  if (machine == 0 && num_sections == 0xFFFFU) {
    return false;  // BigObj COFF: fall back to loose objects
  }
  const std::size_t sec_table = 20U + static_cast<std::size_t>(opt_header_size);
  const std::size_t sec_bytes = static_cast<std::size_t>(num_sections) * 40U;
  if (sec_table > bytes.size() || sec_bytes > bytes.size() - sec_table) {
    return false;
  }
  bool has_str_table = false;
  std::size_t str_offset = 0;
  std::uint32_t str_size = 0;
  if (sym_offset != 0 && num_symbols != 0) {
    const std::uint64_t sym_table_bytes =
        static_cast<std::uint64_t>(num_symbols) * 18U;
    if (sym_offset > bytes.size() ||
        sym_table_bytes > bytes.size() - sym_offset) {
      return false;
    }
    str_offset = static_cast<std::size_t>(sym_offset) +
                 static_cast<std::size_t>(sym_table_bytes);
    if (str_offset + 4U > bytes.size()) {
      return false;
    }
    str_size = link_internal::ReadLe32(raw + str_offset);
    if (str_size < 4U || str_size > bytes.size() - str_offset) {
      return false;
    }
    has_str_table = true;
  }
  auto lookup_str =
      [&](std::uint64_t offset) -> std::optional<std::string_view> {
    if (!has_str_table || offset < 4U || offset >= str_size) {
      return std::nullopt;
    }
    const std::size_t start = str_offset + static_cast<std::size_t>(offset);
    const std::size_t str_end = str_offset + static_cast<std::size_t>(str_size);
    const std::size_t nul = bytes.find('\0', start);
    if (nul == std::string_view::npos || nul >= str_end) {
      return std::nullopt;
    }
    return bytes.substr(start, nul - start);
  };
  for (std::uint16_t s = 0; s < num_sections; ++s) {
    const std::string_view raw_name(
        bytes.data() + sec_table + static_cast<std::size_t>(s) * 40U, 8);
    const std::size_t nul = raw_name.find('\0');
    std::string_view sec_name =
        nul == std::string_view::npos ? raw_name : raw_name.substr(0, nul);
    if (sec_name.starts_with('/')) {
      // COFF long section name (`/<decimal-offset>` into the string table).
      const auto off =
          link_internal::ParseBundleU64(sec_name.substr(1), str_size);
      if (!off) {
        return false;
      }
      const auto resolved = lookup_str(*off);
      if (!resolved) {
        return false;
      }
      sec_name = *resolved;
    }
    if (sec_name.starts_with(".CRT$") || sec_name.starts_with(".drectve")) {
      return false;  // Never risk dropping static constructors or linker
                     // directives.
    }
  }
  if (sym_offset == 0 || num_symbols == 0) {
    return true;
  }
  for (std::uint32_t i = 0; i < num_symbols;) {
    const std::size_t off = static_cast<std::size_t>(sym_offset) +
                            static_cast<std::size_t>(i) * 18U;
    const std::uint32_t n_zeros = link_internal::ReadLe32(raw + off);
    const std::uint32_t n_str_off = link_internal::ReadLe32(raw + off + 4);
    const std::uint32_t value = link_internal::ReadLe32(raw + off + 8);
    const auto sec_num =
        static_cast<std::int16_t>(link_internal::ReadLe16(raw + off + 12));
    const std::uint8_t sclass = raw[off + 16];
    const std::uint8_t naux = raw[off + 17];
    if (sclass == 105U) {
      return false;  // IMAGE_SYM_CLASS_WEAK_EXTERNAL: fall back cleanly to
                     // loose objects.
    }
    // IMAGE_SYM_CLASS_EXTERNAL == 2; defined if sec_num > 0, absolute (-1), or
    // common.
    if (sclass == 2U &&
        (sec_num > 0 || sec_num == -1 || (sec_num == 0 && value > 0))) {
      if (n_zeros == 0) {
        const auto resolved = lookup_str(n_str_off);
        if (!resolved) {
          return false;
        }
        out.push_back(*resolved);
      } else {
        const std::string_view short_name(bytes.data() + off, 8);
        const std::size_t nul = short_name.find('\0');
        out.push_back(nul == std::string_view::npos
                          ? short_name
                          : short_name.substr(0, nul));
      }
    }
    const std::uint32_t step = 1U + static_cast<std::uint32_t>(naux);
    if (step > num_symbols - i) {
      return false;
    }
    i += step;
  }
  return true;
}
}  // namespace
std::optional<FileDigest> WriteStdBundleArchive(
    const Digest& secret, const std::vector<StdBundleMember>& members,
    const fs::path& output, bool coff_indexed) {
  if (members.empty()) {
    return std::nullopt;
  }
  std::vector<std::string> blobs;
  blobs.reserve(members.size());
  std::uint64_t total_payload = 0;
  for (const auto& m : members) {
    if (!QueryFileStat(m.path)) {
      return std::nullopt;
    }
    const std::uint64_t remaining = total_payload < kStdBundleMaxBytes
                                        ? (kStdBundleMaxBytes - total_payload)
                                        : 0;
    auto read = ReadBounded(m.path, static_cast<std::size_t>(remaining));
    if (read.m_Status != BoundedRead::Status::Ok) {
      return std::nullopt;
    }
    if (!DigestEqual(ProductDigest(secret, read.m_Text), m.product_digest)) {
      return std::nullopt;
    }
    total_payload += read.m_Text.size();
    blobs.push_back(std::move(read.m_Text));
  }

  std::vector<std::pair<std::size_t, std::string_view>> sym_entries;
  std::size_t names_bytes = 0;
  if (coff_indexed) {
    std::vector<std::string_view> member_syms;
    for (std::size_t idx = 0; idx < blobs.size(); ++idx) {
      member_syms.clear();
      if (!ExtractCoffDefinedExternals(blobs[idx], member_syms)) {
        return std::nullopt;
      }
      for (const std::string_view sym : member_syms) {
        sym_entries.emplace_back(idx, sym);
        names_bytes += sym.size() + 1U;
      }
    }
  }

  std::uint64_t sym_body_len = 0;
  std::uint64_t sym_padded_len = 0;
  std::uint64_t first_member_offset = 8U;
  if (coff_indexed) {
    sym_body_len = 4U + 4U * static_cast<std::uint64_t>(sym_entries.size()) +
                   static_cast<std::uint64_t>(names_bytes);
    sym_padded_len = sym_body_len + (sym_body_len & 1U);
    first_member_offset = 8U + 60U + sym_padded_len;
  }

  std::vector<std::uint32_t> member_offsets;
  member_offsets.reserve(blobs.size());
  std::uint64_t cursor = first_member_offset;
  for (const auto& blob : blobs) {
    if (cursor > std::numeric_limits<std::uint32_t>::max()) {
      return std::nullopt;
    }
    member_offsets.push_back(static_cast<std::uint32_t>(cursor));
    cursor += 60U + static_cast<std::uint64_t>(blob.size()) +
              (static_cast<std::uint64_t>(blob.size()) & 1U);
  }
  if (cursor > kStdBundleMaxBytes) {
    return std::nullopt;
  }

  std::string archive;
  archive.reserve(static_cast<std::size_t>(cursor));
  archive.append("!<arch>\n", 8);
  if (coff_indexed) {
    AppendArHeader(archive, "/", static_cast<std::size_t>(sym_body_len));
    AppendBe32(archive, static_cast<std::uint32_t>(sym_entries.size()));
    for (const auto& [m_idx, _] : sym_entries) {
      AppendBe32(archive, member_offsets[m_idx]);
    }
    for (const auto& [_, sym] : sym_entries) {
      archive.append(sym.data(), sym.size());
      archive.push_back('\0');
    }
    if ((sym_body_len & 1U) != 0U) {
      archive.push_back('\n');
    }
  }
  for (std::size_t idx = 0; idx < blobs.size(); ++idx) {
    const std::string name = "m" + std::to_string(idx) + ".o/";
    AppendArHeader(archive, name, blobs[idx].size());
    archive.append(blobs[idx]);
    if ((blobs[idx].size() & 1U) != 0U) {
      archive.push_back('\n');
    }
  }

  const Digest prod = ProductDigest(secret, archive);
  std::ofstream out(output, std::ios::binary | std::ios::trunc);
  if (!out) {
    return std::nullopt;
  }
  out.write(archive.data(), static_cast<std::streamsize>(archive.size()));
  if (!out.flush()) {
    return std::nullopt;
  }
  return FileDigest{prod, archive.size()};
}

}  // namespace Agni
