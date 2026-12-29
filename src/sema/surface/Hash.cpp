#include "base/Hash.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "sema/surface/Describe.hpp"
#include "source/SourceFile.hpp"
#include "support/Fingerprint.hpp"

namespace Agni
{

namespace
{
auto HashSurfaceFacet(std::string_view domain, std::string_view text) -> Digest
{
    Hasher hasher;
    hasher.Update(domain).Update(text);
    return hasher.GetDigest();
}

auto ComputeUnitSplitSurfaceHash(const Program& program, size_t unit) -> std::expected<SplitSurfaceHash, std::string>
{
    const auto k_Parts = DescribeInterface(program, unit);
    if (!k_Parts)
    {
        return std::unexpected(k_Parts.error());
    }
    auto split =
        ComputeSplitSurfaceHash(k_Parts->m_Decl, k_Parts->m_Layout, k_Parts->m_BorrowExport, k_Parts->m_InlineBody);
    const auto k_Mode = program.m_Units[unit]->m_Module.m_LanguageMode;
    if (k_Mode != LanguageMode::Legacy)
    {
        Hasher declHasher;
        declHasher.Update("agni-surface-decl-lang-1\n")
            .Update(split.m_Decl.data(), split.m_Decl.size())
            .Update(LanguageModeName(k_Mode));
        split.m_Decl = declHasher.GetDigest();
    }
    return split;
}

auto ComputeModuleReplaceBit(const Module& module) -> bool
{
    for (const auto& f : module.m_Functions)
    {
        if ((f.m_PublicSymbol || f.m_ConformanceStatement.has_value() || !f.m_AlsoImplements.empty() ||
             f.m_ConformanceQualifier.HasValue()) &&
            std::ranges::any_of(f.m_ReplacesParameters,
                                [](bool b)
                                {
                                    return b;
                                }))
        {
            return true;
        }
    }
    for (const auto& fp : module.m_SynthesizedMethods)
    {
        if (fp && std::ranges::any_of(fp->m_ReplacesParameters,
                                      [](bool b)
                                      {
                                          return b;
                                      }))
        {
            return true;
        }
    }
    return false;
}

constexpr std::string_view k_ReexportsTag = "reexports\n";

void UpdateDecimalLine(Hasher& hasher, size_t value)
{
    char lenBuf[32];
    const auto [k_LenEnd, k_Ec] = std::to_chars(lenBuf, lenBuf + sizeof(lenBuf) - 1, value);
    size_t lenChars = k_Ec == std::errc{} ? static_cast<size_t>(k_LenEnd - lenBuf) : 0;
    lenBuf[lenChars++] = '\n';
    hasher.Update(lenBuf, lenChars);
}

} // namespace

auto ComputeSplitSurfaceHash(std::string_view declText, std::string_view layoutText, std::string_view borrowText,
                             std::string_view inlineText) -> SplitSurfaceHash
{
    SplitSurfaceHash out;
    out.m_Decl = HashSurfaceFacet("agni-surface-decl-1\n", declText);
    out.m_Layout = HashSurfaceFacet("agni-surface-layout-1\n", layoutText);
    out.m_BorrowExport = HashSurfaceFacet("agni-surface-borrow-1\n", borrowText);
    out.m_InlineBody = HashSurfaceFacet("agni-surface-inline-1\n", inlineText);
    return out;
}

auto DeepInterfaceHash(const Program& program, size_t unit)
    -> std::expected<std::reference_wrapper<const std::string>, std::string>
{
    if (unit >= program.m_Units.size())
    {
        return std::unexpected("deep_interface_hash: unit index out of range");
    }
    if (!program.m_DeepInterfaceHashes)
    {
        program.m_DeepInterfaceHashes = std::make_unique<std::vector<std::string>>(program.m_Units.size());
    }
    auto& memo = *program.m_DeepInterfaceHashes;
    memo.resize(program.m_Units.size());
    // Iterative post-order walk: import chains may be arbitrarily deep (no
    // recursion limit). A unit is `open` from its first visit until hashed:
    // meeting an open unit again before it is hashed means a cycle (load_program
    // rejects them; the check keeps the walk finite anyway).
    std::vector<uint8_t> open(program.m_Units.size(), 0);
    std::vector<std::pair<size_t, bool>> pending{{unit, false}};
    while (!pending.empty())
    {
        const auto [k_At, k_ImportsDone] = pending.back();
        pending.pop_back();
        if (!memo[k_At].empty())
        {
            continue;
        }
        const auto k_ImportsRes = DeepImportOrder(program, k_At);
        if (!k_ImportsRes)
        {
            return std::unexpected(k_ImportsRes.error());
        }
        const auto& imports = *k_ImportsRes;
        if (!k_ImportsDone)
        {
            if (open[k_At])
            {
                return std::unexpected("deep_interface_hash: import cycle");
            }
            open[k_At] = 1;
            pending.emplace_back(k_At, true);
            for (const auto k_Import : imports)
            {
                if (memo[k_Import].empty())
                {
                    if (open[k_Import])
                    {
                        return std::unexpected("deep_interface_hash: import cycle");
                    }
                    pending.emplace_back(k_Import, false);
                }
            }
            continue;
        }
        // R5.3d: what each `pub import` resolves to is part of the facade's
        // interface, so a rebinding edit rekeys importers that name the item by
        // qualification.
        const auto k_ReexportsRes = ImportedSymbolIdentities(program, k_At, true);
        if (!k_ReexportsRes)
        {
            return std::unexpected(k_ReexportsRes.error());
        }
        const auto k_Surface = InterfaceText(program.m_Units[k_At]->m_Module);
        const auto& reexports = *k_ReexportsRes;
        Hasher hasher;
        hasher.Update("agni-deep-16\n");
        UpdateDecimalLine(hasher, k_Surface.size() + k_ReexportsTag.size() + reexports.size());
        hasher.Update(k_Surface).Update(k_ReexportsTag).Update(reexports);
        const auto k_Mode = program.m_Units[k_At]->m_Module.m_LanguageMode;
        if (k_Mode != LanguageMode::Legacy)
        {
            hasher.Update("lang\n").Update(LanguageModeName(k_Mode)).Update("\n");
        }
        for (const auto k_Import : imports)
        {
            if (memo[k_Import].empty())
            {
                // Unreachable: every import was pushed above this unit, so it is hashed
                // first.
                return std::unexpected("deep_interface_hash: import cycle");
            }
            hasher.Update(memo[k_Import]);
        }
        memo[k_At] = hasher.GetHexDigest();
    }
    return std::cref(memo[unit]);
}

auto UnitSplitSurfaceHash(const Program& program, size_t unit) -> std::expected<SplitSurfaceHash, std::string>
{
    if (unit >= program.m_Units.size() || !program.m_Units[unit])
    {
        return std::unexpected("unit_split_surface_hash: unit index out of range");
    }
    if (program.m_InterfaceSurfaces && unit < program.m_InterfaceSurfaces->m_SplitReady.size() &&
        program.m_InterfaceSurfaces->m_SplitReady[unit] != 0)
    {
        return program.m_InterfaceSurfaces->m_SplitHashes[unit];
    }
    return ComputeUnitSplitSurfaceHash(program, unit);
}

auto UnitHasReplaceBit(const Program& program, size_t unit) -> bool
{
    if (unit >= program.m_Units.size() || !program.m_Units[unit])
    {
        return false;
    }
    if (program.m_InterfaceSurfaces && unit < program.m_InterfaceSurfaces->m_ReplaceReady.size() &&
        program.m_InterfaceSurfaces->m_ReplaceReady[unit] != 0)
    {
        return program.m_InterfaceSurfaces->m_ReplaceBits[unit] != 0;
    }
    return ComputeModuleReplaceBit(program.m_Units[unit]->m_Module);
}

auto UnitSurfaceKey(const Program& program, size_t unit) -> Digest
{
    if (unit >= program.m_Units.size() || !program.m_Units[unit])
    {
        return Digest{};
    }
    if (program.m_InterfaceSurfaces && unit < program.m_InterfaceSurfaces->m_UnitSurfaceKeyReady.size() &&
        program.m_InterfaceSurfaces->m_UnitSurfaceKeyReady[unit] != 0)
    {
        return program.m_InterfaceSurfaces->m_UnitSurfaceKeys[unit];
    }
    const auto& here = *program.m_Units[unit];
    Hasher hasher;
    hasher.Update("agni-unit-skey-1\n");
    const auto k_Put = [&](std::string_view sv)
    {
        UpdateDecimalLine(hasher, sv.size());
        hasher.Update(sv);
    };
    k_Put(here.m_Module.m_Name);
    k_Put(here.m_PackageId);
    k_Put(here.m_Source ? here.m_Source->m_Path : std::string_view{});
    if (here.m_Module.m_LanguageMode != LanguageMode::Legacy)
    {
        k_Put(LanguageModeName(here.m_Module.m_LanguageMode));
    }
    return hasher.GetDigest();
}

namespace
{
// interface_surface_hash: the units a `[A-Za-z0-9_.]` run of interface text
// names (a superset: a false match only folds one more surface). Canonical type
// names spell their module, so every module whose name is a dot prefix of a run
// counts; `::` reads as `.` (display_type spells `a::b::C` for module a.b's C
// in constant text). Source spellings (interface requirements, bounds) may go
// through `unit`'s own bindings instead, so a run's first segment is also
// looked up structurally: a module alias names its unit, a symbol alias its
// defining unit.
void NamedUnits(const Program::InterfaceSurfaces& surfaces, const Unit& unit, std::string_view spelled,
                std::vector<size_t>& out, std::string& textBuf, std::string& prefix)
{
    std::string_view view = spelled;
    if (spelled.find("::") != std::string_view::npos)
    {
        textBuf.clear();
        textBuf.reserve(spelled.size());
        for (size_t i = 0; i < spelled.size(); ++i)
        {
            if (spelled[i] == ':' && i + 1 < spelled.size() && spelled[i + 1] == ':')
            {
                textBuf.push_back('.');
                ++i;
            }
            else
            {
                textBuf.push_back(spelled[i]);
            }
        }
        view = textBuf;
    }
    const auto k_Word = [](char c)
    {
        const auto k_U = static_cast<unsigned char>(c);
        return (k_U >= 'a' && k_U <= 'z') || (k_U >= 'A' && k_U <= 'Z') || (k_U >= '0' && k_U <= '9') || c == '_' ||
               c == '.';
    };
    const bool k_HasImports = !unit.m_Imports.empty();
    const bool k_HasSymImports = !unit.m_ImportedSymbols.empty();
    for (size_t i = 0; i < view.size();)
    {
        if (!k_Word(view[i]))
        {
            ++i;
            continue;
        }
        size_t end = i;
        while (end < view.size() && k_Word(view[end]))
        {
            ++end;
        }
        const auto k_Run = view.substr(i, end - i);
        const size_t k_FirstDot = k_Run.find('.');
        if (k_HasImports || k_HasSymImports)
        {
            prefix.assign(k_Run.substr(0, k_FirstDot));
            if (k_HasImports)
            {
                if (const auto k_It = unit.m_Imports.find(prefix); k_It != unit.m_Imports.end())
                {
                    out.push_back(k_It->second);
                }
            }
            if (k_HasSymImports)
            {
                if (const auto k_It = unit.m_ImportedSymbols.find(prefix); k_It != unit.m_ImportedSymbols.end())
                {
                    out.push_back(k_It->second.m_Unit);
                }
            }
        }
        // Each dot prefix, then the whole run (transparent string_view lookup: zero
        // alloc).
        for (size_t dot = k_FirstDot;; dot = k_Run.find('.', dot + 1))
        {
            const std::string_view k_Seg = k_Run.substr(0, dot);
            if (const auto k_It = surfaces.m_UnitsByModule.find(k_Seg); k_It != surfaces.m_UnitsByModule.end())
            {
                out.insert(out.end(), k_It->second.begin(), k_It->second.end());
            }
            if (dot == std::string_view::npos)
            {
                break;
            }
        }
        i = end;
    }
}
void EnsureInterfaceSurfaces(const Program& program)
{
    const size_t k_Count = program.m_Units.size();
    if (!program.m_InterfaceSurfaces || program.m_InterfaceSurfaces->m_Hashes.size() != k_Count)
    {
        auto surfaces = std::make_unique<Program::InterfaceSurfaces>();
        surfaces->m_Hashes.resize(k_Count);
        surfaces->m_SplitHashes.resize(k_Count);
        surfaces->m_SplitReady.resize(k_Count, 0);
        surfaces->m_ReplaceBits.resize(k_Count, 0);
        surfaces->m_ReplaceReady.resize(k_Count, 0);
        surfaces->m_UnitSurfaceKeys.resize(k_Count);
        surfaces->m_UnitSurfaceKeyReady.resize(k_Count, 0);
        surfaces->m_InterfaceFingerprints.resize(k_Count);
        surfaces->m_UnitsByModule.reserve(k_Count);
        for (size_t i = 0; i < k_Count; ++i)
        {
            surfaces->m_UnitsByModule[program.m_Units[i]->m_Module.m_Name].push_back(i);
        }
        program.m_InterfaceSurfaces = std::move(surfaces);
        return;
    }
    auto& surfaces = *program.m_InterfaceSurfaces;
    if (surfaces.m_SplitHashes.size() != k_Count)
    {
        surfaces.m_SplitHashes.resize(k_Count);
    }
    if (surfaces.m_SplitReady.size() != k_Count)
    {
        surfaces.m_SplitReady.resize(k_Count, 0);
    }
    if (surfaces.m_ReplaceBits.size() != k_Count)
    {
        surfaces.m_ReplaceBits.resize(k_Count, 0);
    }
    if (surfaces.m_ReplaceReady.size() != k_Count)
    {
        surfaces.m_ReplaceReady.resize(k_Count, 0);
    }
    if (surfaces.m_UnitSurfaceKeys.size() != k_Count)
    {
        surfaces.m_UnitSurfaceKeys.resize(k_Count);
    }
    if (surfaces.m_UnitSurfaceKeyReady.size() != k_Count)
    {
        surfaces.m_UnitSurfaceKeyReady.resize(k_Count, 0);
    }
    if (surfaces.m_InterfaceFingerprints.size() != k_Count)
    {
        surfaces.m_InterfaceFingerprints.resize(k_Count);
    }
}
struct PrecomputedSurface
{
    bool m_Ready = false;
    Hasher m_Hasher;
    SplitSurfaceHash m_Split{};
    bool m_ReplaceBit = false;
    std::pair<std::string, size_t> m_Fp;
    std::vector<size_t> m_Named;
    std::string m_Error;
};
auto PrepareUnitSurface(const Program& program, const Program::InterfaceSurfaces& surfaces, size_t at,
                        const std::vector<size_t>& imports, PrecomputedSurface& out) -> std::expected<void, std::string>
{
    const auto& here = *program.m_Units[at];
    const auto& module = here.m_Module;
    const std::string k_Surface = InterfaceText(module);
    const auto k_SplitRes = ComputeUnitSplitSurfaceHash(program, at);
    if (!k_SplitRes)
    {
        out.m_Error = k_SplitRes.error();
        return std::unexpected(out.m_Error);
    }
    out.m_Split = *k_SplitRes;
    out.m_ReplaceBit = ComputeModuleReplaceBit(module);
    out.m_Fp = {Fingerprint(k_Surface), k_Surface.size()};
    const auto k_ReexportsRes = ImportedSymbolIdentities(program, at, true);
    if (!k_ReexportsRes)
    {
        out.m_Error = k_ReexportsRes.error();
        return std::unexpected(out.m_Error);
    }
    const std::string& reexports = *k_ReexportsRes;
    out.m_Hasher.Update("agni-iface-5\n");
    UpdateDecimalLine(out.m_Hasher, k_Surface.size() + k_ReexportsTag.size() + reexports.size());
    out.m_Hasher.Update(k_Surface).Update(k_ReexportsTag).Update(reexports);
    if (module.m_LanguageMode != LanguageMode::Legacy)
    {
        out.m_Hasher.Update("lang\n").Update(LanguageModeName(module.m_LanguageMode)).Update("\n");
    }
    out.m_Named.clear();
    std::string textBuf;
    std::string prefix;
    NamedUnits(surfaces, here, k_Surface, out.m_Named, textBuf, prefix);
    for (const auto& binding : here.m_ImportedSymbols)
    {
        if (binding.second.m_Reexported)
        {
            out.m_Named.push_back(binding.second.m_Unit);
        }
    }
    if (std::ranges::any_of(module.m_Functions,
                            [](const Function& f)
                            {
                                return f.m_ConstFn;
                            }))
    {
        out.m_Named.insert(out.m_Named.end(), imports.begin(), imports.end());
    }
    out.m_Ready = true;
    return {};
}
} // namespace
auto PrecomputeInterfaceSurfaces(const Program& program, size_t workers) -> std::expected<void, std::string>
{
    const size_t k_Count = program.m_Units.size();
    if (k_Count == 0)
    {
        return {};
    }
    EnsureInterfaceSurfaces(program);
    auto& surfaces = *program.m_InterfaceSurfaces;
    auto& memo = surfaces.m_Hashes;
    std::vector<uint8_t> needed(k_Count, 0);
    std::vector<size_t> toCompute;
    toCompute.reserve(k_Count);
    std::vector<std::vector<size_t>> unitImports(k_Count);
    for (size_t i = 0; i < k_Count; ++i)
    {
        auto orderRes = DeepImportOrder(program, i);
        if (!orderRes)
        {
            return std::unexpected(orderRes.error());
        }
        unitImports[i] = std::move(*orderRes);
        for (const size_t k_Imp : unitImports[i])
        {
            if (memo[k_Imp].empty() && !needed[k_Imp])
            {
                needed[k_Imp] = 1;
                toCompute.push_back(k_Imp);
            }
        }
    }
    if (toCompute.empty())
    {
        // Still ensure all units' split hashes / replace bits / surface keys are populated
        // in parallel so O2 CopyKey, AppendImportedSurfaces, and Summary::Write hit O(1).
        std::vector<size_t> missingSplit;
        missingSplit.reserve(k_Count);
        for (size_t u = 0; u < k_Count; ++u)
        {
            if (program.m_Units[u] && (surfaces.m_SplitReady[u] == 0 || surfaces.m_ReplaceReady[u] == 0 ||
                                       surfaces.m_UnitSurfaceKeyReady[u] == 0))
            {
                missingSplit.push_back(u);
            }
        }
        if (!missingSplit.empty())
        {
            std::vector<std::string> splitErrs(missingSplit.size());
            const auto k_FillOne = [&](size_t idx) -> bool
            {
                const size_t k_U = missingSplit[idx];
                if (surfaces.m_SplitReady[k_U] == 0)
                {
                    const auto k_SplitRes = ComputeUnitSplitSurfaceHash(program, k_U);
                    if (!k_SplitRes)
                    {
                        splitErrs[idx] = k_SplitRes.error();
                        return false;
                    }
                    surfaces.m_SplitHashes[k_U] = *k_SplitRes;
                    surfaces.m_SplitReady[k_U] = 1;
                }
                if (surfaces.m_ReplaceReady[k_U] == 0)
                {
                    surfaces.m_ReplaceBits[k_U] = ComputeModuleReplaceBit(program.m_Units[k_U]->m_Module) ? 1 : 0;
                    surfaces.m_ReplaceReady[k_U] = 1;
                }
                if (surfaces.m_UnitSurfaceKeyReady[k_U] == 0)
                {
                    const auto& here = *program.m_Units[k_U];
                    Hasher h;
                    h.Update("agni-unit-skey-1\n");
                    const auto k_Put = [&](std::string_view sv)
                    {
                        UpdateDecimalLine(h, sv.size());
                        h.Update(sv);
                    };
                    k_Put(here.m_Module.m_Name);
                    k_Put(here.m_PackageId);
                    k_Put(here.m_Source ? here.m_Source->m_Path : std::string_view{});
                    if (here.m_Module.m_LanguageMode != LanguageMode::Legacy)
                    {
                        k_Put(LanguageModeName(here.m_Module.m_LanguageMode));
                    }
                    surfaces.m_UnitSurfaceKeys[k_U] = h.GetDigest();
                    surfaces.m_UnitSurfaceKeyReady[k_U] = 1;
                }
                return true;
            };
            if (workers <= 1 || missingSplit.size() < 4)
            {
                for (size_t idx = 0; idx < missingSplit.size(); ++idx)
                {
                    if (!k_FillOne(idx))
                    {
                        return std::unexpected(splitErrs[idx]);
                    }
                }
            }
            else
            {
                (void)RunPool(std::min(workers, missingSplit.size()), missingSplit.size(), k_FillOne);
                for (const auto& e : splitErrs)
                {
                    if (!e.empty())
                    {
                        return std::unexpected(e);
                    }
                }
            }
        }
        return {};
    }
    if (workers <= 1 || toCompute.size() < 4)
    {
        for (size_t i = 0; i < k_Count; ++i)
        {
            for (const size_t k_Imp : unitImports[i])
            {
                if (const auto k_Hashed = InterfaceSurfaceHash(program, k_Imp); !k_Hashed)
                {
                    return std::unexpected(k_Hashed.error());
                }
            }
        }
        for (size_t u = 0; u < k_Count; ++u)
        {
            if (program.m_Units[u] && surfaces.m_SplitReady[u] == 0)
            {
                const auto k_SplitRes = ComputeUnitSplitSurfaceHash(program, u);
                if (!k_SplitRes)
                {
                    return std::unexpected(k_SplitRes.error());
                }
                surfaces.m_SplitHashes[u] = *k_SplitRes;
                surfaces.m_SplitReady[u] = 1;
            }
            if (program.m_Units[u] && surfaces.m_ReplaceReady[u] == 0)
            {
                surfaces.m_ReplaceBits[u] = ComputeModuleReplaceBit(program.m_Units[u]->m_Module) ? 1 : 0;
                surfaces.m_ReplaceReady[u] = 1;
            }
            if (program.m_Units[u] && surfaces.m_UnitSurfaceKeyReady[u] == 0)
            {
                surfaces.m_UnitSurfaceKeys[u] = UnitSurfaceKey(program, u);
                surfaces.m_UnitSurfaceKeyReady[u] = 1;
            }
        }
        return {};
    }
    constexpr size_t k_Npos = std::numeric_limits<size_t>::max();
    std::vector<size_t> preIndex(k_Count, k_Npos);
    std::vector<PrecomputedSurface> pre(toCompute.size());
    for (size_t idx = 0; idx < toCompute.size(); ++idx)
    {
        preIndex[toCompute[idx]] = idx;
    }
    (void)RunPool(std::min(workers, toCompute.size()), toCompute.size(),
                  [&](size_t idx)
                  {
                      const size_t k_At = toCompute[idx];
                      return PrepareUnitSurface(program, surfaces, k_At, unitImports[k_At], pre[idx]).has_value();
                  });
    for (size_t idx = 0; idx < toCompute.size(); ++idx)
    {
        if (!pre[idx].m_Error.empty())
        {
            return std::unexpected(pre[idx].m_Error);
        }
    }
    // Fold in the exact same serial post-order as `for (i) for (imp :
    // deep_import_order(i))`.
    std::vector<uint8_t> open(k_Count, 0);
    std::vector<size_t> opened;
    opened.reserve(std::min<size_t>(k_Count, 64));
    std::vector<std::pair<size_t, bool>> pending;
    pending.reserve(std::min<size_t>(k_Count, 64));
    std::vector<std::string_view> folded;
    folded.reserve(std::min<size_t>(k_Count, 64));
    for (size_t i = 0; i < k_Count; ++i)
    {
        for (const size_t k_Root : unitImports[i])
        {
            if (!memo[k_Root].empty())
            {
                continue;
            }
            for (const size_t k_Prev : opened)
            {
                open[k_Prev] = 0;
            }
            opened.clear();
            pending.clear();
            pending.emplace_back(k_Root, false);
            while (!pending.empty())
            {
                const auto [k_At, k_ImportsDone] = pending.back();
                pending.pop_back();
                if (!memo[k_At].empty())
                {
                    continue;
                }
                const auto& imports = unitImports[k_At];
                if (!k_ImportsDone)
                {
                    if (open[k_At])
                    {
                        return std::unexpected("interface_surface_hash: import cycle");
                    }
                    open[k_At] = 1;
                    opened.push_back(k_At);
                    pending.emplace_back(k_At, true);
                    for (const auto k_Imp : imports)
                    {
                        if (memo[k_Imp].empty())
                        {
                            if (open[k_Imp])
                            {
                                return std::unexpected("interface_surface_hash: import cycle");
                            }
                            pending.emplace_back(k_Imp, false);
                        }
                    }
                    continue;
                }
                std::optional<PrecomputedSurface> fallbackPre;
                PrecomputedSurface* slot = nullptr;
                if (preIndex[k_At] != k_Npos)
                {
                    slot = &pre[preIndex[k_At]];
                }
                else
                {
                    slot = &fallbackPre.emplace();
                }
                if (!slot->m_Ready)
                {
                    if (const auto k_Prep = PrepareUnitSurface(program, surfaces, k_At, unitImports[k_At], *slot);
                        !k_Prep)
                    {
                        return std::unexpected(k_Prep.error());
                    }
                }
                surfaces.m_InterfaceFingerprints[k_At] = std::move(slot->m_Fp);
                surfaces.m_SplitHashes[k_At] = slot->m_Split;
                surfaces.m_SplitReady[k_At] = 1;
                surfaces.m_ReplaceBits[k_At] = slot->m_ReplaceBit ? 1 : 0;
                surfaces.m_ReplaceReady[k_At] = 1;
                folded.clear();
                for (const auto k_Index : slot->m_Named)
                {
                    if (k_Index != k_At && !memo[k_Index].empty())
                    {
                        folded.emplace_back(memo[k_Index]);
                    }
                }
                std::ranges::sort(folded);
                folded.erase(std::unique(folded.begin(), folded.end()), folded.end());
                for (const auto k_Digest : folded)
                {
                    slot->m_Hasher.Update(k_Digest);
                }
                memo[k_At] = slot->m_Hasher.GetHexDigest();
            }
        }
    }
    // Fill split hashes / replace bits / surface keys for any units not reached via unitImports
    // (e.g. root unit 0 or units reached only via m_ConsumedSurfaces / CopyKey).
    std::vector<size_t> extraSplit;
    for (size_t u = 0; u < k_Count; ++u)
    {
        if (program.m_Units[u] && (surfaces.m_SplitReady[u] == 0 || surfaces.m_ReplaceReady[u] == 0 ||
                                   surfaces.m_UnitSurfaceKeyReady[u] == 0))
        {
            extraSplit.push_back(u);
        }
    }
    if (!extraSplit.empty())
    {
        std::vector<std::string> extraErrs(extraSplit.size());
        (void)RunPool(std::min(workers, extraSplit.size()), extraSplit.size(),
                      [&](size_t idx)
                      {
                          const size_t k_U = extraSplit[idx];
                          if (surfaces.m_SplitReady[k_U] == 0)
                          {
                              const auto k_SplitRes = ComputeUnitSplitSurfaceHash(program, k_U);
                              if (!k_SplitRes)
                              {
                                  extraErrs[idx] = k_SplitRes.error();
                                  return false;
                              }
                              surfaces.m_SplitHashes[k_U] = *k_SplitRes;
                              surfaces.m_SplitReady[k_U] = 1;
                          }
                          if (surfaces.m_ReplaceReady[k_U] == 0)
                          {
                              surfaces.m_ReplaceBits[k_U] =
                                  ComputeModuleReplaceBit(program.m_Units[k_U]->m_Module) ? 1 : 0;
                              surfaces.m_ReplaceReady[k_U] = 1;
                          }
                          if (surfaces.m_UnitSurfaceKeyReady[k_U] == 0)
                          {
                              const auto& here = *program.m_Units[k_U];
                              Hasher h;
                              h.Update("agni-unit-skey-1\n");
                              const auto k_Put = [&](std::string_view sv)
                              {
                                  UpdateDecimalLine(h, sv.size());
                                  h.Update(sv);
                              };
                              k_Put(here.m_Module.m_Name);
                              k_Put(here.m_PackageId);
                              k_Put(here.m_Source ? here.m_Source->m_Path : std::string_view{});
                              if (here.m_Module.m_LanguageMode != LanguageMode::Legacy)
                              {
                                  k_Put(LanguageModeName(here.m_Module.m_LanguageMode));
                              }
                              surfaces.m_UnitSurfaceKeys[k_U] = h.GetDigest();
                              surfaces.m_UnitSurfaceKeyReady[k_U] = 1;
                          }
                          return true;
                      });
        for (const auto& e : extraErrs)
        {
            if (!e.empty())
            {
                return std::unexpected(e);
            }
        }
    }
    return {};
}
auto InterfaceSurfaceHash(const Program& program, size_t unit)
    -> std::expected<std::reference_wrapper<const std::string>, std::string>
{
    if (unit >= program.m_Units.size())
    {
        return std::unexpected("interface_surface_hash: unit index out of range");
    }
    EnsureInterfaceSurfaces(program);
    auto& surfaces = *program.m_InterfaceSurfaces;
    auto& memo = surfaces.m_Hashes;
    if (!memo[unit].empty())
    {
        return std::cref(memo[unit]);
    }
    // The deep hash's iterative post-order walk over deep_import_order (no
    // recursion limit).
    std::vector<uint8_t> open(program.m_Units.size(), 0);
    std::vector<std::pair<size_t, bool>> pending{{unit, false}};
    std::vector<size_t> named;
    std::vector<std::string_view> folded;
    std::string textBuf;
    std::string prefix;
    while (!pending.empty())
    {
        const auto [k_At, k_ImportsDone] = pending.back();
        pending.pop_back();
        if (!memo[k_At].empty())
        {
            continue;
        }
        const auto k_ImportsRes = DeepImportOrder(program, k_At);
        if (!k_ImportsRes)
        {
            return std::unexpected(k_ImportsRes.error());
        }
        const auto& imports = *k_ImportsRes;
        if (!k_ImportsDone)
        {
            if (open[k_At])
            {
                return std::unexpected("interface_surface_hash: import cycle");
            }
            open[k_At] = 1;
            pending.emplace_back(k_At, true);
            for (const auto k_Import : imports)
            {
                if (memo[k_Import].empty())
                {
                    if (open[k_Import])
                    {
                        return std::unexpected("interface_surface_hash: import cycle");
                    }
                    pending.emplace_back(k_Import, false);
                }
            }
            continue;
        }
        const auto& here = *program.m_Units[k_At];
        const auto& module = here.m_Module;
        const auto k_Surface = InterfaceText(module);
        surfaces.m_InterfaceFingerprints[k_At] = {Fingerprint(k_Surface), k_Surface.size()};
        const auto k_SplitRes = ComputeUnitSplitSurfaceHash(program, k_At);
        if (!k_SplitRes)
        {
            return std::unexpected(k_SplitRes.error());
        }
        surfaces.m_SplitHashes[k_At] = *k_SplitRes;
        surfaces.m_SplitReady[k_At] = 1;
        surfaces.m_ReplaceBits[k_At] = ComputeModuleReplaceBit(module) ? 1 : 0;
        surfaces.m_ReplaceReady[k_At] = 1;
        const auto k_ReexportsRes = ImportedSymbolIdentities(program, k_At, true);
        if (!k_ReexportsRes)
        {
            return std::unexpected(k_ReexportsRes.error());
        }
        const auto& reexports = *k_ReexportsRes;
        named.clear();
        NamedUnits(surfaces, here, k_Surface, named, textBuf, prefix);
        // A `pub import` names its defining unit by index, not by spelling: the
        // identity line spells `alias=kind:package:module:name`, and with an empty
        // package id (loose build)
        // `::module` read as a `.` run hid the module from the textual match.
        for (const auto& binding : here.m_ImportedSymbols)
        {
            if (binding.second.m_Reexported)
            {
                named.push_back(binding.second.m_Unit);
            }
        }
        if (std::ranges::any_of(module.m_Functions,
                                [](const Function& f)
                                {
                                    return f.m_ConstFn;
                                }))
        {
            named.insert(named.end(), imports.begin(), imports.end());
        }
        folded.clear();
        for (const auto k_Index : named)
        {
            if (k_Index != k_At && !memo[k_Index].empty())
            {
                folded.emplace_back(memo[k_Index]);
            }
        }
        // Sorted digests, not unit order: independent of unit indices and of how a
        // unit is named.
        std::ranges::sort(folded);
        folded.erase(std::unique(folded.begin(), folded.end()), folded.end());
        Hasher hasher;
        hasher.Update("agni-iface-5\n");
        UpdateDecimalLine(hasher, k_Surface.size() + k_ReexportsTag.size() + reexports.size());
        hasher.Update(k_Surface).Update(k_ReexportsTag).Update(reexports);
        if (module.m_LanguageMode != LanguageMode::Legacy)
        {
            hasher.Update("lang\n").Update(LanguageModeName(module.m_LanguageMode)).Update("\n");
        }
        for (const auto k_Digest : folded)
        {
            hasher.Update(k_Digest);
        }
        memo[k_At] = hasher.GetHexDigest();
    }
    return std::cref(memo[unit]);
}

} // namespace Agni
