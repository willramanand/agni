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
#include "base/LengthPrefix.hpp"
#include "cache/Files.hpp"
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

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
constexpr std::string_view k_InstanceVerdictPredsHeader = "agni-instance-verdict-preds 1\n";
constexpr std::string_view k_InstanceVerdictPredsMacDomain = "agni-instance-verdict-preds-mac-1\n";
constexpr size_t k_InstanceVerdictPredsKeyLimit = size_t{1} << 16U;
constexpr size_t k_InstanceVerdictPredsUnitLimit = size_t{1} << 20U;

void RemoveCacheFile(const Fs::path& dir, const std::string& filename)
{
    std::error_code ec;
    const Fs::path k_File = dir / filename;
    const auto k_Status = Fs::symlink_status(k_File, ec);
    if (ec || !Fs::is_regular_file(k_Status))
    {
        return;
    }
    Fs::remove(k_File, ec);
}

auto WriteUnitPredictions(const Digest& secret, const Fs::path& dir, const std::string& filename, const Digest& slotKey,
                          const Program& program) -> bool
{
    if (!program.m_BodySummaries || program.m_BodySummaries->m_Predict.size() != program.m_Units.size() ||
        program.m_Units.size() > k_InstanceVerdictPredsUnitLimit)
    {
        return false;
    }
    std::vector<std::pair<std::string, Digest>> entries;
    entries.reserve(program.m_Units.size());
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        if (!program.m_Units[u])
        {
            continue;
        }
        const Digest& pred = program.m_BodySummaries->m_Predict[u];
        if (pred == Digest{})
        {
            continue;
        }
        std::string key = VerdictUnitKey(*program.m_Units[u]);
        if (key.empty() || key.size() > k_InstanceVerdictPredsKeyLimit)
        {
            return false;
        }
        entries.emplace_back(std::move(key), pred);
    }
    std::ranges::sort(entries,
                      [](const auto& a, const auto& b)
                      {
                          return a.first < b.first;
                      });
    for (size_t i = 1; i < entries.size(); ++i)
    {
        if (entries[i - 1].first == entries[i].first)
        {
            return false;
        }
    }
    std::string body;
    body.reserve(128 + entries.size() * 160);
    body += "slot " + ToHex(slotKey) + '\n';
    body += "units " + std::to_string(entries.size()) + '\n';
    for (const auto& [k_Key, k_Pred] : entries)
    {
        body += "u ";
        AppendLengthPrefixed(body, k_Key);
        body += ' ' + ToHex(k_Pred) + '\n';
    }
    if (k_InstanceVerdictPredsHeader.size() + 69 + body.size() > k_InstanceVerdictMaxBytes)
    {
        return false;
    }
    Hasher macHasher(secret);
    macHasher.Update(k_InstanceVerdictPredsMacDomain).Update(body);
    const std::string k_Content =
        std::string(k_InstanceVerdictPredsHeader) + "mac " + ToHex(macHasher.GetDigest()) + '\n' + body;
    return CacheInternal::AtomicWriteFile(dir, filename, "instance verdict predictions", k_Content);
}

auto LoadInstanceVerdicts(const Program& program, const Instantiator& inst, const Partition& result)
    -> std::expected<InstanceVerdicts, std::string>
{
    const size_t k_N = result.m_Instances.size();
    if (k_N == 0 || program.m_Units.empty() || !InstanceVerdictCacheEnabled() || RecheckMode() == "fault" ||
        (program.m_BodySummaries && !program.m_BodySummaries->m_Read))
    {
        InstanceVerdicts bypass(k_N);
        bypass.m_Stats.m_NewCount = k_N;
        return bypass;
    }

    Digest secret;
    if (program.m_BodySummaries)
    {
        secret = program.m_BodySummaries->m_Secret;
    }
    else
    {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded)
        {
            return std::unexpected(loaded.error());
        }
        secret = *loaded;
    }
    const bool k_WholeProgram = result.m_Cgus.size() == 1 && result.m_Cgus[0].m_WholeProgram;
    const Digest k_SlotKey = ComputeInstanceVerdictSlotKey(secret, program, k_WholeProgram, result.m_CrossUnitInline,
                                                           !RecheckMode().empty());
    bool tamperFallback = false;

    const auto k_Dir = InstanceVerdictCacheDirectory();
    std::optional<InstanceVerdictCache> prevCache;
    if (k_Dir)
    {
        const Fs::path k_File = *k_Dir / (ToHex(k_SlotKey) + ".iver");
        std::error_code ec;
        const bool k_Existed = Fs::exists(k_File, ec) && !ec;
        prevCache = ReadInstanceVerdictCache(secret, k_File, InstanceVerdictSizeBound(k_N + 1024));
        if (!prevCache || !DigestEqual(prevCache->m_SlotKey, k_SlotKey))
        {
            if (k_Existed)
            {
                tamperFallback = true;
                if (const auto k_TraceEnv = TryEnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS");
                    k_TraceEnv && *k_TraceEnv == "1")
                {
                    std::cerr << "[instance-verdict] invalid_or_tampered " << k_File.string() << "\n";
                }
            }
            prevCache.reset();
        }
    }

    auto decision =
        EvaluateInstanceVerdicts(program, inst, result, secret, k_SlotKey, prevCache ? &*prevCache : nullptr);
    decision.m_Stats.m_TamperFallback = tamperFallback;
    return decision;
}

void WriteVerdictJsonReport(const Fs::path& path, const InstanceVerdictStats& stats, const InstanceVerdictCache* cache,
                            const std::vector<std::string>& labels)
{
    const auto k_JsonEsc = [](std::string_view s)
    {
        std::string out;
        out.reserve(s.size() + 8);
        for (const char k_RawCh : s)
        {
            const auto k_Ch = static_cast<unsigned char>(k_RawCh);
            if (k_Ch == '"')
            {
                out += "\\\"";
            }
            else if (k_Ch == '\\')
            {
                out += "\\\\";
            }
            else if (k_Ch == '\n')
            {
                out += "\\n";
            }
            else if (k_Ch < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", k_Ch);
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(k_Ch));
            }
        }
        return out;
    };
    std::string body = "{\n";
    body += "  \"total_instances\": " + std::to_string(stats.m_TotalInstances) + ",\n";
    body += "  \"new\": " + std::to_string(stats.m_NewCount) + ",\n";
    body += "  \"reused\": " + std::to_string(stats.m_ReusedCount) + ",\n";
    body += "  \"invalidated\": " + std::to_string(stats.m_InvalidatedCount) + ",\n";
    body += "  \"cache_loaded\": " + std::string(stats.m_CacheLoaded ? "true" : "false") + ",\n";
    body += "  \"tamper_fallback\": " + std::string(stats.m_TamperFallback ? "true" : "false") + ",\n";
    body += "  \"written\": " + std::string(stats.m_Written ? "true" : "false") + ",\n";
    body += "  \"invalidated_by_reason\": {";
    body += "\"template\": " + std::to_string(stats.m_InvTemplate) + ", ";
    body += "\"substitution\": " + std::to_string(stats.m_InvSubstitution) + ", ";
    body += "\"layout\": " + std::to_string(stats.m_InvLayout) + ", ";
    body += "\"impl\": " + std::to_string(stats.m_InvImpl) + ", ";
    body += "\"const\": " + std::to_string(stats.m_InvConst) + ", ";
    body += "\"receiver_result\": " + std::to_string(stats.m_InvReceiverResult) + ", ";
    body += "\"dependency\": " + std::to_string(stats.m_InvDependency) + "},\n";
    body += "  \"instances\": {\n";
    if (cache)
    {
        for (size_t i = 0; i < cache->m_Entries.size() && i < labels.size(); ++i)
        {
            body += "    \"" + k_JsonEsc(cache->m_Entries[i].m_InstanceId) + "\": \"" + k_JsonEsc(labels[i]) + "\"";
            if (i + 1 < cache->m_Entries.size() && i + 1 < labels.size())
            {
                body.push_back(',');
            }
            body.push_back('\n');
        }
    }
    body += "  }\n}\n";
    std::error_code ec;
    if (!path.parent_path().empty())
    {
        Fs::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                            static_cast<unsigned>(std::ios::trunc)));
    if (out)
    {
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
    }
}
} // namespace

void CheckInstanceVerdicts(Program& program, const Instantiator& inst, Partition& result, uint64_t* borrowWork)
{
    auto loadedDecision = LoadInstanceVerdicts(program, inst, result);
    if (!loadedDecision)
    {
        if (!program.m_Units.empty() && program.m_Units[0]->m_Source)
        {
            Source& src = *program.m_Units[0]->m_Source;
            RecordFailure(src, Diagnostic{"E9000", loadedDecision.error(), {0, 0}, src.Locate({0, 0})});
        }
        return;
    }
    auto& decision = *loadedDecision;
    auto& stats = decision.m_Stats;
    const auto& nextCache = decision.m_Next;
    RecheckInstances(program, result, decision.m_NeedRecheck, borrowWork, inst.WorkCounters());

    const bool k_HasErrors = std::any_of(program.m_Units.begin(), program.m_Units.end(),
                                         [](const auto& u)
                                         {
                                             return u && u->m_Source && !u->m_Source->m_Diagnostics.empty();
                                         });
    if (result.m_Instances.empty())
    {
        if (!program.m_Units.empty() && InstanceVerdictCacheEnabled() && RecheckMode() != "fault" &&
            !(program.m_BodySummaries && !program.m_BodySummaries->m_Read))
        {
            if (const auto k_Dir = InstanceVerdictCacheDirectory())
            {
                Digest secret;
                bool hasSecret = false;
                if (program.m_BodySummaries)
                {
                    secret = program.m_BodySummaries->m_Secret;
                    hasSecret = true;
                }
                else if (auto loaded = LoadOrCreateCacheSecret())
                {
                    secret = *loaded;
                    hasSecret = true;
                }
                if (hasSecret)
                {
                    const bool k_WholeProgram = result.m_Cgus.size() == 1 && result.m_Cgus[0].m_WholeProgram;
                    const Digest k_SlotKey = ComputeInstanceVerdictSlotKey(
                        secret, program, k_WholeProgram, result.m_CrossUnitInline, !RecheckMode().empty());
                    const std::string k_Base = ToHex(k_SlotKey);
                    RemoveCacheFile(*k_Dir, k_Base + ".iver");
                    RemoveCacheFile(*k_Dir, k_Base + ".iver.preds");
                }
            }
        }
    }
    if (!k_HasErrors && nextCache)
    {
        if (const auto k_Dir = InstanceVerdictCacheDirectory())
        {
            Digest secret;
            if (program.m_BodySummaries)
            {
                secret = program.m_BodySummaries->m_Secret;
            }
            else
            {
                auto loaded = LoadOrCreateCacheSecret();
                if (!loaded)
                {
                    if (!program.m_Units.empty() && program.m_Units[0]->m_Source)
                    {
                        Source& src = *program.m_Units[0]->m_Source;
                        RecordFailure(src, Diagnostic{"E9000", loaded.error(), {0, 0}, src.Locate({0, 0})});
                    }
                    return;
                }
                secret = *loaded;
            }
            const std::string k_PredsName = ToHex(nextCache->m_SlotKey) + ".iver.preds";
            RemoveCacheFile(*k_Dir, k_PredsName);
            if (WriteInstanceVerdictCache(secret, *k_Dir, *nextCache))
            {
                stats.m_Written = true;
                if (!WriteUnitPredictions(secret, *k_Dir, k_PredsName, nextCache->m_SlotKey, program))
                {
                    RemoveCacheFile(*k_Dir, k_PredsName);
                }
            }
        }
    }
    if (const auto k_TraceEnv = TryEnvironmentValue("AGNI_INTERNAL_TRACE_INSTANCE_VERDICTS");
        k_TraceEnv && *k_TraceEnv == "1")
    {
        std::cerr << "[instance-verdict] total=" << stats.m_TotalInstances << " new=" << stats.m_NewCount
                  << " reused=" << stats.m_ReusedCount << " invalidated=" << stats.m_InvalidatedCount
                  << " reasons(tpl=" << stats.m_InvTemplate << ",sub=" << stats.m_InvSubstitution
                  << ",lay=" << stats.m_InvLayout << ",impl=" << stats.m_InvImpl << ",const=" << stats.m_InvConst
                  << ",recv=" << stats.m_InvReceiverResult << ",dep=" << stats.m_InvDependency << ")"
                  << " tamper=" << (stats.m_TamperFallback ? 1 : 0) << " written=" << (stats.m_Written ? 1 : 0) << "\n";
    }
    if (const auto k_ReportEnv = TryEnvironmentValue("AGNI_INTERNAL_INSTANCE_VERDICT_REPORT");
        k_ReportEnv && *k_ReportEnv && !(*k_ReportEnv)->empty())
    {
        WriteVerdictJsonReport(Fs::path(**k_ReportEnv), stats, nextCache ? &*nextCache : nullptr, decision.m_Labels);
    }
    result.m_InstanceVerdictHits = stats.m_ReusedCount;
    result.m_InstanceVerdictMisses = stats.m_NewCount + stats.m_InvalidatedCount;
    uint64_t checkedCount = 0;
    for (const auto k_Need : decision.m_NeedRecheck)
    {
        if (k_Need != 0)
        {
            ++checkedCount;
        }
    }
    result.m_SpecStats.m_ConcreteBorrowChecks += checkedCount;
    result.m_SpecStats.m_VerdictCacheReuses += stats.m_ReusedCount;
}

} // namespace Agni
