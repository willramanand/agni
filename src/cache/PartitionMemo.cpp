#include "cache/PartitionMemo.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Files.hpp"
#include "cache/PartitionEffects.hpp"
#include "cache/RecordFields.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Memo.hpp"
#include "partition/Reachability.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Target.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::AtomicWriteFile;
using CacheInternal::DigestFromRaw;
using CacheInternal::HashField;
using CacheInternal::ParseHex;
using CacheInternal::PartitionCompilerFingerprint;
using CacheInternal::UnitPlacementDigest;

// --- L4.2b Partition & Instance Placement Memoization ---

namespace
{
constexpr std::string_view k_PartitionMemoHeader = "agni-partition-memo 1\n";
constexpr std::string_view k_PartitionMemoMacDomain = "agni-partition-memo-mac-1\n";

auto PartitionMemoMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_PartitionMemoMacDomain).Update(body);
    return hasher.GetDigest();
}

auto ParseU64Decimal(std::string_view sv, uint64_t& out) -> bool
{
    if (sv.empty())
    {
        return false;
    }
    const auto [k_Ptr, k_Ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return k_Ec == std::errc{} && k_Ptr == sv.data() + sv.size();
}
} // namespace

auto PartitionMemoSizeBound(size_t units) -> size_t
{
    const uint64_t k_Floor = uint64_t{16} << 20U;
    const uint64_t k_Scaled = k_Floor + static_cast<uint64_t>(units) * 8192;
    return static_cast<size_t>(std::min<uint64_t>(k_Scaled, k_PartitionMemoMaxBytes));
}

auto PartitionMemoEnabled() -> bool
{
    if (const auto k_Val = TryEnvironmentValue("AGNI_INTERNAL_PARTITION_MEMO"); k_Val && *k_Val)
    {
        if (**k_Val == "off" || **k_Val == "0" || **k_Val == "false")
        {
            return false;
        }
    }
    return true;
}

auto PartitionMemoDirectory() -> std::optional<Fs::path>
{
    if (const auto k_Val = TryAgniEnv("PARTITION_CACHE"); k_Val && *k_Val && !(*k_Val)->empty())
    {
        return Fs::path(**k_Val).lexically_normal();
    }
    const auto k_SecretPath = TryCacheSecretPath();
    if (!k_SecretPath || k_SecretPath->empty() || k_SecretPath->parent_path().empty())
    {
        return std::nullopt;
    }
    return (k_SecretPath->parent_path() / "partition-memo").lexically_normal();
}

auto ComputePartitionSlotKey(const Digest& secret, const Program& program, int optLevel,
                             const ReachabilityOptions& reachOpts) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-partition-slot-1\n");
    HashField(hasher, PartitionCompilerFingerprint(program));
    HashField(hasher, std::to_string(optLevel));
    const auto k_O2Env = TryEnvironmentValue("AGNI_INTERNAL_O2_CGUS");
    HashField(hasher, k_O2Env && *k_O2Env == "whole" ? "whole" : "module");
    const auto k_InstEnv = TryEnvironmentValue("AGNI_INTERNAL_INSTANCES");
    HashField(hasher, k_InstEnv && *k_InstEnv == "copies" ? "copies" : "owned");
    HashField(hasher, reachOpts.m_Disabled ? "reach=0" : "reach=1");
    HashField(hasher, reachOpts.m_IsExec ? "exec=1" : "exec=0");
    HashField(hasher, reachOpts.m_Library ? "lib=1" : "lib=0");
    HashField(hasher, reachOpts.m_TestBuild ? "test=1" : "test=0");
    HashField(hasher, reachOpts.m_BenchBuild ? "bench=1" : "bench=0");
    HashField(hasher, reachOpts.m_WholeProgram ? "whole=1" : "whole=0");
    HashField(hasher, reachOpts.m_FuzzTarget);
    if (!reachOpts.m_TestFilter.empty())
    {
        HashField(hasher, "test_filter=" + reachOpts.m_TestFilter);
    }
    if (reachOpts.m_ExplicitInlineCrossUnit)
    {
        HashField(hasher, "explicit_inline=1");
    }
    HashField(hasher, program.m_Target ? TargetDescriptionJson(*program.m_Target) : "");
    if (!program.m_Units.empty())
    {
        HashField(hasher, program.m_Units[0]->m_Source->m_Path);
        HashField(hasher, program.m_Units[0]->m_PackageId);
    }
    return hasher.GetDigest();
}

auto ComputePartitionMemoKey(const Digest& secret, const Program& program, int optLevel,
                             const ReachabilityOptions& reachOpts, const SummaryReachMap* summaryReach,
                             const PartitionMemo* candidate) -> std::optional<PartitionMemoKeyInfo>
{
    PartitionMemoKeyInfo info;
    info.m_SlotKey = ComputePartitionSlotKey(secret, program, optLevel, reachOpts);
    const size_t k_N = program.m_Units.size();
    info.m_UnitPlacements.resize(k_N);

    std::vector<size_t> missingUnits;
    missingUnits.reserve(k_N);
    const bool k_CanReusePlacements = candidate && candidate->m_UnitInputs.size() == k_N &&
                                      candidate->m_UnitPlacements.size() == k_N &&
                                      DigestEqual(candidate->m_SlotKey, info.m_SlotKey);
    for (size_t u = 0; u < k_N; ++u)
    {
        if (k_CanReusePlacements && program.m_BodySummaries && program.m_BodySummaries->Skips(u) &&
            program.m_BodySummaries->m_Used[u] &&
            DigestEqual(program.m_BodySummaries->m_Used[u]->m_Input, candidate->m_UnitInputs[u]))
        {
            info.m_UnitPlacements[u] = candidate->m_UnitPlacements[u];
        }
        else
        {
            missingUnits.push_back(u);
        }
    }
    if (!missingUnits.empty())
    {
        if (const auto k_Precomputed = PrecomputeInterfaceSurfaces(program, DefaultWorkers(missingUnits.size()));
            !k_Precomputed)
        {
            std::fprintf(stderr, "internal error: %s\n", k_Precomputed.error().c_str());
            std::fflush(stderr);
            std::abort();
        }
        RunPool(DefaultWorkers(missingUnits.size()), missingUnits.size(),
                [&](size_t idx)
                {
                    const size_t k_U = missingUnits[idx];
                    info.m_UnitPlacements[k_U] = UnitPlacementDigest(secret, program, k_U, summaryReach);
                    return true;
                });
    }

    if (!candidate)
    {
        info.m_UnitInputs.resize(k_N);
        if (k_N > 0)
        {
            const auto k_RawInputs = UnitInputDigests(program, DefaultWorkers(k_N));
            for (size_t u = 0; u < k_N; ++u)
            {
                info.m_UnitInputs[u] = DigestFromRaw(k_RawInputs[u]);
            }
        }
    }

    Hasher progHasher(secret);
    progHasher.Update("agni-partition-program-1\n");
    HashField(progHasher, info.m_SlotKey);
    HashField(progHasher, std::to_string(program.m_Order.size()));
    for (const size_t k_U : program.m_Order)
    {
        const auto& unit = *program.m_Units[k_U];
        HashField(progHasher, std::to_string(k_U));
        HashField(progHasher, unit.m_Module.m_Name);
        HashField(progHasher, unit.m_PackageId);
        HashField(progHasher, unit.m_Source->m_Path);
        HashField(progHasher, unit.m_ShippedStd ? "std=1" : "std=0");
        HashField(progHasher, info.m_UnitPlacements[k_U]);
    }
    info.m_ProgramDigest = progHasher.GetDigest();
    return info;
}

auto FormatPartitionMemo(const Digest& secret, const PartitionMemo& memo) -> std::optional<std::string>
{
    if (memo.m_UnitInputs.size() > k_PartitionMemoUnitLimit ||
        memo.m_UnitPlacements.size() != memo.m_UnitInputs.size() ||
        memo.m_Instances.size() > k_PartitionMemoInstanceLimit || memo.m_Cgus.size() > k_PartitionMemoCguLimit)
    {
        return std::nullopt;
    }
    std::string body;
    body.reserve(4096 + memo.m_UnitInputs.size() * 140 + memo.m_Instances.size() * 128 + memo.m_Cgus.size() * 96);
    body += "slot " + ToHex(memo.m_SlotKey) + '\n';
    body += "program " + ToHex(memo.m_ProgramDigest) + '\n';
    body += "flags " + std::string(memo.m_InstancesOwned ? "1 " : "0 ") + (memo.m_CrossUnitInline ? "1 " : "0 ") +
            (memo.m_ReachabilityPruned ? "1 " : "0 ") + std::to_string(memo.m_InstancesPlaced) + '\n';

    body += "units " + std::to_string(memo.m_UnitInputs.size()) + '\n';
    for (size_t u = 0; u < memo.m_UnitInputs.size(); ++u)
    {
        body += "u " + ToHex(memo.m_UnitInputs[u]) + ' ' + ToHex(memo.m_UnitPlacements[u]) + '\n';
    }

    auto putLenStr = [&](std::string_view sv)
    {
        AppendLengthPrefixed(body, sv);
    };
    body += "exports " + std::to_string(memo.m_ExportedFns.size()) + '\n';
    for (const auto& name : memo.m_ExportedFns)
    {
        body += "x ";
        putLenStr(name);
        body.push_back('\n');
    }

    const auto k_WriteRefs = [&](std::string_view sec, std::string_view tag, const std::vector<MemoFnRef>& refs)
    {
        body += std::string(sec) + ' ' + std::to_string(refs.size()) + '\n';
        for (const auto& ref : refs)
        {
            body += std::string(tag) + ' ' + std::to_string(ref.m_Unit) + ' ';
            putLenStr(ref.m_LinkName);
            body.push_back('\n');
        }
    };
    k_WriteRefs("extfns", "ef", memo.m_ReachedExternFunctions);
    k_WriteRefs("extglobs", "eg", memo.m_ReachedExternGlobals);
    k_WriteRefs("constfor", "cf", memo.m_ConstForFns);

    body += "instances " + std::to_string(memo.m_Instances.size()) + '\n';
    for (const auto& inst : memo.m_Instances)
    {
        body += "i " + std::to_string(inst.m_Unit) + (inst.m_IsAsyncPoll ? " 1 " : " 0 ");
        putLenStr(inst.m_TemplateLinkName);
        body.push_back(' ');
        putLenStr(inst.m_LinkName);
        body += ' ' + std::to_string(inst.m_EncodedArgs.size());
        for (const auto& a : inst.m_EncodedArgs)
        {
            body.push_back(' ');
            putLenStr(a);
        }
        body += ' ' + std::to_string(inst.m_LayoutTypes.size());
        for (const auto& lt : inst.m_LayoutTypes)
        {
            body.push_back(' ');
            putLenStr(lt);
        }
        body.push_back('\n');
    }

    body += "cgus " + std::to_string(memo.m_Cgus.size()) + '\n';
    for (const auto& cgu : memo.m_Cgus)
    {
        body += "c " + std::to_string(cgu.m_Unit) + ' ' + std::to_string(cgu.m_Bucket) + ' ' +
                std::to_string(cgu.m_Buckets) + (cgu.m_Entry ? " 1" : " 0") + (cgu.m_WholeProgram ? " 1" : " 0") +
                (cgu.m_Statics ? " 1" : " 0") + (cgu.m_Instances ? " 1" : " 0") + (cgu.m_StdInstances ? " 1 " : " 0 ") +
                std::to_string(cgu.m_NonGenericFns.size()) + ' ' + std::to_string(cgu.m_PlacedInstances.size()) + ' ' +
                std::to_string(cgu.m_Providers.size()) + ' ' + std::to_string(cgu.m_GenericProviders.size()) + ' ' +
                std::to_string(cgu.m_LayoutTypes.size()) + '\n';
        for (const auto& fn : cgu.m_NonGenericFns)
        {
            body += "fn " + std::to_string(fn.m_Unit) + ' ';
            putLenStr(fn.m_LinkName);
            body.push_back('\n');
        }
        for (const uint32_t k_Idx : cgu.m_PlacedInstances)
        {
            body += "ii " + std::to_string(k_Idx) + '\n';
        }
        for (const uint32_t k_P : cgu.m_Providers)
        {
            body += "pv " + std::to_string(k_P) + '\n';
        }
        for (const auto& gp : cgu.m_GenericProviders)
        {
            body += "gp " + std::to_string(gp.m_Unit) + ' ';
            putLenStr(gp.m_LinkName);
            body.push_back('\n');
        }
        for (const auto& lt : cgu.m_LayoutTypes)
        {
            body += "lt ";
            putLenStr(lt);
            body.push_back('\n');
        }
    }

    if (k_PartitionMemoHeader.size() + 69 + body.size() > k_PartitionMemoMaxBytes)
    {
        return std::nullopt;
    }
    return std::string(k_PartitionMemoHeader) + "mac " + ToHex(PartitionMemoMac(secret, body)) + '\n' + body;
}

auto ParsePartitionMemo(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<PartitionMemo>
{
    if (bytes.size() > maxBytes || !bytes.starts_with(k_PartitionMemoHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_PartitionMemoHeader.size());
    if (!bytes.starts_with("mac "))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(4);
    const size_t k_MacNl = bytes.find('\n');
    if (k_MacNl == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_RecordedMac = ParseHex(bytes.substr(0, k_MacNl));
    if (!k_RecordedMac)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacNl + 1);
    if (!DigestEqual(*k_RecordedMac, PartitionMemoMac(secret, bytes)))
    {
        return std::nullopt;
    }

    auto nextLine = [&]() -> std::optional<std::string_view>
    {
        const size_t k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return k_Line;
    };
    auto nextToken = [](std::string_view& line) -> std::optional<std::string_view>
    {
        while (!line.empty() && line.front() == ' ')
        {
            line.remove_prefix(1);
        }
        if (line.empty())
        {
            return std::nullopt;
        }
        const size_t k_Sp = line.find(' ');
        const std::string_view k_Tok = line.substr(0, k_Sp);
        line.remove_prefix(k_Sp == std::string_view::npos ? line.size() : k_Sp + 1);
        return k_Tok;
    };
    const auto k_ParseBoolTok = [](std::string_view tok, bool& out) -> bool
    {
        if (tok == "0")
        {
            out = false;
            return true;
        }
        if (tok == "1")
        {
            out = true;
            return true;
        }
        return false;
    };
    auto parseU32Tok = [](std::string_view tok, uint32_t& out) -> bool
    {
        uint64_t val = 0;
        if (!ParseU64Decimal(tok, val) || val > UINT32_MAX)
        {
            return false;
        }
        out = static_cast<uint32_t>(val);
        return true;
    };
    auto takeLenField = [](std::string_view& line, std::string& out) -> bool
    {
        while (!line.empty() && line.front() == ' ')
        {
            line.remove_prefix(1);
        }
        const auto k_Sv = TakeLengthPrefixed(line, k_SummaryEffectStrLimit);
        if (!k_Sv)
        {
            return false;
        }
        out.assign(*k_Sv);
        if (!line.empty() && line.front() == ' ')
        {
            line.remove_prefix(1);
        }
        return true;
    };

    PartitionMemo memo;
    auto lSlot = nextLine();
    auto lProg = nextLine();
    auto lFlags = nextLine();
    if (!lSlot || !lProg || !lFlags || !lSlot->starts_with("slot ") || !lProg->starts_with("program ") ||
        !lFlags->starts_with("flags "))
    {
        return std::nullopt;
    }
    const auto k_DSlot = ParseHex(lSlot->substr(5));
    const auto k_DProg = ParseHex(lProg->substr(8));
    if (!k_DSlot || !k_DProg)
    {
        return std::nullopt;
    }
    memo.m_SlotKey = *k_DSlot;
    memo.m_ProgramDigest = *k_DProg;

    std::string_view fl = lFlags->substr(6);
    auto t0 = nextToken(fl);
    auto t1 = nextToken(fl);
    auto t2 = nextToken(fl);
    auto t3 = nextToken(fl);
    if (!t0 || !t1 || !t2 || !t3 || nextToken(fl) || !k_ParseBoolTok(*t0, memo.m_InstancesOwned) ||
        !k_ParseBoolTok(*t1, memo.m_CrossUnitInline) || !k_ParseBoolTok(*t2, memo.m_ReachabilityPruned) ||
        !ParseU64Decimal(*t3, memo.m_InstancesPlaced))
    {
        return std::nullopt;
    }

    auto lUnits = nextLine();
    uint64_t unitCount = 0;
    if (!lUnits || !lUnits->starts_with("units ") || !ParseU64Decimal(lUnits->substr(6), unitCount) ||
        unitCount > k_PartitionMemoUnitLimit)
    {
        return std::nullopt;
    }
    memo.m_UnitInputs.reserve(static_cast<size_t>(unitCount));
    memo.m_UnitPlacements.reserve(static_cast<size_t>(unitCount));
    for (uint64_t u = 0; u < unitCount; ++u)
    {
        auto lu = nextLine();
        if (!lu || !lu->starts_with("u "))
        {
            return std::nullopt;
        }
        std::string_view sv = lu->substr(2);
        auto h0 = nextToken(sv);
        auto h1 = nextToken(sv);
        if (!h0 || !h1 || nextToken(sv))
        {
            return std::nullopt;
        }
        auto d0 = ParseHex(*h0);
        auto d1 = ParseHex(*h1);
        if (!d0 || !d1)
        {
            return std::nullopt;
        }
        memo.m_UnitInputs.push_back(*d0);
        memo.m_UnitPlacements.push_back(*d1);
    }

    auto lExp = nextLine();
    uint64_t expCount = 0;
    if (!lExp || !lExp->starts_with("exports ") || !ParseU64Decimal(lExp->substr(8), expCount) ||
        expCount > k_PartitionMemoFnLimit)
    {
        return std::nullopt;
    }
    memo.m_ExportedFns.reserve(static_cast<size_t>(expCount));
    for (uint64_t i = 0; i < expCount; ++i)
    {
        auto lx = nextLine();
        if (!lx || !lx->starts_with("x "))
        {
            return std::nullopt;
        }
        std::string_view sv = lx->substr(2);
        std::string name;
        if (!takeLenField(sv, name) || !sv.empty())
        {
            return std::nullopt;
        }
        memo.m_ExportedFns.push_back(std::move(name));
    }

    const auto k_ReadRefs = [&](std::string_view sec, std::string_view tag, std::vector<MemoFnRef>& out) -> bool
    {
        auto lh = nextLine();
        uint64_t cnt = 0;
        if (!lh || !lh->starts_with(sec) || lh->size() <= sec.size() || (*lh)[sec.size()] != ' ' ||
            !ParseU64Decimal(lh->substr(sec.size() + 1), cnt) || cnt > k_PartitionMemoFnLimit)
        {
            return false;
        }
        out.reserve(static_cast<size_t>(cnt));
        for (uint64_t i = 0; i < cnt; ++i)
        {
            auto lr = nextLine();
            if (!lr || !lr->starts_with(tag) || lr->size() <= tag.size() || (*lr)[tag.size()] != ' ')
            {
                return false;
            }
            std::string_view sv = lr->substr(tag.size() + 1);
            auto ut = nextToken(sv);
            MemoFnRef ref;
            if (!ut || !parseU32Tok(*ut, ref.m_Unit) || ref.m_Unit >= unitCount || !takeLenField(sv, ref.m_LinkName) ||
                ref.m_LinkName.empty() || !sv.empty())
            {
                return false;
            }
            out.push_back(std::move(ref));
        }
        return true;
    };
    if (!k_ReadRefs("extfns", "ef", memo.m_ReachedExternFunctions) ||
        !k_ReadRefs("extglobs", "eg", memo.m_ReachedExternGlobals) || !k_ReadRefs("constfor", "cf", memo.m_ConstForFns))
    {
        return std::nullopt;
    }

    auto lInsts = nextLine();
    uint64_t instCount = 0;
    if (!lInsts || !lInsts->starts_with("instances ") || !ParseU64Decimal(lInsts->substr(10), instCount) ||
        instCount > k_PartitionMemoInstanceLimit)
    {
        return std::nullopt;
    }
    memo.m_Instances.reserve(static_cast<size_t>(instCount));
    for (uint64_t i = 0; i < instCount; ++i)
    {
        auto li = nextLine();
        if (!li || !li->starts_with("i "))
        {
            return std::nullopt;
        }
        std::string_view sv = li->substr(2);
        MemoInstanceSpec spec;
        auto ut = nextToken(sv);
        auto pt = nextToken(sv);
        if (!ut || !pt || !parseU32Tok(*ut, spec.m_Unit) || spec.m_Unit >= unitCount ||
            !k_ParseBoolTok(*pt, spec.m_IsAsyncPoll) || !takeLenField(sv, spec.m_TemplateLinkName) ||
            spec.m_TemplateLinkName.empty() || !takeLenField(sv, spec.m_LinkName) || spec.m_LinkName.empty())
        {
            return std::nullopt;
        }
        auto acTok = nextToken(sv);
        uint64_t argc = 0;
        if (!acTok || !ParseU64Decimal(*acTok, argc) || argc > k_SummaryEffectArgLimit)
        {
            return std::nullopt;
        }
        spec.m_EncodedArgs.resize(static_cast<size_t>(argc));
        for (uint64_t k = 0; k < argc; ++k)
        {
            if (!takeLenField(sv, spec.m_EncodedArgs[static_cast<size_t>(k)]))
            {
                return std::nullopt;
            }
        }
        auto lcTok = nextToken(sv);
        uint64_t layoutc = 0;
        if (!lcTok || !ParseU64Decimal(*lcTok, layoutc) || layoutc > k_PartitionMemoFnLimit)
        {
            return std::nullopt;
        }
        spec.m_LayoutTypes.resize(static_cast<size_t>(layoutc));
        for (uint64_t k = 0; k < layoutc; ++k)
        {
            if (!takeLenField(sv, spec.m_LayoutTypes[static_cast<size_t>(k)]))
            {
                return std::nullopt;
            }
        }
        if (!sv.empty())
        {
            return std::nullopt;
        }
        memo.m_Instances.push_back(std::move(spec));
    }

    auto lCgus = nextLine();
    uint64_t cguCount = 0;
    if (!lCgus || !lCgus->starts_with("cgus ") || !ParseU64Decimal(lCgus->substr(5), cguCount) ||
        cguCount > k_PartitionMemoCguLimit)
    {
        return std::nullopt;
    }
    memo.m_Cgus.reserve(static_cast<size_t>(cguCount));
    for (uint64_t c = 0; c < cguCount; ++c)
    {
        auto lc = nextLine();
        if (!lc || !lc->starts_with("c "))
        {
            return std::nullopt;
        }
        std::string_view sv = lc->substr(2);
        MemoCguSpec cgu;
        auto tokU = nextToken(sv);
        auto tokB = nextToken(sv);
        auto tokBs = nextToken(sv);
        auto tokEn = nextToken(sv);
        auto tokWh = nextToken(sv);
        auto tokSt = nextToken(sv);
        auto tokIn = nextToken(sv);
        auto tokSi = nextToken(sv);
        auto tokNg = nextToken(sv);
        auto tokPi = nextToken(sv);
        auto tokPv = nextToken(sv);
        auto tokGp = nextToken(sv);
        auto tokLt = nextToken(sv);
        uint64_t ngc = 0;
        uint64_t pic = 0;
        uint64_t pvc = 0;
        uint64_t gpc = 0;
        uint64_t ltc = 0;
        if (!tokU || !tokB || !tokBs || !tokEn || !tokWh || !tokSt || !tokIn || !tokSi || !tokNg || !tokPi || !tokPv ||
            !tokGp || !tokLt || nextToken(sv) || !parseU32Tok(*tokU, cgu.m_Unit) ||
            (unitCount > 0 && cgu.m_Unit >= unitCount) || !parseU32Tok(*tokB, cgu.m_Bucket) ||
            !parseU32Tok(*tokBs, cgu.m_Buckets) || !k_ParseBoolTok(*tokEn, cgu.m_Entry) ||
            !k_ParseBoolTok(*tokWh, cgu.m_WholeProgram) || !k_ParseBoolTok(*tokSt, cgu.m_Statics) ||
            !k_ParseBoolTok(*tokIn, cgu.m_Instances) || !k_ParseBoolTok(*tokSi, cgu.m_StdInstances) ||
            !ParseU64Decimal(*tokNg, ngc) || !ParseU64Decimal(*tokPi, pic) || !ParseU64Decimal(*tokPv, pvc) ||
            !ParseU64Decimal(*tokGp, gpc) || !ParseU64Decimal(*tokLt, ltc) || ngc > k_PartitionMemoFnLimit ||
            pic > k_PartitionMemoInstanceLimit || pvc > k_PartitionMemoUnitLimit || gpc > k_PartitionMemoFnLimit ||
            ltc > k_PartitionMemoFnLimit)
        {
            return std::nullopt;
        }
        cgu.m_NonGenericFns.reserve(static_cast<size_t>(ngc));
        for (uint64_t k = 0; k < ngc; ++k)
        {
            auto lf = nextLine();
            if (!lf || !lf->starts_with("fn "))
            {
                return std::nullopt;
            }
            std::string_view fsv = lf->substr(3);
            MemoFnRef ref;
            auto uTok = nextToken(fsv);
            if (!uTok || !parseU32Tok(*uTok, ref.m_Unit) || ref.m_Unit >= unitCount ||
                !takeLenField(fsv, ref.m_LinkName) || ref.m_LinkName.empty() || !fsv.empty())
            {
                return std::nullopt;
            }
            cgu.m_NonGenericFns.push_back(std::move(ref));
        }
        cgu.m_PlacedInstances.reserve(static_cast<size_t>(pic));
        for (uint64_t k = 0; k < pic; ++k)
        {
            auto li = nextLine();
            uint32_t idx = 0;
            if (!li || !li->starts_with("ii ") || !parseU32Tok(li->substr(3), idx) || idx >= instCount)
            {
                return std::nullopt;
            }
            cgu.m_PlacedInstances.push_back(idx);
        }
        cgu.m_Providers.reserve(static_cast<size_t>(pvc));
        for (uint64_t k = 0; k < pvc; ++k)
        {
            auto lp = nextLine();
            uint32_t pv = 0;
            if (!lp || !lp->starts_with("pv ") || !parseU32Tok(lp->substr(3), pv) || pv >= unitCount)
            {
                return std::nullopt;
            }
            cgu.m_Providers.push_back(pv);
        }
        cgu.m_GenericProviders.reserve(static_cast<size_t>(gpc));
        for (uint64_t k = 0; k < gpc; ++k)
        {
            auto lg = nextLine();
            if (!lg || !lg->starts_with("gp "))
            {
                return std::nullopt;
            }
            std::string_view gsv = lg->substr(3);
            MemoFnRef ref;
            auto uTok = nextToken(gsv);
            if (!uTok || !parseU32Tok(*uTok, ref.m_Unit) || ref.m_Unit >= unitCount ||
                !takeLenField(gsv, ref.m_LinkName) || ref.m_LinkName.empty() || !gsv.empty())
            {
                return std::nullopt;
            }
            cgu.m_GenericProviders.push_back(std::move(ref));
        }
        cgu.m_LayoutTypes.reserve(static_cast<size_t>(ltc));
        for (uint64_t k = 0; k < ltc; ++k)
        {
            auto ll = nextLine();
            if (!ll || !ll->starts_with("lt "))
            {
                return std::nullopt;
            }
            std::string_view lsv = ll->substr(3);
            std::string lt;
            if (!takeLenField(lsv, lt) || lt.empty() || !lsv.empty())
            {
                return std::nullopt;
            }
            cgu.m_LayoutTypes.push_back(std::move(lt));
        }
        memo.m_Cgus.push_back(std::move(cgu));
    }

    if (!bytes.empty())
    {
        return std::nullopt;
    }
    return memo;
}

auto ReadPartitionMemo(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<PartitionMemo>
{
    maxBytes = std::min(maxBytes, k_PartitionMemoMaxBytes);
    if (file.empty() || !file.parent_path().empty())
    {
        const Fs::path k_Parent = file.parent_path();
        if (!k_Parent.empty())
        {
            if (!TryRequireNoLinks(k_Parent, file.filename(), "partition memo file"))
            {
                return std::nullopt;
            }
        }
    }
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParsePartitionMemo(secret, k_Read.m_Text, maxBytes);
}

auto WritePartitionMemo(const Digest& secret, const Fs::path& dir, const PartitionMemo& memo) -> bool
{
    const auto k_Formatted = FormatPartitionMemo(secret, memo);
    if (!k_Formatted)
    {
        return false;
    }
    return AtomicWriteFile(dir, ToHex(memo.m_SlotKey) + ".pmem", "partition memo", *k_Formatted);
}

} // namespace Agni
