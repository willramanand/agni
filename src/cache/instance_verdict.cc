#include "cache/instance_verdict.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "base/length_prefix.h"
#include "cache/files.h"
#include "cache/partition_effects.h"
#include "cache/partition_fields.h"
#include "cache/record_fields.h"
#include "hash.hpp"
#include "model/body_effects.h"
#include "model/program.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "target.hpp"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::atomic_write_file;
using cache_internal::field;
using cache_internal::parse_hex;
using cache_internal::partition_compiler_fingerprint;
using cache_internal::take_len_prefixed_sv;

namespace {
constexpr std::string_view instance_verdict_header =
    "crux-instance-verdict 1\n";
constexpr std::string_view instance_verdict_mac_domain =
    "crux-instance-verdict-mac-1\n";
}  // namespace

size_t instance_verdict_size_bound(size_t entries) {
  const uint64_t floor = uint64_t{8} << 20;
  const uint64_t scaled = floor + static_cast<uint64_t>(entries) * 1024;
  return static_cast<size_t>(
      std::min<uint64_t>(scaled, instance_verdict_max_bytes));
}

bool instance_verdict_cache_enabled() {
  if (const auto val =
          EnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_CACHE")) {
    if (*val == "off" || *val == "0" || *val == "false") {
      return false;
    }
  }
  return true;
}

std::optional<fs::path> instance_verdict_cache_directory() {
  if (const auto custom = AgniEnv("INSTANCE_VERDICT_CACHE");
      custom && !custom->empty()) {
    return fs::path(*custom);
  }
  const auto secret_path = cache_secret_path();
  if (secret_path.empty()) {
    return std::nullopt;
  }
  return secret_path.parent_path() / "instance-verdicts";
}

Digest InstanceVerdictKeyInputs::combined_key(const Digest& secret) const {
  Hasher hasher(secret);
  hasher.update("crux-instance-verdict-key-1\n");
  field(hasher, instance_id);
  field(hasher, slot_digest);
  field(hasher, template_digest);
  field(hasher, substitution_digest);
  field(hasher, layout_digest);
  field(hasher, impl_digest);
  field(hasher, const_digest);
  field(hasher, receiver_result_digest);
  std::vector<Digest> deps = dep_keys;
  std::sort(deps.begin(), deps.end(), [](const Digest& a, const Digest& b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
  });
  field(hasher, std::to_string(deps.size()));
  for (const auto& dep : deps) {
    field(hasher, dep);
  }
  return hasher.digest();
}

Digest compute_instance_verdict_slot_key(const Digest& secret,
                                         const Program& program,
                                         bool whole_program,
                                         bool cross_unit_inline,
                                         bool recheck_borrows) {
  Hasher hasher(secret);
  hasher.update("crux-instance-verdict-slot-1\n");
  field(hasher, partition_compiler_fingerprint(program));
  field(hasher, whole_program ? "1" : "0");
  field(hasher, cross_unit_inline ? "1" : "0");
  field(hasher, recheck_borrows ? "1" : "0");
  field(hasher, program.executable_build ? "1" : "0");
  field(hasher, program.library_build ? "1" : "0");
  field(hasher, program.target ? target_description_json(*program.target) : "");
  if (!program.units.empty()) {
    field(hasher,
          program.units[0]->source ? program.units[0]->source->path : "");
    field(hasher, program.units[0]->package_id);
  }
  return hasher.digest();
}

std::optional<std::string> format_instance_verdict_cache(
    const Digest& secret, const InstanceVerdictCache& cache) {
  if (cache.entries.size() > instance_verdict_entry_limit) {
    return std::nullopt;
  }
  std::string body;
  body.reserve(1024 + cache.entries.size() * 640);
  body += "slot " + to_hex(cache.slot_key) + '\n';
  body += "entries " + std::to_string(cache.entries.size()) + '\n';
  for (const auto& entry : cache.entries) {
    if (entry.dep_keys.size() > instance_verdict_dep_limit ||
        entry.instance_id.size() > kSummaryEffectStrLimit) {
      return std::nullopt;
    }
    body += "e ";
    AppendLengthPrefixed(body, entry.instance_id);
    body += ' ';
    body += entry.passed ? '1' : '0';
    body += ' ';
    body += entry.is_async ? '1' : '0';
    body += ' ' + to_hex(entry.verdict_key);
    body += ' ' + to_hex(entry.template_digest);
    body += ' ' + to_hex(entry.substitution_digest);
    body += ' ' + to_hex(entry.layout_digest);
    body += ' ' + to_hex(entry.impl_digest);
    body += ' ' + to_hex(entry.const_digest);
    body += ' ' + to_hex(entry.receiver_result_digest);
    body += ' ' + std::to_string(entry.dep_keys.size()) + '\n';
    for (const auto& dep : entry.dep_keys) {
      body += "d " + to_hex(dep) + '\n';
    }
  }
  if (instance_verdict_header.size() + 69 + body.size() >
      instance_verdict_max_bytes) {
    return std::nullopt;
  }
  Hasher mac_hasher(secret);
  mac_hasher.update(instance_verdict_mac_domain).update(body);
  return std::string(instance_verdict_header) + "mac " +
         to_hex(mac_hasher.digest()) + '\n' + body;
}

std::optional<InstanceVerdictCache> parse_instance_verdict_cache(
    const Digest& secret, std::string_view bytes, size_t max_bytes) {
  if (bytes.size() > max_bytes || bytes.size() > instance_verdict_max_bytes ||
      !bytes.starts_with(instance_verdict_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(instance_verdict_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + 64 + 1 || !bytes.starts_with(mac_tag) ||
      bytes[mac_tag.size() + 64] != '\n') {
    return std::nullopt;
  }
  const auto recorded = parse_hex(bytes.substr(mac_tag.size(), 64));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + 64 + 1);
  Hasher mac_hasher(secret);
  mac_hasher.update(instance_verdict_mac_domain).update(bytes);
  const Digest computed = mac_hasher.digest();
  if (!DigestEqual(*recorded, computed)) {
    return std::nullopt;
  }

  auto next_line = [&](std::string_view& line) -> bool {
    if (bytes.empty()) {
      return false;
    }
    const size_t nl = bytes.find('\n');
    if (nl == std::string_view::npos) {
      return false;
    }
    line = bytes.substr(0, nl);
    bytes.remove_prefix(nl + 1);
    return true;
  };
  auto take_tok = [](std::string_view& cur) -> std::optional<std::string_view> {
    if (cur.empty()) {
      return std::nullopt;
    }
    const size_t sp = cur.find(' ');
    if (sp == std::string_view::npos) {
      auto out = cur;
      cur = {};
      return out;
    }
    auto out = cur.substr(0, sp);
    cur.remove_prefix(sp + 1);
    return out;
  };
  auto take_digest = [&](std::string_view& cur) -> std::optional<Digest> {
    const auto tok = take_tok(cur);
    return tok ? parse_hex(*tok) : std::nullopt;
  };
  auto parse_u64 = [](std::string_view sv,
                      size_t max_val) -> std::optional<size_t> {
    if (sv.empty()) {
      return std::nullopt;
    }
    size_t v = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || v > max_val) {
      return std::nullopt;
    }
    return v;
  };

  InstanceVerdictCache cache;
  std::string_view line;
  if (!next_line(line) || !line.starts_with("slot ")) {
    return std::nullopt;
  }
  line.remove_prefix(5);
  const auto slot = parse_hex(line);
  if (!slot) {
    return std::nullopt;
  }
  cache.slot_key = *slot;

  if (!next_line(line) || !line.starts_with("entries ")) {
    return std::nullopt;
  }
  line.remove_prefix(8);
  const auto count = parse_u64(line, instance_verdict_entry_limit);
  if (!count) {
    return std::nullopt;
  }
  cache.entries.reserve(*count);

  for (size_t i = 0; i < *count; ++i) {
    if (!next_line(line) || !line.starts_with("e ")) {
      return std::nullopt;
    }
    line.remove_prefix(2);
    const auto id_sv = take_len_prefixed_sv(line, kSummaryEffectStrLimit);
    if (!id_sv || line.empty() || line.front() != ' ') {
      return std::nullopt;
    }
    line.remove_prefix(1);
    const auto passed_tok = take_tok(line);
    const auto async_tok = take_tok(line);
    if (!passed_tok || !async_tok ||
        (*passed_tok != "0" && *passed_tok != "1") ||
        (*async_tok != "0" && *async_tok != "1")) {
      return std::nullopt;
    }
    const auto vk = take_digest(line);
    const auto td = take_digest(line);
    const auto sd = take_digest(line);
    const auto ld = take_digest(line);
    const auto id = take_digest(line);
    const auto cd = take_digest(line);
    const auto rd = take_digest(line);
    const auto dep_tok = take_tok(line);
    if (!vk || !td || !sd || !ld || !id || !cd || !rd || !dep_tok ||
        !line.empty()) {
      return std::nullopt;
    }
    const auto dep_count = parse_u64(*dep_tok, instance_verdict_dep_limit);
    if (!dep_count) {
      return std::nullopt;
    }
    InstanceVerdictEntry entry;
    entry.instance_id = std::string(*id_sv);
    entry.passed = (*passed_tok == "1");
    entry.is_async = (*async_tok == "1");
    entry.verdict_key = *vk;
    entry.template_digest = *td;
    entry.substitution_digest = *sd;
    entry.layout_digest = *ld;
    entry.impl_digest = *id;
    entry.const_digest = *cd;
    entry.receiver_result_digest = *rd;
    entry.dep_keys.reserve(*dep_count);
    for (size_t d = 0; d < *dep_count; ++d) {
      if (!next_line(line) || !line.starts_with("d ")) {
        return std::nullopt;
      }
      line.remove_prefix(2);
      const auto dep_d = parse_hex(line);
      if (!dep_d) {
        return std::nullopt;
      }
      entry.dep_keys.push_back(*dep_d);
    }
    cache.entries.push_back(std::move(entry));
  }

  if (!bytes.empty()) {
    return std::nullopt;
  }
  return cache;
}

std::optional<InstanceVerdictCache> read_instance_verdict_cache(
    const Digest& secret, const fs::path& file, size_t max_bytes) {
  max_bytes = std::min(max_bytes, instance_verdict_max_bytes);
  try {
    if (file.empty()) {
      return std::nullopt;
    }
    const fs::path parent = file.parent_path();
    if (!parent.empty()) {
      RequireNoLinks(parent, file.filename(), "instance verdict file");
    }
    const auto read = ReadBounded(file, max_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return parse_instance_verdict_cache(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool write_instance_verdict_cache(const Digest& secret, const fs::path& dir,
                                  const InstanceVerdictCache& cache) {
  try {
    const auto formatted = format_instance_verdict_cache(secret, cache);
    if (!formatted) {
      return false;
    }
    return atomic_write_file(dir, to_hex(cache.slot_key) + ".iver",
                             "instance verdict", *formatted);
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace crux
