#include "link/DevPartition.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "link/CoffInspection.hpp"
#include "link/StdBundle.hpp"

namespace Agni
{

namespace LinkInternal
{
// MSVC/clang-cl per-binary private COMDATs (immutable string/float/SIMD
// constant pools and inline UCRT/security helper wrappers) are intentionally
// emitted into each PE binary independently and never exported across DLL
// boundaries; they must not trigger Rule 3/4 duplicate-definition kick-outs
// between EXE and DLL candidates.
auto IsMsvcPrivateComdatSymbol(std::string_view name) -> bool
{
    if (name.starts_with("??_C@") || name.starts_with("__real@") || name.starts_with("__xmm@") ||
        name.starts_with("__ymm@") || name.starts_with("__zmm@"))
    {
        return true;
    }
    static constexpr std::string_view k_PrivateExact[] = {
        "_fltused",
        "__local_stdio_printf_options",
        "__local_stdio_scanf_options",
        "printf",
        "fprintf",
        "sprintf",
        "snprintf",
        "vprintf",
        "vfprintf",
        "vsprintf",
        "vsnprintf",
        "sscanf",
        "vsscanf",
        "_vfprintf_l",
        "_vsnprintf_l",
        "_vsprintf_l",
        "_vsscanf_l",
        "_snprintf_l",
        "_sprintf_l",
        "_vsnprintf",
        "_vsprintf",
    };
    for (const auto k_Sym : k_PrivateExact)
    {
        if (name == k_Sym)
        {
            return true;
        }
    }
    static constexpr std::string_view k_PrivatePrefixes[] = {
        "__security_", "__chkstk",        "_chkstk",   "__C_specific_handler",
        "__GSHandler", "__isa_available", "__vcrt_",   "__acrt_",
        "__scrt_",     "_RTC_",           "__report_",
    };
    for (const auto k_Prefix : k_PrivatePrefixes)
    {
        if (name.starts_with(k_Prefix))
        {
            return true;
        }
    }
    return false;
}
} // namespace LinkInternal
auto IsExportableDevDepsSymbol(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 512)
    {
        return false;
    }
    if (name.front() == '.' || name.front() == '?' || name.front() == '@')
    {
        return false;
    }
    for (const char k_C : name)
    {
        const bool k_Ok = (k_C >= 'A' && k_C <= 'Z') || (k_C >= 'a' && k_C <= 'z') || (k_C >= '0' && k_C <= '9') ||
                          k_C == '_' || k_C == '.' || k_C == '$';
        if (!k_Ok)
        {
            return false;
        }
    }
    static constexpr std::string_view k_BlockedExact[] = {
        "main",
        "wmain",
        "WinMain",
        "wWinMain",
        "DllMain",
        "_DllMainCRTStartup",
        "mainCRTStartup",
        "wmainCRTStartup",
        "__local_stdio_printf_options",
        "__local_stdio_scanf_options",
        "printf",
        "fprintf",
        "sprintf",
        "snprintf",
        "vprintf",
        "vfprintf",
        "vsprintf",
        "vsnprintf",
        "sscanf",
        "vsscanf",
        "_vfprintf_l",
        "_vsnprintf_l",
        "_vsprintf_l",
        "_vsscanf_l",
        "_snprintf_l",
        "_sprintf_l",
        "_vsnprintf",
        "_vsprintf",
    };
    for (const auto k_Blocked : k_BlockedExact)
    {
        if (name == k_Blocked)
        {
            return false;
        }
    }
    static constexpr std::string_view k_BlockedPrefixes[] = {
        "__security_", "__chkstk",        "_chkstk",   "__C_specific_handler",
        "__GSHandler", "__isa_available", "__vcrt_",   "__acrt_",
        "__scrt_",     "_RTC_",           "__report_",
    };
    for (const auto k_Prefix : k_BlockedPrefixes)
    {
        if (name.starts_with(k_Prefix))
        {
            return false;
        }
    }
    return true;
}

auto PartitionDevDepsWindows(const std::vector<CoffSymbolSummary>& exeObjects,
                             const std::vector<DevDepsCandidate>& candidates, DevDepsPartitionReport* report)
    -> std::vector<bool>
{
    DevDepsPartitionReport localReport;
    const std::size_t k_N = candidates.size();
    std::vector<bool> inDll(k_N, false);
    std::unordered_set<std::string_view> exeUndefs;
    std::unordered_set<std::string_view> exeDefs;

    const auto k_AddToExe = [&](const CoffSymbolSummary& s)
    {
        for (const auto& sym : s.m_Undefined)
        {
            exeUndefs.insert(sym);
        }
        for (const auto& sym : s.m_DefinedCode)
        {
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                exeDefs.insert(sym);
            }
        }
        for (const auto& sym : s.m_DefinedData)
        {
            if (!LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                exeDefs.insert(sym);
            }
        }
    };
    for (const auto& obj : exeObjects)
    {
        k_AddToExe(obj);
    }
    for (std::size_t i = 0; i < k_N; ++i)
    {
        const auto& c = candidates[i];
        bool ok = c.m_Eligible && !c.m_Symbols.m_HasWeakExternal;
        if (ok && (c.m_Kind == DevDepsCandidate::Kind::StdCgu || c.m_Kind == DevDepsCandidate::Kind::DepCgu))
        {
            if (c.m_Symbols.m_HasCrtSection || c.m_Symbols.m_HasDrectve)
            {
                ok = false;
            }
        }
        if (ok)
        {
            inDll[i] = true;
        }
        else
        {
            if (c.m_Kind == DevDepsCandidate::Kind::Runtime && localReport.m_RuntimeKickDetail.empty())
            {
                localReport.m_RuntimeKickDetail = !c.m_Eligible ? "ineligible" : "weak_external";
            }
            k_AddToExe(c.m_Symbols);
        }
    }

    const auto k_RecordKickSample = [&](const char* rule, std::string_view sym)
    {
        if (localReport.m_InitialKickSamples.size() < 4U)
        {
            localReport.m_InitialKickSamples.push_back(std::string(rule) + ":" + std::string(sym));
        }
    };
    const auto k_RunFixpoint = [&]()
    {
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (std::size_t i = 0; i < k_N; ++i)
            {
                if (!inDll[i])
                {
                    continue;
                }
                const auto& s = candidates[i].m_Symbols;
                bool kick = false;
                const char* kickRule = nullptr;
                std::string_view kickSym;
                // Rule 1: never put a candidate in the DLL if EXE references any of its
                // DATA symbols.
                for (const auto& sym : s.m_DefinedData)
                {
                    if (exeUndefs.contains(sym))
                    {
                        kick = true;
                        kickRule = "r1";
                        kickSym = sym;
                        ++localReport.m_KickedRule1Data;
                        k_RecordKickSample("r1", sym);
                        break;
                    }
                }
                // Rule 2: never put a candidate in the DLL if EXE references a
                // non-exportable code sym.
                if (!kick)
                {
                    for (const auto& sym : s.m_DefinedCode)
                    {
                        if (exeUndefs.contains(sym) && !IsExportableDevDepsSymbol(sym))
                        {
                            kick = true;
                            kickRule = "r2";
                            kickSym = sym;
                            ++localReport.m_KickedRule2NonExport;
                            k_RecordKickSample("r2", sym);
                            break;
                        }
                    }
                }
                // Rule 3: DLL must be self-contained (never reference a symbol defined in
                // EXE).
                if (!kick)
                {
                    for (const auto& sym : s.m_Undefined)
                    {
                        if (exeDefs.contains(sym))
                        {
                            kick = true;
                            kickRule = "r3";
                            kickSym = sym;
                            ++localReport.m_KickedRule3ExeDep;
                            break;
                        }
                    }
                }
                // Rule 4: never define the same symbol in BOTH the EXE and the DLL
                // (prevents duplicate definitions, COMDAT/linkonce_odr identity splits,
                // dyn/vtable splits, or user overrides).
                if (!kick)
                {
                    for (const auto& sym : s.m_DefinedCode)
                    {
                        if (exeDefs.contains(sym))
                        {
                            kick = true;
                            kickRule = "r4c";
                            kickSym = sym;
                            ++localReport.m_KickedRule4Dup;
                            k_RecordKickSample("r4c", sym);
                            break;
                        }
                    }
                }
                if (!kick)
                {
                    for (const auto& sym : s.m_DefinedData)
                    {
                        if (exeDefs.contains(sym))
                        {
                            kick = true;
                            kickRule = "r4d";
                            kickSym = sym;
                            ++localReport.m_KickedRule4Dup;
                            k_RecordKickSample("r4d", sym);
                            break;
                        }
                    }
                }
                if (kick)
                {
                    if (candidates[i].m_Kind == DevDepsCandidate::Kind::Runtime &&
                        localReport.m_RuntimeKickDetail.empty() && kickRule != nullptr)
                    {
                        localReport.m_RuntimeKickDetail = std::string(kickRule) + ":" + std::string(kickSym);
                    }
                    inDll[i] = false;
                    k_AddToExe(s);
                    changed = true;
                }
            }
        }
    };
    k_RunFixpoint();

    const auto k_CollectExports =
        [&](std::unordered_set<std::string_view>& allExports, std::unordered_set<std::string_view>& refExports)
    {
        allExports.clear();
        refExports.clear();
        for (std::size_t i = 0; i < k_N; ++i)
        {
            if (!inDll[i])
            {
                continue;
            }
            for (const auto& sym : candidates[i].m_Symbols.m_DefinedCode)
            {
                if (IsExportableDevDepsSymbol(sym))
                {
                    allExports.insert(sym);
                    if (exeUndefs.contains(sym))
                    {
                        refExports.insert(sym);
                    }
                }
            }
        }
    };

    std::unordered_set<std::string_view> exports;
    std::unordered_set<std::string_view> refExports;
    k_CollectExports(exports, refExports);

    // When exporting every defined symbol exceeds the PE/COFF 65k ordinal limit,
    // prefer sharding into multiple DLLs (each <= k_DevDepsMaxExports, exporting
    // all eligible symbols so dev_deps_key remains independent of exeUndefs).
    // Only if a single indivisible DATA-coupled component exceeds the cap do we
    // fall back to referenced-only exports and DepCgu trimming.
    if (exports.size() > k_DevDepsMaxExports)
    {
        const auto k_Shards = ShardDevDepsWindows(candidates, inDll, k_DevDepsMaxExports);
        if (k_Shards.size() >= 2U)
        {
            localReport.m_ShardCount = k_Shards.size();
        }
        else
        {
            localReport.m_UseReferencedExportsOnly = true;
            while (refExports.size() > k_DevDepsMaxExports)
            {
                std::size_t worstIdx = k_N;
                std::size_t worstCount = 0;
                for (std::size_t i = 0; i < k_N; ++i)
                {
                    if (!inDll[i] || candidates[i].m_Kind != DevDepsCandidate::Kind::DepCgu)
                    {
                        continue;
                    }
                    std::size_t refCount = 0;
                    for (const auto& sym : candidates[i].m_Symbols.m_DefinedCode)
                    {
                        if (refExports.contains(sym))
                        {
                            ++refCount;
                        }
                    }
                    if (refCount > worstCount)
                    {
                        worstCount = refCount;
                        worstIdx = i;
                    }
                }
                if (worstIdx == k_N)
                {
                    break;
                }
                inDll[worstIdx] = false;
                k_AddToExe(candidates[worstIdx].m_Symbols);
                k_RunFixpoint();
                k_CollectExports(exports, refExports);
            }
        }
    }

    std::size_t dllStd = 0;
    std::size_t dllDep = 0;
    std::size_t dllVendor = 0;
    bool hasRuntimeCandidate = false;
    bool runtimeInDll = false;
    for (std::size_t i = 0; i < k_N; ++i)
    {
        const auto& c = candidates[i];
        if (c.m_Kind == DevDepsCandidate::Kind::Runtime)
        {
            hasRuntimeCandidate = true;
            runtimeInDll = inDll[i];
        }
        if (!inDll[i])
        {
            continue;
        }
        if (c.m_Kind == DevDepsCandidate::Kind::StdCgu)
        {
            ++dllStd;
        }
        else if (c.m_Kind == DevDepsCandidate::Kind::DepCgu)
        {
            ++dllDep;
        }
        else if (c.m_Kind == DevDepsCandidate::Kind::VendorArchive)
        {
            ++dllVendor;
        }
    }

    const std::size_t k_ActiveExports = localReport.m_UseReferencedExportsOnly ? refExports.size() : exports.size();
    localReport.m_TotalExports = exports.size();
    localReport.m_ReferencedExports = refExports.size();
    localReport.m_DllMembers = dllStd + dllDep + dllVendor + (runtimeInDll ? 1U : 0U);

    if (hasRuntimeCandidate && !runtimeInDll)
    {
        localReport.m_FallbackReason = "runtime_in_exe";
    }
    else if (dllVendor == 0 && dllDep == 0 && dllStd < k_StdBundleMinObjects)
    {
        localReport.m_FallbackReason = "too_few_dll_members";
    }
    else if (k_ActiveExports == 0)
    {
        localReport.m_FallbackReason = "no_exports";
    }
    else if (localReport.m_ShardCount < 2U && k_ActiveExports > k_DevDepsMaxExports)
    {
        localReport.m_FallbackReason = "export_limit_exceeded";
    }
    else if (localReport.m_ShardCount == 0)
    {
        localReport.m_ShardCount = 1U;
    }
    if (report != nullptr)
    {
        *report = localReport;
    }
    if (!localReport.m_FallbackReason.empty())
    {
        return {};
    }
    return inDll;
}

auto ShardDevDepsWindows(const std::vector<DevDepsCandidate>& candidates, const std::vector<bool>& inDll,
                         std::size_t maxExportsPerShard) -> std::vector<std::vector<std::size_t>>
{
    const std::size_t k_N = candidates.size();
    if (k_N == 0 || inDll.size() != k_N || maxExportsPerShard == 0)
    {
        return {};
    }
    std::vector<std::size_t> members;
    members.reserve(k_N);
    for (std::size_t i = 0; i < k_N; ++i)
    {
        if (inDll[i])
        {
            members.push_back(i);
        }
    }
    if (members.empty())
    {
        return {};
    }

    std::vector<std::size_t> parent(k_N);
    std::iota(parent.begin(), parent.end(), 0U);
    const auto k_Find = [&](auto& self, std::size_t x) -> std::size_t
    {
        return parent[x] == x ? x : (parent[x] = self(self, parent[x]));
    };
    const auto k_Unite = [&](std::size_t a, std::size_t b)
    {
        const std::size_t k_Ra = k_Find(k_Find, a);
        const std::size_t k_Rb = k_Find(k_Find, b);
        if (k_Ra != k_Rb)
        {
            parent[std::max(k_Ra, k_Rb)] = std::min(k_Ra, k_Rb);
        }
    };

    // Map DATA, non-exportable code, and duplicate definitions across DLL
    // candidates so coupled candidates stay in the same shard.
    std::unordered_map<std::string_view, std::size_t> dataOwners;
    std::unordered_map<std::string_view, std::size_t> nonExportCodeOwners;
    std::unordered_map<std::string_view, std::size_t> allDefOwners;
    for (const std::size_t k_I : members)
    {
        const auto& s = candidates[k_I].m_Symbols;
        for (const auto& sym : s.m_DefinedData)
        {
            if (LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                continue;
            }
            if (const auto [k_It, k_Inserted] = dataOwners.emplace(sym, k_I); !k_Inserted)
            {
                k_Unite(k_I, k_It->second);
            }
            if (const auto [k_It, k_Inserted] = allDefOwners.emplace(sym, k_I); !k_Inserted)
            {
                k_Unite(k_I, k_It->second);
            }
        }
        for (const auto& sym : s.m_DefinedCode)
        {
            if (LinkInternal::IsMsvcPrivateComdatSymbol(sym))
            {
                continue;
            }
            if (!IsExportableDevDepsSymbol(sym))
            {
                if (const auto [k_It, k_Inserted] = nonExportCodeOwners.emplace(sym, k_I); !k_Inserted)
                {
                    k_Unite(k_I, k_It->second);
                }
            }
            if (const auto [k_It, k_Inserted] = allDefOwners.emplace(sym, k_I); !k_Inserted)
            {
                k_Unite(k_I, k_It->second);
            }
        }
    }
    for (const std::size_t k_I : members)
    {
        for (const auto& sym : candidates[k_I].m_Symbols.m_Undefined)
        {
            if (const auto k_It = dataOwners.find(sym); k_It != dataOwners.end())
            {
                k_Unite(k_I, k_It->second);
            }
            if (const auto k_It = nonExportCodeOwners.find(sym); k_It != nonExportCodeOwners.end())
            {
                k_Unite(k_I, k_It->second);
            }
        }
    }

    const auto k_MemberSortKey = [&](std::size_t idx) -> Digest
    {
        const auto& c = candidates[idx];
        Hasher h;
        h.Update("agni-dev-deps-shard-member-1\n");
        std::uint8_t kindByte = 0;
        switch (c.m_Kind)
        {
        case DevDepsCandidate::Kind::StdCgu:
            kindByte = 0;
            break;
        case DevDepsCandidate::Kind::DepCgu:
            kindByte = 1;
            break;
        case DevDepsCandidate::Kind::VendorArchive:
            kindByte = 2;
            break;
        case DevDepsCandidate::Kind::Runtime:
            kindByte = 3;
            break;
        }
        const std::array<std::uint8_t, 2> k_HeaderBytes = {kindByte, static_cast<std::uint8_t>(c.m_Eligible ? 1U : 0U)};
        h.Update(k_HeaderBytes.data(), k_HeaderBytes.size());
        const auto k_HashSorted = [&](std::string_view tag, const std::vector<std::string>& syms)
        {
            std::vector<std::string_view> sorted(syms.begin(), syms.end());
            std::sort(sorted.begin(), sorted.end());
            h.UpdateField(tag);
            h.UpdateField(std::to_string(sorted.size()));
            for (const std::string_view k_Sym : sorted)
            {
                h.UpdateField(k_Sym);
            }
        };
        k_HashSorted("code", c.m_Symbols.m_DefinedCode);
        k_HashSorted("data", c.m_Symbols.m_DefinedData);
        k_HashSorted("undef", c.m_Symbols.m_Undefined);
        return h.GetDigest();
    };

    struct Component
    {
        std::size_t m_Root = 0;
        std::vector<std::size_t> m_Members;
        std::size_t m_ExportCount = 0;
        Digest m_SortKey{};
    };
    std::unordered_map<std::size_t, std::size_t> rootToComp;
    std::vector<Component> comps;
    for (const std::size_t k_I : members)
    {
        const std::size_t k_Root = k_Find(k_Find, k_I);
        auto [it, inserted] = rootToComp.emplace(k_Root, comps.size());
        if (inserted)
        {
            comps.push_back(Component{k_Root, {}, 0, {}});
        }
        comps[it->second].m_Members.push_back(k_I);
    }
    for (auto& comp : comps)
    {
        std::unordered_set<std::string_view> compExports;
        std::vector<Digest> memberKeys;
        memberKeys.reserve(comp.m_Members.size());
        for (const std::size_t k_I : comp.m_Members)
        {
            memberKeys.push_back(k_MemberSortKey(k_I));
            for (const auto& sym : candidates[k_I].m_Symbols.m_DefinedCode)
            {
                if (IsExportableDevDepsSymbol(sym))
                {
                    compExports.insert(sym);
                }
            }
        }
        std::sort(memberKeys.begin(), memberKeys.end());
        Hasher compHasher;
        compHasher.Update("agni-dev-deps-shard-comp-1\n");
        compHasher.UpdateField(std::to_string(memberKeys.size()));
        for (const auto& mk : memberKeys)
        {
            compHasher.Update(mk.data(), mk.size());
        }
        comp.m_SortKey = compHasher.GetDigest();
        comp.m_ExportCount = compExports.size();
        if (comp.m_ExportCount > maxExportsPerShard)
        {
            return {};
        }
    }

    std::sort(comps.begin(), comps.end(),
              [](const Component& a, const Component& b)
              {
                  if (a.m_ExportCount != b.m_ExportCount)
                  {
                      return a.m_ExportCount > b.m_ExportCount;
                  }
                  if (a.m_SortKey != b.m_SortKey)
                  {
                      return a.m_SortKey < b.m_SortKey;
                  }
                  return a.m_Root < b.m_Root;
              });

    std::vector<std::vector<std::size_t>> shards;
    std::vector<std::size_t> shardExportCounts;
    for (const auto& comp : comps)
    {
        std::size_t target = shards.size();
        for (std::size_t s = 0; s < shards.size(); ++s)
        {
            if (shardExportCounts[s] + comp.m_ExportCount <= maxExportsPerShard)
            {
                target = s;
                break;
            }
        }
        if (target == shards.size())
        {
            shards.emplace_back();
            shardExportCounts.push_back(0);
        }
        shards[target].insert(shards[target].end(), comp.m_Members.begin(), comp.m_Members.end());
        shardExportCounts[target] += comp.m_ExportCount;
    }
    for (auto& shard : shards)
    {
        std::sort(shard.begin(), shard.end());
    }
    return shards;
}

} // namespace Agni
