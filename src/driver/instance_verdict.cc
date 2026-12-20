#include "driver/instance_verdict.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/instance_verdict.h"
#include "cache/key_file.h"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/InstanceRecheck.hpp"
#include "partition/InstanceVerdict.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace fs = std::filesystem;

namespace {
std::expected<InstanceVerdicts, std::string> LoadInstanceVerdicts(
    const Program& program, const Instantiator& inst, const Partition& result) {
  const size_t n = result.instances.size();
  if (n == 0 || program.m_Units.empty() || !InstanceVerdictCacheEnabled() ||
      RecheckMode() == "fault" ||
      (program.m_BodySummaries && !program.m_BodySummaries->m_Read)) {
    InstanceVerdicts bypass(n);
    bypass.stats.new_count = n;
    return bypass;
  }

  Digest secret;
  if (program.m_BodySummaries) {
    secret = program.m_BodySummaries->m_Secret;
  } else {
    auto loaded = LoadOrCreateCacheSecret();
    if (!loaded) {
      return std::unexpected(loaded.error());
    }
    secret = *loaded;
  }
  const bool whole_program =
      result.cgus.size() == 1 && result.cgus[0].whole_program;
  const Digest slot_key = ComputeInstanceVerdictSlotKey(
      secret, program, whole_program, result.cross_unit_inline,
      !RecheckMode().empty());
  bool tamper_fallback = false;

  const auto dir = InstanceVerdictCacheDirectory();
  std::optional<InstanceVerdictCache> prev_cache;
  if (dir) {
    const fs::path file = *dir / (ToHex(slot_key) + ".iver");
    std::error_code ec;
    const bool existed = fs::exists(file, ec) && !ec;
    prev_cache = ReadInstanceVerdictCache(secret, file,
                                          InstanceVerdictSizeBound(n + 1024));
    if (!prev_cache || !DigestEqual(prev_cache->slot_key, slot_key)) {
      if (existed) {
        tamper_fallback = true;
        if (const auto trace_env =
                TryEnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS");
            trace_env && *trace_env == "1") {
          std::cerr << "[instance-verdict] invalid_or_tampered "
                    << file.string() << "\n";
        }
      }
      prev_cache.reset();
    }
  }

  auto decision =
      EvaluateInstanceVerdicts(program, inst, result, secret, slot_key,
                               prev_cache ? &*prev_cache : nullptr);
  decision.stats.tamper_fallback = tamper_fallback;
  return decision;
}

void WriteVerdictJsonReport(const fs::path& path,
                            const InstanceVerdictStats& stats,
                            const InstanceVerdictCache* cache,
                            const std::vector<std::string>& labels) {
  auto json_esc = [](std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const char raw_ch : s) {
      const unsigned char ch = static_cast<unsigned char>(raw_ch);
      if (ch == '"') {
        out += "\\\"";
      } else if (ch == '\\') {
        out += "\\\\";
      } else if (ch == '\n') {
        out += "\\n";
      } else if (ch < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
        out += buf;
      } else {
        out.push_back(static_cast<char>(ch));
      }
    }
    return out;
  };
  std::string body = "{\n";
  body +=
      "  \"total_instances\": " + std::to_string(stats.total_instances) + ",\n";
  body += "  \"new\": " + std::to_string(stats.new_count) + ",\n";
  body += "  \"reused\": " + std::to_string(stats.reused_count) + ",\n";
  body +=
      "  \"invalidated\": " + std::to_string(stats.invalidated_count) + ",\n";
  body += "  \"cache_loaded\": " +
          std::string(stats.cache_loaded ? "true" : "false") + ",\n";
  body += "  \"tamper_fallback\": " +
          std::string(stats.tamper_fallback ? "true" : "false") + ",\n";
  body +=
      "  \"written\": " + std::string(stats.written ? "true" : "false") + ",\n";
  body += "  \"invalidated_by_reason\": {";
  body += "\"template\": " + std::to_string(stats.inv_template) + ", ";
  body += "\"substitution\": " + std::to_string(stats.inv_substitution) + ", ";
  body += "\"layout\": " + std::to_string(stats.inv_layout) + ", ";
  body += "\"impl\": " + std::to_string(stats.inv_impl) + ", ";
  body += "\"const\": " + std::to_string(stats.inv_const) + ", ";
  body += "\"receiver_result\": " + std::to_string(stats.inv_receiver_result) +
          ", ";
  body += "\"dependency\": " + std::to_string(stats.inv_dependency) + "},\n";
  body += "  \"instances\": {\n";
  if (cache) {
    for (size_t i = 0; i < cache->entries.size() && i < labels.size(); ++i) {
      body += "    \"" + json_esc(cache->entries[i].instance_id) + "\": \"" +
              json_esc(labels[i]) + "\"";
      if (i + 1 < cache->entries.size() && i + 1 < labels.size()) {
        body.push_back(',');
      }
      body.push_back('\n');
    }
  }
  body += "  }\n}\n";
  std::error_code ec;
  if (!path.parent_path().empty()) {
    fs::create_directories(path.parent_path(), ec);
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (out) {
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
  }
}
}  // namespace

void CheckInstanceVerdicts(Program& program, const Instantiator& inst,
                           Partition& result, uint64_t* borrow_work) {
  auto loaded_decision = LoadInstanceVerdicts(program, inst, result);
  if (!loaded_decision) {
    if (!program.m_Units.empty() && program.m_Units[0]->m_Source) {
      Source& src = *program.m_Units[0]->m_Source;
      RecordFailure(src, Diagnostic{"E9000", loaded_decision.error(), {0, 0},
                                    src.Locate({0, 0})});
    }
    return;
  }
  auto& decision = *loaded_decision;
  auto& stats = decision.stats;
  const auto& next_cache = decision.next;
  RecheckInstances(program, result, decision.need_recheck, borrow_work,
                   inst.WorkCounters());

  const bool has_errors = std::any_of(
      program.m_Units.begin(), program.m_Units.end(), [](const auto& u) {
        return u && u->m_Source && !u->m_Source->m_Diagnostics.empty();
      });
  if (!has_errors && next_cache) {
    if (const auto dir = InstanceVerdictCacheDirectory()) {
      Digest secret;
      if (program.m_BodySummaries) {
        secret = program.m_BodySummaries->m_Secret;
      } else {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded) {
          if (!program.m_Units.empty() && program.m_Units[0]->m_Source) {
            Source& src = *program.m_Units[0]->m_Source;
            RecordFailure(src, Diagnostic{"E9000", loaded.error(), {0, 0},
                                          src.Locate({0, 0})});
          }
          return;
        }
        secret = *loaded;
      }
      if (WriteInstanceVerdictCache(secret, *dir, *next_cache)) {
        stats.written = true;
      }
    }
  }
  if (const auto trace_env =
          TryEnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS");
      trace_env && *trace_env == "1") {
    std::cerr << "[instance-verdict] total=" << stats.total_instances
              << " new=" << stats.new_count << " reused=" << stats.reused_count
              << " invalidated=" << stats.invalidated_count
              << " reasons(tpl=" << stats.inv_template
              << ",sub=" << stats.inv_substitution
              << ",lay=" << stats.inv_layout << ",impl=" << stats.inv_impl
              << ",const=" << stats.inv_const
              << ",recv=" << stats.inv_receiver_result
              << ",dep=" << stats.inv_dependency << ")"
              << " tamper=" << (stats.tamper_fallback ? 1 : 0)
              << " written=" << (stats.written ? 1 : 0) << "\n";
  }
  if (const auto report_env =
          TryEnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_REPORT");
      report_env && *report_env && !(*report_env)->empty()) {
    WriteVerdictJsonReport(fs::path(**report_env), stats,
                           next_cache ? &*next_cache : nullptr,
                           decision.labels);
  }
  result.instance_verdict_hits = stats.reused_count;
  result.instance_verdict_misses = stats.new_count + stats.invalidated_count;
}

}  // namespace Agni
