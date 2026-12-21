#include "driver/InstanceVerdict.hpp"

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
#include "cache/InstanceVerdict.hpp"
#include "cache/KeyFile.hpp"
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
  const size_t n = result.m_Instances.size();
  if (n == 0 || program.m_Units.empty() || !InstanceVerdictCacheEnabled() ||
      RecheckMode() == "fault" ||
      (program.m_BodySummaries && !program.m_BodySummaries->m_Read)) {
    InstanceVerdicts bypass(n);
    bypass.m_Stats.m_NewCount = n;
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
      result.m_Cgus.size() == 1 && result.m_Cgus[0].m_WholeProgram;
  const Digest slot_key = ComputeInstanceVerdictSlotKey(
      secret, program, whole_program, result.m_CrossUnitInline,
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
    if (!prev_cache || !DigestEqual(prev_cache->m_SlotKey, slot_key)) {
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
  decision.m_Stats.m_TamperFallback = tamper_fallback;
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
      "  \"total_instances\": " + std::to_string(stats.m_TotalInstances) + ",\n";
  body += "  \"new\": " + std::to_string(stats.m_NewCount) + ",\n";
  body += "  \"reused\": " + std::to_string(stats.m_ReusedCount) + ",\n";
  body +=
      "  \"invalidated\": " + std::to_string(stats.m_InvalidatedCount) + ",\n";
  body += "  \"cache_loaded\": " +
          std::string(stats.m_CacheLoaded ? "true" : "false") + ",\n";
  body += "  \"tamper_fallback\": " +
          std::string(stats.m_TamperFallback ? "true" : "false") + ",\n";
  body +=
      "  \"written\": " + std::string(stats.m_Written ? "true" : "false") + ",\n";
  body += "  \"invalidated_by_reason\": {";
  body += "\"template\": " + std::to_string(stats.m_InvTemplate) + ", ";
  body += "\"substitution\": " + std::to_string(stats.m_InvSubstitution) + ", ";
  body += "\"layout\": " + std::to_string(stats.m_InvLayout) + ", ";
  body += "\"impl\": " + std::to_string(stats.m_InvImpl) + ", ";
  body += "\"const\": " + std::to_string(stats.m_InvConst) + ", ";
  body += "\"receiver_result\": " + std::to_string(stats.m_InvReceiverResult) +
          ", ";
  body += "\"dependency\": " + std::to_string(stats.m_InvDependency) + "},\n";
  body += "  \"instances\": {\n";
  if (cache) {
    for (size_t i = 0; i < cache->m_Entries.size() && i < labels.size(); ++i) {
      body += "    \"" + json_esc(cache->m_Entries[i].m_InstanceId) + "\": \"" +
              json_esc(labels[i]) + "\"";
      if (i + 1 < cache->m_Entries.size() && i + 1 < labels.size()) {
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
  auto& stats = decision.m_Stats;
  const auto& next_cache = decision.m_Next;
  RecheckInstances(program, result, decision.m_NeedRecheck, borrow_work,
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
        stats.m_Written = true;
      }
    }
  }
  if (const auto trace_env =
          TryEnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS");
      trace_env && *trace_env == "1") {
    std::cerr << "[instance-verdict] total=" << stats.m_TotalInstances
              << " new=" << stats.m_NewCount << " reused=" << stats.m_ReusedCount
              << " invalidated=" << stats.m_InvalidatedCount
              << " reasons(tpl=" << stats.m_InvTemplate
              << ",sub=" << stats.m_InvSubstitution
              << ",lay=" << stats.m_InvLayout << ",impl=" << stats.m_InvImpl
              << ",const=" << stats.m_InvConst
              << ",recv=" << stats.m_InvReceiverResult
              << ",dep=" << stats.m_InvDependency << ")"
              << " tamper=" << (stats.m_TamperFallback ? 1 : 0)
              << " written=" << (stats.m_Written ? 1 : 0) << "\n";
  }
  if (const auto report_env =
          TryEnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_REPORT");
      report_env && *report_env && !(*report_env)->empty()) {
    WriteVerdictJsonReport(fs::path(**report_env), stats,
                           next_cache ? &*next_cache : nullptr,
                           decision.m_Labels);
  }
  result.m_InstanceVerdictHits = stats.m_ReusedCount;
  result.m_InstanceVerdictMisses = stats.m_NewCount + stats.m_InvalidatedCount;
}

}  // namespace Agni
