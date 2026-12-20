#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>

#include "analysis/ModuleAdmission.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Unit.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/PathScope.hpp"
#include "source/BodySkips.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"

namespace Agni::ModulesInternal
{

auto ModuleLoader::ImportSpelling(const std::string& path) -> std::string
{
    std::string result;
    for (const char k_C : path)
    {
        if (k_C == '.')
        {
            result += "::";
        }
        else
        {
            result += k_C;
        }
    }
    return result;
}

auto ModuleLoader::ResolveRequest(Unit& unit, const Import& import, const std::string& name, Request& result) -> bool
{
    result = Request{};
    result.m_PackageId = unit.m_PackageId;
    result.m_LogicalName = name;
    result.m_ModuleRoot = m_Root;
    if (m_SourcePlan)
    {
        const auto& owner = m_SourcePlan->m_Packages.at(unit.m_PackageId);
        result.m_ModuleRoot = owner.m_SourceRoot;
        const auto k_Dot = name.find('.');
        const auto k_Alias = name.substr(0, k_Dot);
        auto local = name;
        std::replace(local.begin(), local.end(), '.', '/');
        // The LSP workspace entry (partial load) imports every local module by its
        // logical name: a local module spelled like a dependency alias is that
        // local module, not the dependency, or it would never be indexed.
        auto found = owner.m_Dependencies.find(k_Alias);
        // One probe of the local path per import: a second one would log a
        // duplicate inputs_log entry that every reuse check (analysis_session.cpp)
        // answers again.
        std::optional<bool> localExists;
        const auto k_LocalProbe = [&](bool& exists)
        {
            if (!localExists)
            {
                bool probed = false;
                if (!Probe(unit, import, result.m_ModuleRoot / (local + ".agni"), probed))
                {
                    return false;
                }
                localExists = probed;
            }
            exists = *localExists;
            return true;
        };
        if (found != owner.m_Dependencies.end() && k_Partial && unit.m_Source == &m_Entry)
        {
            bool exists = false;
            if (!k_LocalProbe(exists))
            {
                return false;
            }
            if (exists)
            {
                found = owner.m_Dependencies.end();
            }
        }
        if (found != owner.m_Dependencies.end())
        {
            bool exists = false;
            if (!k_LocalProbe(exists))
            {
                return false;
            }
            if (exists || m_Names.contains(unit.m_PackageId + '.' + name))
            {
                FailAndStop(*unit.m_Source, "E0113",
                            "dependency alias conflicts with a local module: '" + k_Alias + "'", import.m_Span);
                return false;
            }
            result.m_PackageId = found->second;
            const auto& target = m_SourcePlan->m_Packages.at(result.m_PackageId);
            result.m_ModuleRoot = target.m_SourceRoot;
            result.m_PackageEntry = k_Dot == std::string::npos;
            if (result.m_PackageEntry)
            {
                result.m_Path = target.m_Entry;
                result.m_AllowedRoot = target.m_Root;
            }
            else
            {
                result.m_LogicalName = name.substr(k_Dot + 1);
            }
        }
    }
    result.m_Key =
        m_SourcePlan ? result.m_PackageId + (result.m_PackageEntry ? "#entry" : "." + result.m_LogicalName) : name;
    if (!result.m_PackageEntry)
    {
        auto relative = result.m_LogicalName;
        std::replace(relative.begin(), relative.end(), '.', '/');
        result.m_Path = result.m_ModuleRoot / (relative + ".agni");
        result.m_AllowedRoot = result.m_ModuleRoot;
    }
    // D549 (lead override) + D554: `std` is a reserved root. A `std.*` module
    // always comes from the shipped stdlib/; a local file at that path would
    // shadow it (supply-chain confusion), so it is E0116 instead of a silent
    // override. Inside stdlib/ the two paths coincide.
    if (!result.m_PackageEntry && (name == "std" || name.starts_with("std.")))
    {
        const bool k_InsideStd = !StdRoot().empty() && WithinRoot(result.m_Path, StdRoot());
        if (!k_InsideStd)
        {
            bool shadowsStd = false;
            if (!Probe(unit, import, result.m_Path, shadowsStd))
            {
                return false;
            }
            if (shadowsStd)
            {
                FailAndStop(*unit.m_Source, "E0116",
                            "local module '" + ImportSpelling(import.m_Path) +
                                "' is under the reserved root 'std'; the shipped std cannot "
                                "be shadowed - rename the local module",
                            import.m_Span);
                return false;
            }
        }
    }
    if (!result.m_PackageEntry && (name == "std" || name.starts_with("std.")) && !StdRoot().empty())
    {
        auto relative = name;
        std::replace(relative.begin(), relative.end(), '.', '/');
        result.m_ModuleRoot = result.m_AllowedRoot = StdRoot();
        result.m_Path = result.m_ModuleRoot / (relative + ".agni");
        result.m_LogicalName = name;
        result.m_Key = "std#" + name;
        result.m_ShippedStd = true;
    }
    return true;
}

auto ModuleLoader::ShippedStdEntry(const std::string& name) -> bool
{
    if (StdRoot().empty() || (name != "std" && !name.starts_with("std.")))
    {
        return false;
    }
    std::error_code error;
    const auto k_Path = WeaklyCanonicalPath(Fs::path(m_Entry.m_Path), error);
    return !error && WithinRoot(k_Path, StdRoot());
}

auto ModuleLoader::EntryFile(const Fs::path& path) -> bool
{
    bool result = Overlay(path) != nullptr;
    if (!result)
    {
        // P2 b3: one answer per package entry (asked once per load), not one per
        // call.
        if (const auto k_Found = m_RegularMemo.find(path); k_Found != m_RegularMemo.end())
        {
            result = k_Found->second.m_Value;
        }
        else
        {
            std::error_code error;
            result = Fs::is_regular_file(path, error) && !error;
            m_RegularMemo.emplace(path, Answer<bool>{result, error});
        }
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Regular, path, result);
    return result;
}

auto ModuleLoader::EquivalentFiles(const Fs::path& a, const Fs::path& b) -> bool
{
    // Unsaved documents have no file identity: compare their resolved paths
    // instead.
    bool bothExist = false;
    if (k_Sources)
    {
        std::error_code ecA;
        std::error_code ecB;
        bothExist = Fs::exists(a, ecA) && !ecA && Fs::exists(b, ecB) && !ecB;
    }
    bool result = false;
    if (k_Sources && !bothExist)
    {
        std::error_code ecA;
        std::error_code ecB;
        const auto k_Wa = Fs::weakly_canonical(a, ecA);
        const auto k_Wb = Fs::weakly_canonical(b, ecB);
        result = !ecA && !ecB && k_Wa == k_Wb;
    }
    else
    {
        result = EquivalentOf(a, b);
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Equivalent, a, result, b);
    return result;
}

void ModuleLoader::RecordUnusable(Unit& unit, const Import& import, const std::error_code& error)
{
    if (error == std::errc::filename_too_long)
    {
        FailAndStop(*unit.m_Source, "E0002",
                    "module import '" + ImportSpelling(import.m_Path) + "' names a path longer than the host allows",
                    import.m_Span);
        return;
    }
    FailAndStop(*unit.m_Source, "E0110",
                "cannot resolve module import '" + ImportSpelling(import.m_Path) + "': " + error.message(),
                import.m_Span);
}

auto ModuleLoader::DiskStamp(const Fs::path& path) -> std::optional<SourceOrigin::DiskStamp>
{
    std::error_code error;
    SourceOrigin::DiskStamp stamp;
    stamp.m_Size = Fs::file_size(path, error);
    if (!error)
    {
        stamp.m_Time = Fs::last_write_time(path, error);
    }
    return error ? std::nullopt : std::optional{stamp};
}

auto ModuleLoader::ExactCase(const Fs::path& path) -> bool
{
    auto [found, fresh] = m_Listings.try_emplace(path.parent_path());
    Listing& listing = found->second;
    if (fresh)
    {
        std::error_code error;
        Fs::directory_iterator it(path.parent_path(), error);
        for (const Fs::directory_iterator k_End; !error && it != k_End; it.increment(error))
        {
            listing.m_Names.insert(it->path().filename());
        }
        listing.m_Failed = static_cast<bool>(error);
    }
    return listing.m_Failed || listing.m_Names.contains(path.filename());
}

auto ModuleLoader::ProbePath(const Fs::path& path, std::error_code& error) -> bool
{
    bool found = Overlay(path) || ExistsOf(path, error);
    if (error)
    {
        return false;
    }
    if (found && !Overlay(path))
    {
        found = ExactCase(path);
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Exists, path, found);
    return found;
}

auto ModuleLoader::Probe(Unit& unit, const Import& import, const Fs::path& path, bool& found) -> bool
{
    std::error_code error;
    found = ProbePath(path, error);
    if (error)
    {
        RecordUnusable(unit, import, error);
        return false;
    }
    return true;
}

auto ModuleLoader::Available(Unit& unit, const Import& import, const Request& requested, bool& available) -> bool
{
    if (m_Names.contains(requested.m_Key))
    {
        available = true;
        return true;
    }
    if (requested.m_Path.empty())
    {
        available = false;
        return true;
    }
    return Probe(unit, import, requested.m_Path, available);
}

auto ModuleLoader::BuildRequestIfValid(const std::string& pkgId, const std::string& name, Request& result) -> bool
{
    result = Request{};
    result.m_PackageId = pkgId;
    result.m_LogicalName = name;
    result.m_ModuleRoot = m_Root;
    if (m_SourcePlan)
    {
        const auto& owner = m_SourcePlan->m_Packages.at(pkgId);
        result.m_ModuleRoot = owner.m_SourceRoot;
        const auto k_Dot = name.find('.');
        const auto k_Alias = name.substr(0, k_Dot);
        auto local = name;
        std::replace(local.begin(), local.end(), '.', '/');
        if (const auto k_Found = owner.m_Dependencies.find(k_Alias); k_Found != owner.m_Dependencies.end())
        {
            std::error_code ec;
            if (ProbePath(result.m_ModuleRoot / (local + ".agni"), ec) || ec || m_Names.contains(pkgId + '.' + name))
            {
                return false;
            }
            result.m_PackageId = k_Found->second;
            const auto& target = m_SourcePlan->m_Packages.at(result.m_PackageId);
            result.m_ModuleRoot = target.m_SourceRoot;
            result.m_PackageEntry = k_Dot == std::string::npos;
            if (result.m_PackageEntry)
            {
                result.m_Path = target.m_Entry;
                result.m_AllowedRoot = target.m_Root;
            }
            else
            {
                result.m_LogicalName = name.substr(k_Dot + 1);
            }
        }
    }
    result.m_Key =
        m_SourcePlan ? result.m_PackageId + (result.m_PackageEntry ? "#entry" : "." + result.m_LogicalName) : name;
    if (!result.m_PackageEntry)
    {
        auto relative = result.m_LogicalName;
        std::replace(relative.begin(), relative.end(), '.', '/');
        result.m_Path = result.m_ModuleRoot / (relative + ".agni");
        result.m_AllowedRoot = result.m_ModuleRoot;
    }
    if (!result.m_PackageEntry && (name == "std" || name.starts_with("std.")))
    {
        const bool k_InsideStd = !StdRoot().empty() && WithinRoot(result.m_Path, StdRoot());
        std::error_code ec;
        if (!k_InsideStd && (ProbePath(result.m_Path, ec) || ec))
        {
            return false;
        }
        if (!StdRoot().empty())
        {
            auto relative = name;
            std::replace(relative.begin(), relative.end(), '.', '/');
            result.m_ModuleRoot = result.m_AllowedRoot = StdRoot();
            result.m_Path = result.m_ModuleRoot / (relative + ".agni");
            result.m_LogicalName = name;
            result.m_Key = "std#" + name;
            result.m_ShippedStd = true;
        }
    }
    return true;
}

auto ModuleLoader::WeaklyCanonicalPath(const Fs::path& path, std::error_code& error) -> Fs::path
{
    Fs::path result;
    if (const auto k_Found = m_WeakMemo.find(path); k_Found != m_WeakMemo.end())
    {
        result = k_Found->second.m_Value;
        error = k_Found->second.m_Error;
    }
    else
    {
        result = Fs::weakly_canonical(path, error);
        m_WeakMemo.emplace(path, Answer<Fs::path>{result, error}); // package roots repeat
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::WeaklyCanonical, path,
                error ? std::string("!") : ProbePathBytes(result));
    return result;
}

} // namespace Agni::ModulesInternal
