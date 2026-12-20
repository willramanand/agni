#include "link/CoffInspection.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "link/CoffBytes.hpp"
#include "link/ParseDecimal.hpp"
#include "link/SortUnique.hpp"

namespace Agni {

bool InspectCoffObject(std::string_view bytes, CoffSymbolSummary& out) {
  out = {};
  if (bytes.size() < 20) {
    return false;
  }
  const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
  const std::uint16_t machine = link_internal::ReadLe16(raw + 0);
  const std::uint16_t num_sections = link_internal::ReadLe16(raw + 2);
  const std::uint32_t sym_offset = link_internal::ReadLe32(raw + 8);
  const std::uint32_t num_symbols = link_internal::ReadLe32(raw + 12);
  const std::uint16_t opt_header_size = link_internal::ReadLe16(raw + 16);
  // Validate known COFF target machines (also rejects BigObj/import header
  // where machine == 0).
  if (machine != 0x8664U /*AMD64*/ && machine != 0xAA64U /*ARM64*/ &&
      machine != 0x014CU /*I386*/) {
    return false;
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
  std::vector<bool> sec_is_code(num_sections, false);
  for (std::uint16_t s = 0; s < num_sections; ++s) {
    const std::size_t sh = sec_table + static_cast<std::size_t>(s) * 40U;
    const std::string_view raw_name(bytes.data() + sh, 8);
    const std::size_t nul = raw_name.find('\0');
    std::string_view sec_name =
        nul == std::string_view::npos ? raw_name : raw_name.substr(0, nul);
    if (sec_name.starts_with('/')) {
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
    if (sec_name.starts_with(".CRT$")) {
      out.has_crt_section = true;
    } else if (sec_name.starts_with(".drectve")) {
      out.has_drectve = true;
    }
    const std::uint32_t chars = link_internal::ReadLe32(raw + sh + 36U);
    // IMAGE_SCN_CNT_CODE (0x20) | IMAGE_SCN_MEM_EXECUTE (0x20000000)
    sec_is_code[s] = (chars & 0x20000020U) != 0U;
  }
  if (sym_offset == 0 || num_symbols == 0) {
    return true;
  }
  auto resolve_sym = [&](std::size_t off) -> std::optional<std::string_view> {
    const std::uint32_t n_zeros = link_internal::ReadLe32(raw + off);
    const std::uint32_t n_str_off = link_internal::ReadLe32(raw + off + 4U);
    if (n_zeros == 0) {
      return lookup_str(n_str_off);
    }
    const std::string_view short_name(bytes.data() + off, 8);
    const std::size_t nul = short_name.find('\0');
    return nul == std::string_view::npos ? short_name
                                         : short_name.substr(0, nul);
  };
  for (std::uint32_t i = 0; i < num_symbols;) {
    const std::size_t off = static_cast<std::size_t>(sym_offset) +
                            static_cast<std::size_t>(i) * 18U;
    const std::uint32_t value = link_internal::ReadLe32(raw + off + 8U);
    const auto sec_num =
        static_cast<std::int16_t>(link_internal::ReadLe16(raw + off + 12U));
    const std::uint8_t sclass = raw[off + 16U];
    const std::uint8_t naux = raw[off + 17U];
    if (sclass == 105U) {
      out.has_weak_external = true;
      const auto name = resolve_sym(off);
      if (!name) {
        return false;
      }
      if (!name->empty()) {
        out.undefined.emplace_back(*name);
      }
    } else if (sclass == 2U) {
      const auto name = resolve_sym(off);
      if (!name) {
        return false;
      }
      if (!name->empty()) {
        if (sec_num == 0 && value == 0) {
          out.undefined.emplace_back(*name);
        } else if (sec_num > 0) {
          if (static_cast<std::size_t>(sec_num) > num_sections) {
            return false;
          }
          if (sec_is_code[static_cast<std::size_t>(sec_num - 1)]) {
            out.defined_code.emplace_back(*name);
          } else {
            out.defined_data.emplace_back(*name);
          }
        } else if (sec_num == -1 || (sec_num == 0 && value > 0)) {
          out.defined_data.emplace_back(*name);
        }
      }
    }
    const std::uint32_t step = 1U + static_cast<std::uint32_t>(naux);
    if (step > num_symbols - i) {
      return false;
    }
    i += step;
  }
  link_internal::SortUniqueStrings(out.defined_code);
  link_internal::SortUniqueStrings(out.defined_data);
  link_internal::SortUniqueStrings(out.undefined);
  if (!out.defined_data.empty() && !out.defined_code.empty()) {
    std::unordered_set<std::string_view> data_set(out.defined_data.begin(),
                                                  out.defined_data.end());
    out.defined_code.erase(
        std::remove_if(
            out.defined_code.begin(), out.defined_code.end(),
            [&](const std::string& s) { return data_set.contains(s); }),
        out.defined_code.end());
  }
  return true;
}

bool InspectCoffArchive(std::string_view bytes, CoffSymbolSummary& out) {
  out = {};
  if (bytes.size() < 8U || bytes.substr(0, 8U) != "!<arch>\n") {
    return false;
  }
  std::unordered_set<std::string> code_set;
  std::unordered_set<std::string> data_set;
  std::unordered_set<std::string> undef_set;
  std::size_t member_count = 0;
  std::size_t pos = 8U;
  while (pos < bytes.size()) {
    if (bytes.size() - pos < 60U) {
      return false;
    }
    const std::string_view hdr = bytes.substr(pos, 60U);
    if (hdr[58] != '`' || hdr[59] != '\n') {
      return false;
    }
    std::string_view name = hdr.substr(0, 16);
    while (!name.empty() && name.back() == ' ') {
      name.remove_suffix(1);
    }
    std::string_view sz_text = hdr.substr(48, 10);
    while (!sz_text.empty() && sz_text.back() == ' ') {
      sz_text.remove_suffix(1);
    }
    while (!sz_text.empty() && sz_text.front() == ' ') {
      sz_text.remove_prefix(1);
    }
    if (sz_text.empty()) {
      return false;
    }
    std::uint64_t sz = 0;
    const auto [ptr, ec] =
        std::from_chars(sz_text.data(), sz_text.data() + sz_text.size(), sz);
    if (ec != std::errc{} || ptr != sz_text.data() + sz_text.size()) {
      return false;
    }
    pos += 60U;
    if (sz > bytes.size() - pos) {
      return false;
    }
    const std::string_view body =
        bytes.substr(pos, static_cast<std::size_t>(sz));
    pos += static_cast<std::size_t>(sz);
    if ((sz & 1U) != 0U && pos < bytes.size()) {
      ++pos;
    }
    if (name == "/" || name == "//" || name == "/<ECSYMBOLS>/" ||
        name == "/SYM64/") {
      continue;
    }
    if (name.starts_with("#1/")) {
      return false;  // BSD extended member name: reject cleanly
    }
    CoffSymbolSummary member;
    if (!InspectCoffObject(body, member)) {
      return false;
    }
    ++member_count;
    out.has_crt_section = out.has_crt_section || member.has_crt_section;
    out.has_drectve = out.has_drectve || member.has_drectve;
    out.has_weak_external = out.has_weak_external || member.has_weak_external;
    for (auto& s : member.defined_code) {
      code_set.insert(std::move(s));
    }
    for (auto& s : member.defined_data) {
      data_set.insert(std::move(s));
    }
    for (auto& s : member.undefined) {
      undef_set.insert(std::move(s));
    }
  }
  if (member_count == 0) {
    return false;
  }
  for (const auto& s : data_set) {
    code_set.erase(s);
  }
  for (const auto& s : code_set) {
    undef_set.erase(s);
  }
  for (const auto& s : data_set) {
    undef_set.erase(s);
  }
  out.defined_code.assign(code_set.begin(), code_set.end());
  out.defined_data.assign(data_set.begin(), data_set.end());
  out.undefined.assign(undef_set.begin(), undef_set.end());
  link_internal::SortUniqueStrings(out.defined_code);
  link_internal::SortUniqueStrings(out.defined_data);
  link_internal::SortUniqueStrings(out.undefined);
  return true;
}

}  // namespace Agni
