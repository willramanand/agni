#include "driver/BuildMetadata.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Hash.hpp"
#include "config.hpp"
#include "daemon/WarmProgram.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/WarmRecheck.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/SourceFile.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"
#include "VerifyIncremental.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

auto BuildMetadata::FingerprintSources(const WarmRecheck& warm) const -> std::vector<std::string>
{
    // P2 b1: the source fingerprints on the pool (-j); each interface fingerprint
    // taken from
    // the interface-surface memo when the cache keys computed it (else computed
    // on the pool).
    const size_t k_UnitCount = m_Program.m_Units.size();
    std::vector<std::string> sourceFingerprints(k_UnitCount);
    if (warm.m_Reused && warm.m_Cached && warm.m_Cached->m_SourceFingerprints.size() == k_UnitCount)
    {
        sourceFingerprints = warm.m_Cached->m_SourceFingerprints;
        for (const size_t k_U : warm.m_DirtyUnits)
        {
            if (k_U < k_UnitCount)
            {
                sourceFingerprints[k_U] = Fingerprint(m_Program.m_Units[k_U]->m_Source->m_Text);
            }
        }
    }
    else
    {
        RunPool(m_FileRequest.m_Jobs ? std::min(m_FileRequest.m_Jobs, k_UnitCount) : DefaultWorkers(k_UnitCount),
                k_UnitCount,
                [&](size_t i)
                {
                    sourceFingerprints[i] = Fingerprint(m_Program.m_Units[i]->m_Source->m_Text);
                    return true;
                });
    }

    return sourceFingerprints;
}
void BuildMetadata::AppendUnits(std::string& metadata, const std::vector<std::string>& sourceFingerprints) const
{
    const size_t k_UnitCount = m_Program.m_Units.size();
    const auto* surfaces = m_Program.m_InterfaceSurfaces.get();
    // Phase 5B: compute any missing interface fingerprints in parallel (now
    // stream-free).
    std::vector<std::pair<std::string, size_t>> missingIfaces(k_UnitCount);
    std::vector<size_t> needIface;
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        if (!surfaces || i >= surfaces->m_InterfaceFingerprints.size() ||
            surfaces->m_InterfaceFingerprints[i].first.empty())
        {
            needIface.push_back(i);
        }
    }
    if (needIface.size() >= 4)
    {
        const size_t k_W =
            m_FileRequest.m_Jobs ? std::min(m_FileRequest.m_Jobs, needIface.size()) : DefaultWorkers(needIface.size());
        RunPool(k_W, needIface.size(),
                [&](size_t idx)
                {
                    const size_t k_U = needIface[idx];
                    const std::string k_Text = InterfaceText(m_Program.m_Units[k_U]->m_Module);
                    missingIfaces[k_U] = {Fingerprint(k_Text), k_Text.size()};
                    return true;
                });
    }
    else
    {
        for (const size_t k_U : needIface)
        {
            const std::string k_Text = InterfaceText(m_Program.m_Units[k_U]->m_Module);
            missingIfaces[k_U] = {Fingerprint(k_Text), k_Text.size()};
        }
    }
    for (size_t i = 0; i < k_UnitCount; ++i)
    {
        const auto& unit = *m_Program.m_Units[i];
        m_Timings.m_Counters.m_BytesHashed += unit.m_Source->m_Text.size();
        std::string_view surfaceFingerprint;
        if (surfaces && i < surfaces->m_InterfaceFingerprints.size() &&
            !surfaces->m_InterfaceFingerprints[i].first.empty())
        {
            surfaceFingerprint = surfaces->m_InterfaceFingerprints[i].first;
            m_Timings.m_Counters.m_BytesHashed += surfaces->m_InterfaceFingerprints[i].second;
        }
        else
        {
            surfaceFingerprint = missingIfaces[i].first;
            m_Timings.m_Counters.m_BytesHashed += missingIfaces[i].second;
        }
        if (i)
        {
            metadata.push_back(',');
        }
        metadata += "{\"name\":";
        metadata += Agni::Support::JsonString(unit.m_Module.m_Name);
        metadata += ",\"file\":";
        metadata += Agni::Support::JsonString(unit.m_Source->m_Path);
        metadata += ",\"source_fingerprint\":";
        metadata += Agni::Support::JsonString(sourceFingerprints[i]);
        metadata += ",\"public_interface_fingerprint\":";
        metadata += Agni::Support::JsonString(surfaceFingerprint);
        metadata += ",\"inactive_spans\":[";
        for (size_t j = 0; j < unit.m_InactiveSpans.size(); ++j)
        {
            if (j)
            {
                metadata.push_back(',');
            }
            metadata += "{\"start_byte\":";
            metadata += std::to_string(unit.m_InactiveSpans[j].m_Start);
            metadata += ",\"end_byte\":";
            metadata += std::to_string(unit.m_InactiveSpans[j].m_End);
            metadata.push_back('}');
        }
        metadata += "]}";
    }
}
void BuildMetadata::AppendObjects(std::string& metadata, std::optional<std::string>& buildRecord) const
{
    const size_t k_CguCount = m_Cgus.m_Cgus.size();
    // 0.2 (P1c 14b): per CGU, in CGU order: name (module, `#<bucket>` when split,
    // D36;
    // `<program>` for the whole-program CGU), store key, object digest, whether
    // reused.
    metadata += "],\"cgus\":[";
    for (size_t i = 0; i < k_CguCount; ++i)
    {
        const auto& cgu = m_Cgus.m_Cgus[i];
        std::string name = cgu.m_WholeProgram   ? std::string("<program>")
                           : cgu.m_StdInstances ? std::string("<std-instances>") // Phase 7B
                           : cgu.m_Instances    ? std::string("<instances>")     // P2 b7 shard
                                                : m_Program.m_Units[cgu.m_Unit]->m_Module.m_Name;
        if (cgu.m_Buckets > 1)
        {
            name += '#' + std::to_string(cgu.m_Bucket);
        }
        const std::string k_KeyHex = ToHex(m_Artifacts.m_Keys[i]);
        const std::string k_DigestHex = ToHex(m_Artifacts.m_Digests[i]);
        if (i)
        {
            metadata.push_back(',');
        }
        metadata += "{\"name\":";
        metadata += Agni::Support::JsonString(name);
        metadata += ",\"key\":\"";
        metadata += k_KeyHex;
        metadata += "\",\"digest\":\"";
        metadata += k_DigestHex;
        metadata += "\",\"reused\":";
        metadata += m_Artifacts.m_Reused[i] ? "true" : "false";
        metadata.push_back('}');
        if (buildRecord)
        {
            // Where the linked object is kept: the store (a built one that could not
            // be stored stays in staging, removed below; the verifier then copies
            // nothing).
            *buildRecord +=
                BuildRecordCgu(i, name, k_KeyHex, k_DigestHex, m_Artifacts.m_Reused[i],
                               m_Artifacts.m_Reused[i] ? m_Artifacts.m_Objects[i]
                                                       : m_CacheState.k_Store.ObjectPath(m_Artifacts.m_Keys[i]));
        }
    }
}
auto BuildMetadata::Write(const Source& source, const FilePlan& filePlan, const WarmRecheck& warm,
                          const Fs::path& cache) const -> std::expected<std::vector<std::string>, std::string>
{
    const size_t k_CguCount = m_Cgus.m_Cgus.size();
    // P2 b8: the build record --verify-incremental compares
    // (verify_incremental.hpp).
    const auto k_BuildRecordEnv = TryEnvironmentValue("AGNI_INTERNAL_BUILD_RECORD");
    const std::optional<std::string> k_BuildRecordFile =
        k_BuildRecordEnv ? *k_BuildRecordEnv : std::optional<std::string>{};
    std::optional<std::string> buildRecord;
    if (k_BuildRecordFile && !k_BuildRecordFile->empty())
    {
        std::error_code recEc;
        const auto k_Abs = Fs::absolute(m_FileRequest.m_Output, recEc);
        buildRecord = BuildRecordHeader(recEc ? m_FileRequest.m_Output : k_Abs, false);
    }
    // Content hashes (sources, interfaces) count toward the bytes_hashed counter.
    const auto k_ContentFingerprint = [&](const std::string& text)
    {
        m_Timings.m_Counters.m_BytesHashed += text.size();
        return Fingerprint(text);
    };
    std::string metadata;
    metadata.reserve(4096 + m_Program.m_Units.size() * 256 + k_CguCount * 256);
    metadata += "{\"schema_version\":\"0.2\",\"source_fingerprint\":";
    metadata += Agni::Support::JsonString(k_ContentFingerprint(source.m_Text));
    metadata += ",\"public_interface_fingerprint\":";
    metadata += Agni::Support::JsonString(k_ContentFingerprint(InterfaceText(m_Program.m_Units[0]->m_Module)));
    metadata += ",\"target\":";
    metadata += Agni::Support::JsonString(filePlan.m_Triple);
    metadata += ",\"target_model\":";
    metadata += TargetDescriptionJson(*filePlan.m_Selected);
    metadata += ",\"optimization\":";
    metadata += Agni::Support::JsonString(filePlan.m_Option);
    metadata += ",\"llvm_version\":\"" CRUX_LLVM_VERSION "\",\"output\":";
    metadata += Agni::Support::JsonString(m_FileRequest.m_Output.string());
    metadata += ",\"modules\":[";
    auto sourceFingerprints = FingerprintSources(warm);
    AppendUnits(metadata, sourceFingerprints);
    AppendObjects(metadata, buildRecord);
    metadata += "]}\n";
    if (auto wr = TryReplaceFileContents(cache / "metadata.json", metadata); !wr)
    {
        return std::unexpected(wr.error());
    }
    if (buildRecord && k_BuildRecordFile)
    {
        if (auto wr = TryWriteWholeFile(*k_BuildRecordFile, *buildRecord); !wr)
        {
            return std::unexpected(wr.error());
        }
    }

    return sourceFingerprints;
}
} // namespace Agni
