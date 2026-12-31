#include "lsp/storage/CheckedDependencies.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "base/Cancellation.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "build_id.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotWriter.hpp"
#include "platform/Files.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceLimits.hpp"
#include "Target.hpp"

namespace Agni::Lsp
{
namespace
{
// Snapshot ASTs omit the editor's semantic references. Store them in the
// same authenticated record. Paths are interned independently of unit
// numbering since the next importing document may discover them in a
// different order.
class Links
{
    std::unordered_map<std::string, size_t> m_Paths;
    std::string m_Bytes;
    void Number(size_t value)
    {
        m_Bytes += std::to_string(value);
        m_Bytes += ' ';
    }
    void Path(const std::string& path)
    {
        const auto [k_At, k_New] = m_Paths.try_emplace(path, m_Paths.size());
        Number(k_At->second);
        if (k_New)
        {
            AppendLengthPrefixed(m_Bytes, path);
        }
    }

public:
    auto Add(const SymbolReference& ref) -> bool
    {
        Number(static_cast<size_t>(ref.m_Kind));
        Path(ref.m_File);
        Number(ref.m_Span.m_Start);
        Number(ref.m_Span.m_End);
        Path(ref.m_Target);
        Number(ref.m_Declaration.m_Start);
        Number(ref.m_Declaration.m_End);
        AppendLengthPrefixed(m_Bytes, ref.m_Detail);
        AppendLengthPrefixed(m_Bytes, ref.m_DerefNote);
        Number(ref.m_PublicSymbol);
        return m_Bytes.size() <= IndexStorage::k_MaxRecord;
    }
    auto Finish(std::string_view bundle) -> std::string
    {
        std::string record;
        AppendLengthPrefixed(record, bundle);
        record += m_Bytes;
        return record;
    }
};

auto ReadLinks(std::string_view bytes, const Program& program, const std::vector<size_t>& units, ResolutionIndex& index)
    -> bool
{
    std::unordered_map<std::string_view, size_t> sizes;
    for (const auto& unit : program.m_Units)
    {
        sizes.emplace(unit->m_Source->m_Path, unit->m_Source->m_Text.size());
    }
    std::unordered_set<std::string_view> owned;
    for (const auto k_Index : units)
    {
        owned.insert(program.m_Units[k_Index]->m_Source->m_Path);
    }
    std::vector<std::string> paths;
    bool ok = true;
    const auto k_Number = [&]() -> uint32_t
    {
        const auto* start = bytes.data();
        const auto* end = start + bytes.size();
        uint32_t value = 0;
        const auto [k_Next, k_Error] = std::from_chars(start, end, value);
        if (k_Error != std::errc{} || k_Next == end || *k_Next != ' ')
        {
            ok = false;
            return 0;
        }
        bytes.remove_prefix(static_cast<size_t>(k_Next - start) + 1);
        return value;
    };
    const auto k_Text = [&]() -> std::string
    {
        const auto k_Value = TakeLengthPrefixed(bytes, IndexStorage::k_MaxRecord);
        if (!k_Value)
        {
            ok = false;
            return {};
        }
        return std::string(*k_Value);
    };
    const auto k_Path = [&]() -> std::string
    {
        const auto k_Id = k_Number();
        if (k_Id == paths.size())
        {
            paths.push_back(k_Text());
        }
        if (k_Id >= paths.size())
        {
            ok = false;
            return {};
        }
        return paths[k_Id];
    };
    const auto k_Valid = [&](const std::string& path, Span span)
    {
        const auto k_At = sizes.find(path);
        return k_At != sizes.end() && span.m_Start <= span.m_End && span.m_End <= k_At->second;
    };
    while (!bytes.empty())
    {
        SymbolReference ref;
        const auto k_Kind = k_Number();
        ref.m_File = k_Path();
        ref.m_Span = {k_Number(), k_Number()};
        ref.m_Target = k_Path();
        ref.m_Declaration = {k_Number(), k_Number()};
        ref.m_Detail = k_Text();
        ref.m_DerefNote = k_Text();
        ref.m_PublicSymbol = k_Number() != 0;
        if (!ok || k_Kind > static_cast<uint32_t>(SymbolReference::Kind::Alias) || !owned.contains(ref.m_File) ||
            !k_Valid(ref.m_File, ref.m_Span) || (!ref.m_Target.empty() && !k_Valid(ref.m_Target, ref.m_Declaration)) ||
            PollCancellationNonThrowing())
        {
            return false;
        }
        ref.m_Kind = static_cast<SymbolReference::Kind>(k_Kind);
        index.m_References.push_back(std::move(ref));
    }
    return true;
}

auto DiskMatches(const std::string& path, const std::string& text, size_t limit) -> bool
{
    const auto k_Read = ReadBounded(std::filesystem::path(path), limit);
    return k_Read.m_Status == BoundedRead::Status::Ok && k_Read.m_Text == text;
}
} // namespace

auto CheckedDependencies::Restore(Program& program, const SourcePlan* plan, const std::filesystem::path& root,
                                  ResolutionIndex& index) -> bool
{
    m_Storage.m_Checked = true;
    if (program.m_Units.size() < 2 || !m_Storage.Ready() ||
        std::any_of(program.m_Units.begin(), program.m_Units.end(),
                    [](const auto& u)
                    {
                        return !u->m_Source->m_Diagnostics.empty();
                    }))
    {
        return true;
    }
    const auto k_Package = [](const Unit& unit)
    {
        return unit.m_ShippedStd          ? std::string{}
               : unit.m_PackageId.empty() ? std::string("@standalone")
                                          : unit.m_PackageId;
    };
    // Unit zero is always live. Only complete dependency groups
    // are restored, in dependency order. An empty id denotes shipped std.
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        const auto& unit = *program.m_Units[i];
        if (!unit.m_ShippedStd && (plan ? !plan->m_Packages.contains(unit.m_PackageId) : !unit.m_PackageId.empty()))
        {
            continue;
        }
        const auto k_Id = k_Package(unit);
        auto& group = m_Groups[k_Id];
        group.m_Id = k_Id;
        group.m_Root = unit.m_ShippedStd ? ShippedStdRoot() : plan ? plan->m_Packages.at(k_Id).m_Root : root;
        group.m_Units.push_back(i);
        const auto k_Dep = [&](size_t dep)
        {
            const auto k_Other = k_Package(*program.m_Units[dep]);
            if (dep == 0 || k_Other != k_Id)
            {
                group.m_Requires.insert(k_Other);
            }
        };
        for (const auto& item : unit.m_Imports)
        {
            k_Dep(item.second);
        }
        for (const auto& item : unit.m_ImportPaths)
        {
            k_Dep(item.second);
        }
        for (const auto& item : unit.m_SymbolPaths)
        {
            k_Dep(item.second.m_Unit);
        }
        for (const auto& item : unit.m_ImportedSymbols)
        {
            k_Dep(item.second.m_Unit);
        }
    }
    Hasher context;
    context.UpdateField("agni-lsp-checked-1");
    context.UpdateField(AGNI_BUILD_ID);
    context.UpdateField(std::to_string(ErrorLimit()));
    context.UpdateField(std::to_string(BorrowWorkScale()));
    context.UpdateField(TargetDescriptionJson(*program.m_Target));
    context.UpdateField(program.m_Build.m_TestBuild ? "tests" : "normal");
    context.UpdateField(plan ? plan->m_Identity : "");
    context.UpdateField(plan ? plan->m_EntryPackage : "");
    context.UpdateField(std::to_string(static_cast<int>(program.m_Units.front()->m_Module.m_LanguageMode)));
    const auto k_Context = context.GetHexDigest();
    bool progress = true;
    while (progress)
    {
        progress = false;
        for (auto& [k_Id, group] : m_Groups)
        {
            if (group.m_Ready || !std::all_of(group.m_Requires.begin(), group.m_Requires.end(),
                                              [&](const auto& dep)
                                              {
                                                  return m_Groups.contains(dep) && m_Groups.at(dep).m_Ready;
                                              }))
            {
                continue;
            }
            Hasher hash;
            hash.UpdateField(k_Context);
            hash.UpdateField(k_Id);
            hash.UpdateField(ProbePathBytes(group.m_Root));
            hash.UpdateField(std::to_string(group.m_Requires.size()));
            bool eligible = true;
            for (const auto& dep : group.m_Requires)
            {
                hash.UpdateField(ToHex(m_Groups.at(dep).m_Key));
                eligible = eligible && m_Groups.at(dep).m_Hit;
            }
            std::sort(group.m_Units.begin(), group.m_Units.end(),
                      [&](size_t a, size_t b)
                      {
                          return program.m_Units[a]->m_Source->m_Path < program.m_Units[b]->m_Source->m_Path;
                      });
            for (const auto k_Index : group.m_Units)
            {
                if (PollCancellationNonThrowing())
                {
                    return false;
                }
                const auto& unit = *program.m_Units[k_Index];
                hash.UpdateField(unit.m_Module.m_Name);
                hash.UpdateField(std::to_string(static_cast<int>(unit.m_Module.m_LanguageMode)));
                const auto k_Bindings = [&](const auto& entries, const auto& resolve)
                {
                    hash.UpdateField(std::to_string(entries.size()));
                    for (const auto& [name, entry] : entries)
                    {
                        hash.UpdateField(name);
                        const auto& target = *program.m_Units[resolve(entry)];
                        hash.UpdateField(target.m_Source->m_Path);
                        hash.UpdateField(target.m_Module.m_Name);
                    }
                };
                const auto k_Module = [](size_t idx)
                {
                    return idx;
                };
                const auto k_Symbol = [&](const auto& symbol)
                {
                    hash.UpdateField(symbol.m_Name);
                    return symbol.m_Unit;
                };
                k_Bindings(unit.m_Imports, k_Module);
                k_Bindings(unit.m_ImportPaths, k_Module);
                k_Bindings(unit.m_ImportedSymbols, k_Symbol);
                k_Bindings(unit.m_SymbolPaths, k_Symbol);
                hash.UpdateField(unit.m_Source->m_Path);
                hash.UpdateField(unit.m_Source->m_Text);
                hash.UpdateField(std::to_string(unit.m_Embedded.size()));
                for (const auto& embed : unit.m_Embedded)
                {
                    hash.UpdateField(embed.m_Path);
                    hash.UpdateField(embed.m_Bytes);
                }
            }
            group.m_Key = hash.GetDigest();
            group.m_Ready = true;
            m_Order.push_back(&group);
            progress = true;
            if (eligible && !Load(group, program, index))
            {
                return false;
            }
        }
    }
    return true;
}
auto CheckedDependencies::Load(Group& group, Program& program, ResolutionIndex& index) -> bool
{
    auto bytes = m_Storage.Read(ToHex(group.m_Key));
    if (!bytes)
    {
        return true;
    }
    std::string_view data(*bytes);
    const auto k_Bundle = TakeLengthPrefixed(data, IndexStorage::k_MaxRecord);
    if (!k_Bundle)
    {
        return true;
    }
    auto snapshot = ParseStdSnapshot(m_Storage.m_Secret, group.m_Key, std::string(*k_Bundle));
    if (!snapshot || snapshot->m_Units.size() != group.m_Units.size())
    {
        return true;
    }
    if (!ReadLinks(data, program, group.m_Units, index))
    {
        return false;
    }
    auto hydration = std::make_shared<StdSnapshotHydration>();
    if (program.m_SnapshotHydration)
    {
        hydration->m_ExportRoutes = program.m_SnapshotHydration->m_ExportRoutes;
    }
    hydration->m_ExportRoutes.insert(hydration->m_ExportRoutes.end(), snapshot->m_ExportRoutes.begin(),
                                     snapshot->m_ExportRoutes.end());
    hydration->m_UnitFixups.resize(program.m_Units.size());
    for (const auto k_Index : group.m_Units)
    {
        auto& unit = *program.m_Units[k_Index];
        const auto k_Id = snapshot->FindModule(unit.m_Module.m_Name);
        Source source;
        if (!k_Id || PollCancellationNonThrowing() ||
            !snapshot->DecodeUnit(*k_Id, std::filesystem::path(unit.m_Source->m_Path), source, unit.m_Module,
                                  unit.m_InactiveSpans, hydration->m_UnitFixups[k_Index].emplace()) ||
            source.m_Text != unit.m_Source->m_Text)
        {
            return false;
        }
        unit.m_SnapshotHydrated = true;
    }
    bytes.reset();
    program.m_SnapshotHydration = std::move(hydration);
    size_t loaded = 0;
    if (group.m_Id.empty())
    {
        loaded = HydrateStdSnapshotProgram(program, *snapshot);
    }
    else if (group.m_Id == "@standalone")
    {
        loaded = HydrateStandaloneImports(program, *snapshot);
    }
    else
    {
        PackageSnapshot package;
        package.m_PackageId = group.m_Id;
        package.m_Bundle = std::move(*snapshot);
        loaded = HydratePackageSnapshotProgram(program, package);
    }
    if (loaded != group.m_Units.size())
    {
        return false;
    }
    m_Reused += loaded;
    group.m_Hit = true;
    return true;
}

auto CheckedDependencies::Save(const Program& program, const ResolutionIndex& index) -> size_t
{
    if (!program.m_BorrowsChecked || !program.m_PhasesComplete ||
        std::all_of(m_Order.begin(), m_Order.end(),
                    [](const auto* group)
                    {
                        return group->m_Hit;
                    }))
    {
        return 0;
    }
    size_t written = 0;
    std::unordered_map<std::string_view, std::vector<const SymbolReference*>> links;
    for (const auto& ref : index.m_References)
    {
        links[ref.m_File].push_back(&ref);
    }
    for (auto* item : m_Order)
    {
        auto& group = *item;
        if (group.m_Hit || PollCancellationNonThrowing() ||
            !std::all_of(group.m_Requires.begin(), group.m_Requires.end(),
                         [&](const auto& dep)
                         {
                             return m_Groups.at(dep).m_Hit;
                         }))
        {
            continue;
        }
        Links refs;
        const auto k_Clean = [&](size_t id)
        {
            const auto& unit = *program.m_Units[id];
            if (PollCancellationNonThrowing() || !unit.m_Source->m_Diagnostics.empty() ||
                !DiskMatches(unit.m_Source->m_Path, unit.m_Source->m_Text, SourceSizeLimit()))
            {
                return false;
            }
            for (const auto& embed : unit.m_Embedded)
            {
                if (!DiskMatches(embed.m_Path, embed.m_Bytes, EmbedSizeLimit()))
                {
                    return false;
                }
            }
            for (const auto* ref : links[unit.m_Source->m_Path])
            {
                if (!refs.Add(*ref))
                {
                    return false;
                }
            }
            return true;
        };
        if (!std::all_of(group.m_Units.begin(), group.m_Units.end(), k_Clean))
        {
            continue;
        }
        std::optional<std::string> snapshot;
        if (group.m_Id.empty())
        {
            snapshot = SerializeStdSnapshot(m_Storage.m_Secret, group.m_Key, program, group.m_Root);
        }
        else
        {
            // The editor already checked exact transitive input digests,
            // so it needs only the package codec, not the CLI surface manifest.
            const std::unordered_set<size_t> k_Own(group.m_Units.begin(), group.m_Units.end());
            const std::unordered_set<std::string> k_External(group.m_Requires.begin(), group.m_Requires.end());
            const auto k_Ptrs = SnapshotInternal::PtrLookup::BuildFiltered(program, k_Own, true, &k_External);
            snapshot = SnapshotInternal::SerializeSnapshotImpl(m_Storage.m_Secret, group.m_Key, program, group.m_Root,
                                                               k_Ptrs, group.m_Units, nullptr, true);
        }
        if (snapshot && !PollCancellationNonThrowing() && m_Storage.Write(ToHex(group.m_Key), refs.Finish(*snapshot)))
        {
            group.m_Hit = true;
            written += group.m_Units.size();
        }
    }
    m_Storage.Trim();
    return written;
}
} // namespace Agni::Lsp
