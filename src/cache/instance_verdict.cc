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
#include "base/hash.h"
#include "base/length_prefix.h"
#include "cache/files.h"
#include "cache/partition_effects.h"
#include "cache/record_fields.h"
#include "model/body_effects.h"
#include "model/program.h"
#include "partition/instance_verdict.h"
#include "platform/cache_location.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "target.hpp"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::AtomicWriteFile;
using cache_internal::HashField;
using cache_internal::ParseHex;
using cache_internal::PartitionCompilerFingerprint;

namespace {
constexpr std::string_view kInstanceVerdictHeader = "crux-instance-verdict 1\n";
constexpr std::string_view kInstanceVerdictMacDomain =
    "crux-instance-verdict-mac-1\n";
}  // namespace

size_t InstanceVerdictSizeBound(size_t entries) {
  const uint64_t floor = uint64_t{8} << 20;
  const uint64_t scaled = floor + static_cast<uint64_t>(entries) * 1024;
  return static_cast<size_t>(
      std::min<uint64_t>(scaled, kInstanceVerdictMaxBytes));
}

bool InstanceVerdictCacheEnabled() {
  if (const auto val =
          EnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_CACHE")) {
    if (*val == "off" || *val == "0" || *val == "false") {
      return false;
    }
  }
  return true;
}

std::optional<fs::path> InstanceVerdictCacheDirectory() {
  if (const auto custom = AgniEnv("INSTANCE_VERDICT_CACHE");
      custom && !custom->empty()) {
    return fs::path(*custom);
  }
  const auto secret_path = CacheSecretPath();
  if (secret_path.empty()) {
    return std::nullopt;
  }
  return secret_path.parent_path() / "instance-verdicts";
}

Digest ComputeInstanceVerdictSlotKey(const Digest& secret,
                                     const Program& program, bool whole_program,
                                     bool cross_unit_inline,
                                     bool recheck_borrows) {
  Hasher hasher(secret);
  hasher.Update("crux-instance-verdict-slot-1\n");
  HashField(hasher, PartitionCompilerFingerprint(program));
  HashField(hasher, whole_program ? "1" : "0");
  HashField(hasher, cross_unit_inline ? "1" : "0");
  HashField(hasher, recheck_borrows ? "1" : "0");
  HashField(hasher, program.executable_build ? "1" : "0");
  HashField(hasher, program.library_build ? "1" : "0");
  HashField(hasher,
            program.target ? target_description_json(*program.target) : "");
  if (!program.units.empty()) {
    HashField(hasher,
              program.units[0]->source ? program.units[0]->source->path : "");
    HashField(hasher, program.units[0]->package_id);
  }
  return hasher.GetDigest();
}

std::optional<std::string> FormatInstanceVerdictCache(
    const Digest& secret, const InstanceVerdictCache& cache) {
  if (cache.entries.size() > kInstanceVerdictEntryLimit) {
    return std::nullopt;
  }
  std::string body;
  body.reserve(1024 + cache.entries.size() * 640);
  body += "slot " + ToHex(cache.slot_key) + '\n';
  body += "entries " + std::to_string(cache.entries.size()) + '\n';
  for (const auto& entry : cache.entries) {
    if (entry.dep_keys.size() > kInstanceVerdictDepLimit ||
        entry.instance_id.size() > kSummaryEffectStrLimit) {
      return std::nullopt;
    }
    body += "e ";
    AppendLengthPrefixed(body, entry.instance_id);
    body += ' ';
    body += entry.passed ? '1' : '0';
    body += ' ';
    body += entry.is_async ? '1' : '0';
    body += ' ' + ToHex(entry.verdict_key);
    body += ' ' + ToHex(entry.template_digest);
    body += ' ' + ToHex(entry.substitution_digest);
    body += ' ' + ToHex(entry.layout_digest);
    body += ' ' + ToHex(entry.impl_digest);
    body += ' ' + ToHex(entry.const_digest);
    body += ' ' + ToHex(entry.receiver_result_digest);
    body += ' ' + std::to_string(entry.dep_keys.size()) + '\n';
    for (const auto& dep : entry.dep_keys) {
      body += "d " + ToHex(dep) + '\n';
    }
  }
  if (kInstanceVerdictHeader.size() + 69 + body.size() >
      kInstanceVerdictMaxBytes) {
    return std::nullopt;
  }
  Hasher mac_hasher(secret);
  mac_hasher.Update(kInstanceVerdictMacDomain).Update(body);
  return std::string(kInstanceVerdictHeader) + "mac " +
         ToHex(mac_hasher.GetDigest()) + '\n' + body;
}

std::optional<InstanceVerdictCache> ParseInstanceVerdictCache(
    const Digest& secret, std::string_view bytes, size_t max_bytes) {
  if (bytes.size() > max_bytes || bytes.size() > kInstanceVerdictMaxBytes ||
      !bytes.starts_with(kInstanceVerdictHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kInstanceVerdictHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + 64 + 1 || !bytes.starts_with(kMacTag) ||
      bytes[kMacTag.size() + 64] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(kMacTag.size(), 64));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + 64 + 1);
  Hasher mac_hasher(secret);
  mac_hasher.Update(kInstanceVerdictMacDomain).Update(bytes);
  const Digest computed = mac_hasher.GetDigest();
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
    return tok ? ParseHex(*tok) : std::nullopt;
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
  const auto slot = ParseHex(line);
  if (!slot) {
    return std::nullopt;
  }
  cache.slot_key = *slot;

  if (!next_line(line) || !line.starts_with("entries ")) {
    return std::nullopt;
  }
  line.remove_prefix(8);
  const auto count = parse_u64(line, kInstanceVerdictEntryLimit);
  if (!count) {
    return std::nullopt;
  }
  cache.entries.reserve(*count);

  for (size_t i = 0; i < *count; ++i) {
    if (!next_line(line) || !line.starts_with("e ")) {
      return std::nullopt;
    }
    line.remove_prefix(2);
    const auto id_sv = TakeLengthPrefixed(line, kSummaryEffectStrLimit);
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
    const auto dep_count = parse_u64(*dep_tok, kInstanceVerdictDepLimit);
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
      const auto dep_d = ParseHex(line);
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

std::optional<InstanceVerdictCache> ReadInstanceVerdictCache(
    const Digest& secret, const fs::path& file, size_t max_bytes) {
  max_bytes = std::min(max_bytes, kInstanceVerdictMaxBytes);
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
    return ParseInstanceVerdictCache(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool WriteInstanceVerdictCache(const Digest& secret, const fs::path& dir,
                               const InstanceVerdictCache& cache) {
  try {
    const auto formatted = FormatInstanceVerdictCache(secret, cache);
    if (!formatted) {
      return false;
    }
    return AtomicWriteFile(dir, ToHex(cache.slot_key) + ".iver",
                           "instance verdict", *formatted);
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace crux
