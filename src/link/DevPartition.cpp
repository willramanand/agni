#include "link/DevPartition.hpp"

#include <cstddef>
#include <string_view>
#include <unordered_set>
#include <vector>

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
            k_AddToExe(c.m_Symbols);
        }
    }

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
                // Rule 1: never put a candidate in the DLL if EXE references any of its
                // DATA symbols.
                for (const auto& sym : s.m_DefinedData)
                {
                    if (exeUndefs.contains(sym))
                    {
                        kick = true;
                        ++localReport.m_KickedRule1Data;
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
                            ++localReport.m_KickedRule2NonExport;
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
                            ++localReport.m_KickedRule4Dup;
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
                            ++localReport.m_KickedRule4Dup;
                            break;
                        }
                    }
                }
                if (kick)
                {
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
    // restrict exports to EXE-referenced symbols (and trim excess DepCgu members
    // back into the EXE if even referenced exports exceed the cap).
    if (exports.size() > k_DevDepsMaxExports)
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
    else if (k_ActiveExports > k_DevDepsMaxExports)
    {
        localReport.m_FallbackReason = "export_limit_exceeded";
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

} // namespace Agni
