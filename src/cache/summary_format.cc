#include "cache/summary_format.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/digest_bytes.h"
#include "cache/summary_limits.h"
#include "model/BodyEffects.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni {

using cache_internal::DigestBytes;
namespace {
constexpr std::string_view kSummaryHeaderV3 = "crux-summary-3\n";
constexpr std::string_view kSummaryMacDomainV3 = "crux-summary-mac-3\n";
constexpr std::string_view kSummaryHeaderV4 = "crux-summary-4\n";
constexpr std::string_view kSummaryMacDomainV4 = "crux-summary-mac-4\n";
constexpr std::string_view kSummaryHeaderV5 = "crux-summary-5\n";
constexpr std::string_view kSummaryMacDomainV5 = "crux-summary-mac-5\n";
constexpr std::string_view kSizeHeader = "crux-summary-size-1 ";
constexpr std::string_view kSizeMacDomain = "crux-summary-size-mac-1\n";
constexpr size_t kHexDigits = 2 * k_HashSize;

constexpr std::array<std::string_view, 13> kSummaryEffectWireNames{
    "type_instance",    "tuple",          "result_shape",    "dynamic_call",
    "generic_call",     "closure",        "async_operation", "async_poll",
    "operation_poll",   "write_instance", "diagnostic",      "registry",
    "borrow_diagnostic"};
static_assert(kSummaryEffectWireNames.size() ==
              static_cast<size_t>(SummaryEffect::kCount));

std::optional<SummaryEffect> ParseEffectKind(std::string_view name) {
  for (size_t i = 0; i <= static_cast<size_t>(SummaryEffect::kWriteInstance);
       ++i) {
    if (kSummaryEffectWireNames[i] == name) {
      return static_cast<SummaryEffect>(i);
    }
  }
  return std::nullopt;
}

Digest SummaryMac(const Digest& secret, std::string_view domain,
                  std::string_view body) {
  Hasher hasher(secret);
  hasher.Update(domain).Update(body);
  return hasher.GetDigest();
}
std::optional<Digest> ParseDigest(std::string_view text) {
  if (text.size() != kHexDigits) {
    return std::nullopt;
  }
  Digest digest{};
  for (size_t i = 0; i < k_HashSize; ++i) {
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
std::optional<size_t> ParseCount(std::string_view text, size_t limit) {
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
std::optional<std::string_view> NextLine(std::string_view& bytes) {
  const auto end = bytes.find('\n');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto line = bytes.substr(0, end);
  bytes.remove_prefix(end + 1);
  return line;
}
// Splits off the text up to the next space.
std::optional<std::string_view> Word(std::string_view& line) {
  const auto end = line.find(' ');
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  const auto token = line.substr(0, end);
  line.remove_prefix(end + 1);
  return token;
}
Digest SizeMac(const Digest& secret, uint64_t size) {
  Hasher hasher(secret);
  hasher.Update(kSizeMacDomain).Update(std::to_string(size));
  return hasher.GetDigest();
}
// "<start>:<end>" with start < end <= summary_offset_limit, or "-".
bool ParseBodySpan(std::string_view text, SummaryFunction& function) {
  if (text == "-") {
    return true;
  }
  const auto colon = text.find(':');
  if (colon == std::string_view::npos) {
    return false;
  }
  const auto start = ParseCount(text.substr(0, colon), kSummaryOffsetLimit);
  const auto end = ParseCount(text.substr(colon + 1), kSummaryOffsetLimit);
  if (!start || !end || *start >= *end) {
    return false;
  }
  function.body_start = static_cast<uint32_t>(*start);
  function.body_end = static_cast<uint32_t>(*end);
  return true;
}
std::optional<std::string_view> ParseSizedField(std::string_view& line,
                                                size_t max_len,
                                                bool require_trailing_space) {
  const auto colon = line.find(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const auto len = ParseCount(line.substr(0, colon), max_len);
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
std::string FormatSummaries(const Digest& secret, const SummaryFile& file) {
  std::string body;
  bool has_surface_deps = false;
  for (const auto& unit : file.units) {
    if (unit.effects.size() > kSummaryEffectLimit ||
        unit.surface_deps.size() > kSummaryUnitLimit ||
        unit.inferred_views.size() > kSummaryFunctionLimit ||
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
          !seen_sdeps.emplace(DigestBytes(sd.unit_key)).second) {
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
    body += "unit " + ToHex(unit.predict) + ' ' + ToHex(unit.input) + ' ' +
            ToHex(unit.source) + ' ' + std::to_string(unit.functions.size()) +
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
      body += "dep " + ToHex(dep) + '\n';
    }
    for (const auto& fx : unit.effects) {
      const auto kind_name =
          kSummaryEffectWireNames[static_cast<size_t>(fx.kind)];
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
      body += "sdep " + ToHex(sd.unit_key) + ' ' +
              std::to_string(static_cast<unsigned>(sd.consumed_mask)) + ' ' +
              (sd.replace_bit ? '1' : '0') + ' ' + ToHex(sd.surface.decl) +
              ' ' + ToHex(sd.surface.layout) + ' ' +
              ToHex(sd.surface.borrow_export) + ' ' +
              ToHex(sd.surface.inline_body) + '\n';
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
      has_surface_deps ? kSummaryHeaderV5 : kSummaryHeaderV4;
  const std::string_view mac_dom =
      has_surface_deps ? kSummaryMacDomainV5 : kSummaryMacDomainV4;
  return std::string(hdr) + "mac " + ToHex(SummaryMac(secret, mac_dom, body)) +
         '\n' + body;
}

std::optional<SummaryFile> ParseSummaries(const Digest& secret,
                                          std::string_view bytes,
                                          size_t max_bytes) {
  if (bytes.size() > max_bytes) {
    return std::nullopt;
  }
  bool allow_effects = false;
  bool allow_surface_deps = false;
  std::string_view mac_domain;
  if (bytes.starts_with(kSummaryHeaderV5)) {
    bytes.remove_prefix(kSummaryHeaderV5.size());
    mac_domain = kSummaryMacDomainV5;
    allow_effects = true;
    allow_surface_deps = true;
  } else if (bytes.starts_with(kSummaryHeaderV4)) {
    bytes.remove_prefix(kSummaryHeaderV4.size());
    mac_domain = kSummaryMacDomainV4;
    allow_effects = true;
  } else if (bytes.starts_with(kSummaryHeaderV3)) {
    bytes.remove_prefix(kSummaryHeaderV3.size());
    mac_domain = kSummaryMacDomainV3;
  } else {
    return std::nullopt;
  }
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexDigits + 1 ||
      !bytes.starts_with(kMacTag) ||
      bytes[kMacTag.size() + kHexDigits] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseDigest(bytes.substr(kMacTag.size(), kHexDigits));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexDigits + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, SummaryMac(secret, mac_domain, bytes))) {
    return std::nullopt;
  }
  SummaryFile file;
  std::unordered_map<std::string, bool> seen, seen_source;
  while (!bytes.empty()) {
    auto line = NextLine(bytes);
    if (!line || !line->starts_with("unit ") ||
        file.units.size() >= kSummaryUnitLimit) {
      return std::nullopt;
    }
    line->remove_prefix(5);
    const auto predict_text = Word(*line);
    const auto input_text = Word(*line);
    const auto source_text = Word(*line);
    if (!predict_text || !input_text || !source_text) {
      return std::nullopt;
    }
    const auto predict = ParseDigest(*predict_text);
    const auto input = ParseDigest(*input_text);
    const auto source = ParseDigest(*source_text);
    const auto count = ParseCount(*line, kSummaryFunctionLimit);
    if (!predict || !input || !source || !count || *count > bytes.size() / 5 ||
        !seen.emplace(DigestBytes(*predict), true).second ||
        !seen_source.emplace(DigestBytes(*source), true).second) {
      return std::nullopt;
    }
    UnitSummary unit{*predict, *input, *source, {}, {}, {}, {}, {}};
    for (size_t i = 0; i < *count; ++i) {
      auto fn = NextLine(bytes);
      if (!fn || !fn->starts_with("fn ")) {
        return std::nullopt;
      }
      fn->remove_prefix(3);
      const auto index_text = Word(*fn);
      const auto bits = Word(*fn);
      const auto span_text = Word(*fn);
      if (!index_text || !bits || !span_text) {
        return std::nullopt;
      }
      const auto index = ParseCount(*index_text, kSummaryFunctionLimit - 1);
      if (!index ||
          (!unit.functions.empty() && *index <= unit.functions.back().index)) {
        return std::nullopt;
      }
      SummaryFunction function;
      function.index = static_cast<uint32_t>(*index);
      if (!ParseBodySpan(*span_text, function)) {
        return std::nullopt;
      }
      if (*bits != "-") {
        if (bits->empty() || bits->size() > kSummaryParameterLimit) {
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
      const auto length = ParseCount(fn->substr(0, colon), kSummaryNameLimit);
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
    constexpr std::string_view kDepTag = "dep ";
    while (bytes.starts_with(kDepTag)) {
      auto dep = NextLine(bytes);
      if (!dep || unit.deps.size() >= kSummaryUnitLimit) {
        return std::nullopt;
      }
      dep->remove_prefix(kDepTag.size());
      const auto digest = ParseDigest(*dep);
      if (!digest || *digest == unit.predict ||
          (!unit.deps.empty() && !(unit.deps.back() < *digest))) {
        return std::nullopt;
      }
      unit.deps.push_back(*digest);
    }
    // L4.2 (v4 only): bounded "fx <kind> <plen>:<primary> <mlen>:<member>
    // <arg_count>
    // [<alen>:<arg>...]\n".
    constexpr std::string_view kFxTag = "fx ";
    while (bytes.starts_with(kFxTag)) {
      if (!allow_effects) {
        return std::nullopt;
      }
      auto fx = NextLine(bytes);
      if (!fx || unit.effects.size() >= kSummaryEffectLimit) {
        return std::nullopt;
      }
      fx->remove_prefix(kFxTag.size());
      const auto kind_text = Word(*fx);
      if (!kind_text) {
        return std::nullopt;
      }
      const auto kind = ParseEffectKind(*kind_text);
      if (!kind) {
        return std::nullopt;
      }
      const auto primary = ParseSizedField(*fx, kSummaryEffectStrLimit, true);
      const auto member = ParseSizedField(*fx, kSummaryEffectStrLimit, true);
      if (!primary || !member) {
        return std::nullopt;
      }
      std::optional<size_t> arg_count;
      const auto space = fx->find(' ');
      if (space == std::string_view::npos) {
        arg_count = ParseCount(*fx, kSummaryEffectArgLimit);
        fx->remove_prefix(fx->size());
      } else {
        arg_count = ParseCount(fx->substr(0, space), kSummaryEffectArgLimit);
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
            ParseSizedField(*fx, kSummaryEffectStrLimit, need_space);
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
    constexpr std::string_view kSdepTag = "sdep ";
    std::unordered_set<std::string> seen_sdeps;
    while (bytes.starts_with(kSdepTag)) {
      if (!allow_surface_deps ||
          unit.surface_deps.size() >= kSummaryUnitLimit) {
        return std::nullopt;
      }
      auto sd_line = NextLine(bytes);
      if (!sd_line) {
        return std::nullopt;
      }
      sd_line->remove_prefix(kSdepTag.size());
      const auto unit_key_tok = Word(*sd_line);
      const auto mask_tok = Word(*sd_line);
      const auto rep_tok = Word(*sd_line);
      const auto decl_tok = Word(*sd_line);
      const auto layout_tok = Word(*sd_line);
      const auto borrow_tok = Word(*sd_line);
      if (!unit_key_tok || !mask_tok || !rep_tok || !decl_tok || !layout_tok ||
          !borrow_tok || sd_line->empty()) {
        return std::nullopt;
      }
      const auto unit_key = ParseDigest(*unit_key_tok);
      const auto mask =
          ParseCount(*mask_tok, surface_facet_mask(SurfaceFacet::All));
      const auto decl = ParseDigest(*decl_tok);
      const auto layout = ParseDigest(*layout_tok);
      const auto borrow_export = ParseDigest(*borrow_tok);
      const auto inline_body = ParseDigest(*sd_line);
      if (!unit_key || !mask ||
          !valid_surface_mask(static_cast<uint8_t>(*mask)) ||
          (*rep_tok != "0" && *rep_tok != "1") || !decl || !layout ||
          !borrow_export || !inline_body ||
          DigestEqual(*unit_key, unit.predict) ||
          !seen_sdeps.emplace(DigestBytes(*unit_key)).second) {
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
    constexpr std::string_view kIrvTag = "irv ";
    while (bytes.starts_with(kIrvTag)) {
      if (!allow_surface_deps ||
          unit.inferred_views.size() >= kSummaryFunctionLimit) {
        return std::nullopt;
      }
      auto iv_line = NextLine(bytes);
      if (!iv_line) {
        return std::nullopt;
      }
      iv_line->remove_prefix(kIrvTag.size());
      const auto fn_tok = next_tok(*iv_line);
      const auto name_tok = next_tok(*iv_line);
      const auto synth_tok = next_tok(*iv_line);
      const auto act_tok = next_tok(*iv_line);
      const auto cnt_tok = next_tok(*iv_line);
      if (!fn_tok || !name_tok || !synth_tok || !act_tok || !cnt_tok) {
        return std::nullopt;
      }
      const auto fn_idx = ParseCount(*fn_tok, kSummaryFunctionLimit - 1);
      const auto colon = name_tok->find(':');
      const auto name_len =
          colon == std::string_view::npos
              ? std::nullopt
              : ParseCount(name_tok->substr(0, colon), kSummaryNameLimit);
      const auto cnt = ParseCount(*cnt_tok, kSummaryParameterLimit);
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
        const auto plen = ParseCount(*plen_tok, kSummaryParameterLimit);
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
          const auto fidx = ParseCount(*idx_tok, kSummaryParameterLimit);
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

std::expected<SummaryFile, SummaryStale> ParseSummariesChecked(
    const Digest& secret, std::string_view bytes, size_t max_bytes) {
  auto parsed = ParseSummaries(secret, bytes, max_bytes);
  if (!parsed) {
    return std::unexpected(SummaryStale{});
  }
  return *parsed;
}

std::string FormatSummarySize(const Digest& secret, uint64_t size) {
  return std::string(kSizeHeader) + std::to_string(size) + ' ' +
         ToHex(SizeMac(secret, size)) + '\n';
}

std::optional<uint64_t> ParseSummarySize(const Digest& secret,
                                         std::string_view bytes) {
  if (bytes.size() > kSummarySizeFileBound || !bytes.starts_with(kSizeHeader) ||
      !bytes.ends_with('\n')) {
    return std::nullopt;
  }
  bytes.remove_prefix(kSizeHeader.size());
  bytes.remove_suffix(1);
  const auto size_text = Word(bytes);
  if (!size_text) {
    return std::nullopt;
  }
  const auto size = ParseCount(*size_text, SummarySizeBound(uint64_t{1} << 41));
  const auto recorded = ParseDigest(bytes);
  if (!size || !recorded || !DigestEqual(*recorded, SizeMac(secret, *size))) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(*size);
}

}  // namespace Agni
