#include "cache/summary_format.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/digest_bytes.h"
#include "cache/summary_records.h"
#include "hash.hpp"
#include "model/body_effects.h"
#include "model/function.h"
#include "model/summary_stale.h"
#include "model/surface_hash.h"

namespace crux {

using cache_internal::digest_bytes;
namespace {
constexpr std::string_view summary_header_v3 = "crux-summary-3\n";
constexpr std::string_view summary_mac_domain_v3 = "crux-summary-mac-3\n";
constexpr std::string_view summary_header_v4 = "crux-summary-4\n";
constexpr std::string_view summary_mac_domain_v4 = "crux-summary-mac-4\n";
constexpr std::string_view summary_header_v5 = "crux-summary-5\n";
constexpr std::string_view summary_mac_domain_v5 = "crux-summary-mac-5\n";
constexpr std::string_view size_header = "crux-summary-size-1 ";
constexpr std::string_view size_mac_domain = "crux-summary-size-mac-1\n";
constexpr size_t hex_digits = 2 * hash_size;

constexpr std::array<std::string_view, 13> summary_effect_wire_names{
    "type_instance",    "tuple",          "result_shape",    "dynamic_call",
    "generic_call",     "closure",        "async_operation", "async_poll",
    "operation_poll",   "write_instance", "diagnostic",      "registry",
    "borrow_diagnostic"};
static_assert(summary_effect_wire_names.size() ==
              static_cast<size_t>(SummaryEffect::kCount));

std::optional<SummaryEffect> parse_effect_kind(std::string_view name) {
  for (size_t i = 0; i <= static_cast<size_t>(SummaryEffect::kWriteInstance);
       ++i) {
    if (summary_effect_wire_names[i] == name) {
      return static_cast<SummaryEffect>(i);
    }
  }
  return std::nullopt;
}

Digest summary_mac(const Digest& secret, std::string_view domain,
                   std::string_view body) {
  Hasher hasher(secret);
  hasher.update(domain).update(body);
  return hasher.digest();
}
std::optional<Digest> parse_digest(std::string_view text) {
  if (text.size() != hex_digits) {
    return std::nullopt;
  }
  Digest digest{};
  for (size_t i = 0; i < hash_size; ++i) {
    unsigned value = 0;
    for (size_t j = 0; j < 2; ++j) {
      const char c = text[2 * i + j];
      unsigned nibble = 0;
      if (c >= '0' && c <= '9') {
        nibble = static_cast<unsigned>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        nibble = static_cast<unsigned>(c - 'a' + 10);
      } else {
        return std::nullopt;
      }
      value = value * 16 + nibble;
    }
    digest[i] = static_cast<unsigned char>(value);
  }
  return digest;
}
// Decimal without sign or leading zeros, at most `limit`.
std::optional<size_t> parse_count(std::string_view text, size_t limit) {
  if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
    return std::nullopt;
  }
  size_t value = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() ||
      value > limit) {
    return std::nullopt;
  }
  return value;
}
// The next `\n`-terminated line (without it), or nothing at the end / on a
// missing newline.
std::optional<std::string_view> next_line(std::string_view& bytes) {
  const auto end = bytes.find('\n');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = bytes.substr(0, end);
  bytes.remove_prefix(end + 1);
  return line;
}
// Splits off the text up to the next space.
std::optional<std::string_view> word(std::string_view& line) {
  const auto end = line.find(' ');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto token = line.substr(0, end);
  line.remove_prefix(end + 1);
  return token;
}
Digest size_mac(const Digest& secret, uint64_t size) {
  Hasher hasher(secret);
  hasher.update(size_mac_domain).update(std::to_string(size));
  return hasher.digest();
}
// "<start>:<end>" with start < end <= summary_offset_limit, or "-".
bool parse_body_span(std::string_view text, SummaryFunction& function) {
  if (text == "-") {
    return true;
  }
  const auto colon = text.find(':');
  if (colon == std::string_view::npos) {
    return false;
  }
  const auto start = parse_count(text.substr(0, colon), summary_offset_limit);
  const auto end = parse_count(text.substr(colon + 1), summary_offset_limit);
  if (!start || !end || *start >= *end) {
    return false;
  }
  function.body_start = static_cast<uint32_t>(*start);
  function.body_end = static_cast<uint32_t>(*end);
  return true;
}
std::optional<std::string_view> parse_sized_field(std::string_view& line,
                                                  size_t max_len,
                                                  bool require_trailing_space) {
  const auto colon = line.find(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const auto len = parse_count(line.substr(0, colon), max_len);
  if (!len || line.size() - colon - 1 < *len) {
    return std::nullopt;
  }
  const auto value = line.substr(colon + 1, *len);
  line.remove_prefix(colon + 1 + *len);
  if (require_trailing_space) {
    if (line.empty() || line[0] != ' ') {
      return std::nullopt;
    }
    line.remove_prefix(1);
  }
  return value;
}
}  // namespace
std::string format_summaries(const Digest& secret, const SummaryFile& file) {
  std::string body;
  bool has_surface_deps = false;
  for (const auto& unit : file.units) {
    if (unit.effects.size() > kSummaryEffectLimit ||
        unit.surface_deps.size() > summary_unit_limit ||
        unit.inferred_views.size() > summary_function_limit ||
        !std::all_of(unit.effects.begin(), unit.effects.end(),
                     ValidateRecordedEffect)) {
      continue;
    }
    bool sdeps_ok = true;
    std::unordered_set<std::string> seen_sdeps;
    seen_sdeps.reserve(unit.surface_deps.size());
    for (const auto& sd : unit.surface_deps) {
      if (!valid_surface_mask(sd.consumed_mask) ||
          DigestEqual(sd.unit_key, unit.predict) ||
          !seen_sdeps.emplace(digest_bytes(sd.unit_key)).second) {
        sdeps_ok = false;
        break;
      }
    }
    if (!sdeps_ok) {
      continue;
    }
    if (!unit.surface_deps.empty() || !unit.inferred_views.empty()) {
      has_surface_deps = true;
    }
    body += "unit " + to_hex(unit.predict) + ' ' + to_hex(unit.input) + ' ' +
            to_hex(unit.source) + ' ' + std::to_string(unit.functions.size()) +
            '\n';
    for (const auto& f : unit.functions) {
      body += "fn " + std::to_string(f.index) + ' ';
      if (f.replaces.empty()) {
        body += '-';
      }
      for (const bool bit : f.replaces) {
        body += bit ? '1' : '0';
      }
      if (f.body_end != 0) {
        body += ' ' + std::to_string(f.body_start) + ':' +
                std::to_string(f.body_end);
      } else {
        body += " -";
      }
      body += ' ' + std::to_string(f.name.size()) + ':' + f.name + '\n';
    }
    for (const auto& dep : unit.deps) {
      body += "dep " + to_hex(dep) + '\n';
    }
    for (const auto& fx : unit.effects) {
      const auto kind_name =
          summary_effect_wire_names[static_cast<size_t>(fx.kind)];
      body += "fx ";
      body.append(kind_name);
      body += ' ' + std::to_string(fx.primary.size()) + ':' + fx.primary + ' ' +
              std::to_string(fx.member.size()) + ':' + fx.member + ' ' +
              std::to_string(fx.args.size());
      for (const auto& arg : fx.args) {
        body += ' ' + std::to_string(arg.size()) + ':' + arg;
      }
      body += '\n';
    }
    for (const auto& sd : unit.surface_deps) {
      body += "sdep " + to_hex(sd.unit_key) + ' ' +
              std::to_string(static_cast<unsigned>(sd.consumed_mask)) + ' ' +
              (sd.replace_bit ? '1' : '0') + ' ' + to_hex(sd.surface.decl) +
              ' ' + to_hex(sd.surface.layout) + ' ' +
              to_hex(sd.surface.borrow_export) + ' ' +
              to_hex(sd.surface.inline_body) + '\n';
    }
    for (const auto& iv : unit.inferred_views) {
      body += "irv " + std::to_string(iv.fn_index) + ' ' +
              std::to_string(iv.link_name.size()) + ':' + iv.link_name + ' ' +
              (iv.is_synthesized ? '1' : '0') + ' ' +
              (iv.view.active ? '1' : '0') + ' ' +
              std::to_string(iv.view.entries.size());
      for (const auto& e : iv.view.entries) {
        body += ' ' + std::to_string(e.exclusive ? 1 : 0) + ' ' +
                std::to_string(e.field_indices.size());
        for (const size_t idx : e.field_indices) {
          body += ' ' + std::to_string(idx);
        }
      }
      body += '\n';
    }
  }
  const std::string_view hdr =
      has_surface_deps ? summary_header_v5 : summary_header_v4;
  const std::string_view mac_dom =
      has_surface_deps ? summary_mac_domain_v5 : summary_mac_domain_v4;
  return std::string(hdr) + "mac " +
         to_hex(summary_mac(secret, mac_dom, body)) + '\n' + body;
}

std::optional<SummaryFile> parse_summaries(const Digest& secret,
                                           std::string_view bytes,
                                           size_t max_bytes) {
  if (bytes.size() > max_bytes) {
    return std::nullopt;
  }
  bool allow_effects = false;
  bool allow_surface_deps = false;
  std::string_view mac_domain;
  if (bytes.starts_with(summary_header_v5)) {
    bytes.remove_prefix(summary_header_v5.size());
    mac_domain = summary_mac_domain_v5;
    allow_effects = true;
    allow_surface_deps = true;
  } else if (bytes.starts_with(summary_header_v4)) {
    bytes.remove_prefix(summary_header_v4.size());
    mac_domain = summary_mac_domain_v4;
    allow_effects = true;
  } else if (bytes.starts_with(summary_header_v3)) {
    bytes.remove_prefix(summary_header_v3.size());
    mac_domain = summary_mac_domain_v3;
  } else {
    return std::nullopt;
  }
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_digits + 1 ||
      !bytes.starts_with(mac_tag) ||
      bytes[mac_tag.size() + hex_digits] != '\n') {
    return std::nullopt;
  }
  const auto recorded = parse_digest(bytes.substr(mac_tag.size(), hex_digits));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_digits + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, summary_mac(secret, mac_domain, bytes))) {
    return std::nullopt;
  }
  SummaryFile file;
  std::unordered_map<std::string, bool> seen, seen_source;
  while (!bytes.empty()) {
    auto line = next_line(bytes);
    if (!line || !line->starts_with("unit ") ||
        file.units.size() >= summary_unit_limit) {
      return std::nullopt;
    }
    line->remove_prefix(5);
    const auto predict_text = word(*line);
    const auto input_text = word(*line);
    const auto source_text = word(*line);
    if (!predict_text || !input_text || !source_text) {
      return std::nullopt;
    }
    const auto predict = parse_digest(*predict_text);
    const auto input = parse_digest(*input_text);
    const auto source = parse_digest(*source_text);
    const auto count = parse_count(*line, summary_function_limit);
    if (!predict || !input || !source || !count || *count > bytes.size() / 5 ||
        !seen.emplace(digest_bytes(*predict), true).second ||
        !seen_source.emplace(digest_bytes(*source), true).second) {
      return std::nullopt;
    }
    UnitSummary unit{*predict, *input, *source, {}, {}, {}, {}, {}};
    for (size_t i = 0; i < *count; ++i) {
      auto fn = next_line(bytes);
      if (!fn || !fn->starts_with("fn ")) {
        return std::nullopt;
      }
      fn->remove_prefix(3);
      const auto index_text = word(*fn);
      const auto bits = word(*fn);
      const auto span_text = word(*fn);
      if (!index_text || !bits || !span_text) {
        return std::nullopt;
      }
      const auto index = parse_count(*index_text, summary_function_limit - 1);
      if (!index ||
          (!unit.functions.empty() && *index <= unit.functions.back().index)) {
        return std::nullopt;
      }
      SummaryFunction function;
      function.index = static_cast<uint32_t>(*index);
      if (!parse_body_span(*span_text, function)) {
        return std::nullopt;
      }
      if (*bits != "-") {
        if (bits->empty() || bits->size() > summary_parameter_limit) {
          return std::nullopt;
        }
        for (const char c : *bits) {
          if (c != '0' && c != '1') {
            return std::nullopt;
          }
          function.replaces.push_back(c == '1');
        }
      }
      const auto colon = fn->find(':');
      if (colon == std::string_view::npos) {
        return std::nullopt;
      }
      const auto length = parse_count(fn->substr(0, colon), summary_name_limit);
      if (!length || fn->size() - colon - 1 != *length) {
        return std::nullopt;
      }
      function.name = std::string(fn->substr(colon + 1));
      unit.functions.push_back(std::move(function));
    }
    // P2 a4b: the unit's copy deps, strictly ascending (hex order = byte
    // order). a7: never the unit itself (summary_copies skips copies from the
    // own unit), so a self dep is forged or corrupt: the file is refused like
    // any other grammar break.
    constexpr std::string_view dep_tag = "dep ";
    while (bytes.starts_with(dep_tag)) {
      auto dep = next_line(bytes);
      if (!dep || unit.deps.size() >= summary_unit_limit) {
        return std::nullopt;
      }
      dep->remove_prefix(dep_tag.size());
      const auto digest = parse_digest(*dep);
      if (!digest || *digest == unit.predict ||
          (!unit.deps.empty() && !(unit.deps.back() < *digest))) {
        return std::nullopt;
      }
      unit.deps.push_back(*digest);
    }
    // L4.2 (v4 only): bounded "fx <kind> <plen>:<primary> <mlen>:<member>
    // <arg_count>
    // [<alen>:<arg>...]\n".
    constexpr std::string_view fx_tag = "fx ";
    while (bytes.starts_with(fx_tag)) {
      if (!allow_effects) {
        return std::nullopt;
      }
      auto fx = next_line(bytes);
      if (!fx || unit.effects.size() >= kSummaryEffectLimit) {
        return std::nullopt;
      }
      fx->remove_prefix(fx_tag.size());
      const auto kind_text = word(*fx);
      if (!kind_text) {
        return std::nullopt;
      }
      const auto kind = parse_effect_kind(*kind_text);
      if (!kind) {
        return std::nullopt;
      }
      const auto primary = parse_sized_field(*fx, kSummaryEffectStrLimit, true);
      const auto member = parse_sized_field(*fx, kSummaryEffectStrLimit, true);
      if (!primary || !member) {
        return std::nullopt;
      }
      std::optional<size_t> arg_count;
      const auto space = fx->find(' ');
      if (space == std::string_view::npos) {
        arg_count = parse_count(*fx, kSummaryEffectArgLimit);
        fx->remove_prefix(fx->size());
      } else {
        arg_count = parse_count(fx->substr(0, space), kSummaryEffectArgLimit);
        if (!arg_count || *arg_count == 0) {
          return std::nullopt;
        }
        fx->remove_prefix(space + 1);
      }
      if (!arg_count || *arg_count > fx->size() / 2) {
        return std::nullopt;
      }
      if (*arg_count == 0 && !fx->empty()) {
        return std::nullopt;
      }
      RecordedEffect effect;
      effect.kind = *kind;
      effect.primary = std::string(*primary);
      effect.member = std::string(*member);
      effect.args.reserve(*arg_count);
      for (size_t a = 0; a < *arg_count; ++a) {
        const bool need_space = (a + 1 < *arg_count);
        const auto arg =
            parse_sized_field(*fx, kSummaryEffectStrLimit, need_space);
        if (!arg) {
          return std::nullopt;
        }
        effect.args.emplace_back(*arg);
      }
      if (!fx->empty() || !ValidateRecordedEffect(effect)) {
        return std::nullopt;
      }
      unit.effects.push_back(std::move(effect));
    }
    // L4.4 (v5 only): bounded split surface deps for early cutoff.
    constexpr std::string_view sdep_tag = "sdep ";
    std::unordered_set<std::string> seen_sdeps;
    while (bytes.starts_with(sdep_tag)) {
      if (!allow_surface_deps ||
          unit.surface_deps.size() >= summary_unit_limit) {
        return std::nullopt;
      }
      auto sd_line = next_line(bytes);
      if (!sd_line) {
        return std::nullopt;
      }
      sd_line->remove_prefix(sdep_tag.size());
      const auto unit_key_tok = word(*sd_line);
      const auto mask_tok = word(*sd_line);
      const auto rep_tok = word(*sd_line);
      const auto decl_tok = word(*sd_line);
      const auto layout_tok = word(*sd_line);
      const auto borrow_tok = word(*sd_line);
      if (!unit_key_tok || !mask_tok || !rep_tok || !decl_tok || !layout_tok ||
          !borrow_tok || sd_line->empty()) {
        return std::nullopt;
      }
      const auto unit_key = parse_digest(*unit_key_tok);
      const auto mask =
          parse_count(*mask_tok, surface_facet_mask(SurfaceFacet::All));
      const auto decl = parse_digest(*decl_tok);
      const auto layout = parse_digest(*layout_tok);
      const auto borrow_export = parse_digest(*borrow_tok);
      const auto inline_body = parse_digest(*sd_line);
      if (!unit_key || !mask ||
          !valid_surface_mask(static_cast<uint8_t>(*mask)) ||
          (*rep_tok != "0" && *rep_tok != "1") || !decl || !layout ||
          !borrow_export || !inline_body ||
          DigestEqual(*unit_key, unit.predict) ||
          !seen_sdeps.emplace(digest_bytes(*unit_key)).second) {
        return std::nullopt;
      }
      SurfaceDependency sd;
      sd.unit_key = *unit_key;
      sd.consumed_mask = static_cast<uint8_t>(*mask);
      sd.replace_bit = (*rep_tok == "1");
      sd.surface = {*decl, *layout, *borrow_export, *inline_body};
      unit.surface_deps.push_back(sd);
    }
    // L-OWN.8 (v5 only): package-internal inferred receiver views (never hashed
    // externally).
    auto next_tok =
        [](std::string_view& cur) -> std::optional<std::string_view> {
      while (!cur.empty() && cur.front() == ' ') {
        cur.remove_prefix(1);
      }
      if (cur.empty()) {
        return std::nullopt;
      }
      const auto sp = cur.find(' ');
      const auto tok = sp == std::string_view::npos ? cur : cur.substr(0, sp);
      cur.remove_prefix(sp == std::string_view::npos ? cur.size() : sp + 1);
      return tok;
    };
    constexpr std::string_view irv_tag = "irv ";
    while (bytes.starts_with(irv_tag)) {
      if (!allow_surface_deps ||
          unit.inferred_views.size() >= summary_function_limit) {
        return std::nullopt;
      }
      auto iv_line = next_line(bytes);
      if (!iv_line) {
        return std::nullopt;
      }
      iv_line->remove_prefix(irv_tag.size());
      const auto fn_tok = next_tok(*iv_line);
      const auto name_tok = next_tok(*iv_line);
      const auto synth_tok = next_tok(*iv_line);
      const auto act_tok = next_tok(*iv_line);
      const auto cnt_tok = next_tok(*iv_line);
      if (!fn_tok || !name_tok || !synth_tok || !act_tok || !cnt_tok) {
        return std::nullopt;
      }
      const auto fn_idx = parse_count(*fn_tok, summary_function_limit - 1);
      const auto colon = name_tok->find(':');
      const auto name_len =
          colon == std::string_view::npos
              ? std::nullopt
              : parse_count(name_tok->substr(0, colon), summary_name_limit);
      const auto cnt = parse_count(*cnt_tok, summary_parameter_limit);
      if (!fn_idx || !name_len || name_tok->size() != colon + 1 + *name_len ||
          (*synth_tok != "0" && *synth_tok != "1") ||
          (*act_tok != "0" && *act_tok != "1") || !cnt) {
        return std::nullopt;
      }
      SummaryReceiverView iv;
      iv.fn_index = static_cast<uint32_t>(*fn_idx);
      iv.link_name = std::string(name_tok->substr(colon + 1));
      iv.is_synthesized = (*synth_tok == "1");
      iv.view.active = (*act_tok == "1");
      iv.view.entries.reserve(*cnt);
      for (size_t ei = 0; ei < *cnt; ++ei) {
        const auto excl_tok = next_tok(*iv_line);
        const auto plen_tok = next_tok(*iv_line);
        if (!excl_tok || !plen_tok || (*excl_tok != "0" && *excl_tok != "1")) {
          return std::nullopt;
        }
        const auto plen = parse_count(*plen_tok, summary_parameter_limit);
        if (!plen || *plen == 0) {
          return std::nullopt;
        }
        ReceiverViewEntry entry;
        entry.exclusive = (*excl_tok == "1");
        entry.field_indices.reserve(*plen);
        for (size_t pi = 0; pi < *plen; ++pi) {
          const auto idx_tok = next_tok(*iv_line);
          if (!idx_tok) {
            return std::nullopt;
          }
          const auto fidx = parse_count(*idx_tok, summary_parameter_limit);
          if (!fidx) {
            return std::nullopt;
          }
          entry.field_indices.push_back(*fidx);
        }
        iv.view.entries.push_back(std::move(entry));
      }
      if (!iv_line->empty()) {
        return std::nullopt;
      }
      unit.inferred_views.push_back(std::move(iv));
    }
    file.units.push_back(std::move(unit));
  }
  return file;
}

SummaryFile parse_summaries_checked(const Digest& secret,
                                    std::string_view bytes, size_t max_bytes) {
  auto parsed = parse_summaries(secret, bytes, max_bytes);
  if (!parsed) {
    throw SummaryStale{};
  }
  return *parsed;
}

std::string format_summary_size(const Digest& secret, uint64_t size) {
  return std::string(size_header) + std::to_string(size) + ' ' +
         to_hex(size_mac(secret, size)) + '\n';
}

std::optional<uint64_t> parse_summary_size(const Digest& secret,
                                           std::string_view bytes) {
  if (bytes.size() > summary_size_file_bound ||
      !bytes.starts_with(size_header) || !bytes.ends_with('\n')) {
    return std::nullopt;
  }
  bytes.remove_prefix(size_header.size());
  bytes.remove_suffix(1);
  const auto size_text = word(bytes);
  if (!size_text) {
    return std::nullopt;
  }
  const auto size =
      parse_count(*size_text, summary_size_bound(uint64_t{1} << 41));
  const auto recorded = parse_digest(bytes);
  if (!size || !recorded || !DigestEqual(*recorded, size_mac(secret, *size))) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(*size);
}

}  // namespace crux
