#include "driver/LinkDemands.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
void CollectAnnotationLibraryNames(const BuiltinAnnotation& a, std::vector<std::string_view>& out)
{
    if (a.m_Text)
    {
        out.push_back(*a.m_Text);
    }
    for (const auto& extra : a.m_MoreTexts)
    {
        out.push_back(extra);
    }
}

void AppendUnique(std::vector<std::string>& out, std::string_view value)
{
    if (std::find(out.begin(), out.end(), value) == out.end())
    {
        out.emplace_back(value);
    }
}

void AppendFixtureVendorLinks(std::string_view fixture, std::string_view module, std::vector<std::string>& libs)
{
    std::string_view rest = fixture;
    while (!rest.empty())
    {
        const auto k_End = rest.find(';');
        const auto k_Entry = rest.substr(0, k_End);
        rest = k_End == std::string_view::npos ? std::string_view{} : rest.substr(k_End + 1);
        const auto k_Equals = k_Entry.find('=');
        if (k_Equals == std::string_view::npos || k_Entry.substr(0, k_Equals) != module)
        {
            continue;
        }
        auto names = k_Entry.substr(k_Equals + 1);
        while (!names.empty())
        {
            const auto k_Comma = names.find(',');
            if (const auto k_Name = names.substr(0, k_Comma); !k_Name.empty())
            {
                AppendUnique(libs, k_Name);
            }
            names = k_Comma == std::string_view::npos ? std::string_view{} : names.substr(k_Comma + 1);
        }
    }
}
} // namespace

auto ValidDeclaredLinkLibrary(std::string_view name) -> bool
{
    if (name.empty() || name.size() > max_link_library_name || name.front() == '-' || name.front() == '.' ||
        name.back() == '.' || name.find("..") != std::string_view::npos)
    {
        return false;
    }
    for (const char k_C : name)
    {
        const bool k_Ok = (k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') ||
                          k_C == '_' || k_C == '-' || k_C == '.';
        if (!k_Ok)
        {
            return false;
        }
    }
    return true;
}

auto ValidateDeclaredLinkLibraries(const Program& program) -> bool
{
    Source* rootSource = program.m_Units.empty() ? nullptr : program.m_Units[0]->m_Source;
    auto failAt = [&](const Unit& unit, std::string message, Span span) -> bool
    {
        RecordFailure(*unit.m_Source, Diagnostic{"E0801", std::move(message), span, unit.m_Source->Locate(span)});
        if (rootSource && unit.m_Source != rootSource && !unit.m_Source->m_Diagnostics.empty())
        {
            rootSource->m_Diagnostics.push_back(unit.m_Source->m_Diagnostics.back());
        }
        return false;
    };
    std::set<std::string, std::less<>> programLibs;
    std::vector<std::string_view> names;
    const auto k_CheckAnnotations = [&](const Unit& unit, const std::vector<BuiltinAnnotation>& anns, bool allowExtern,
                                        std::set<std::string, std::less<>>& modLibs) -> bool
    {
        std::optional<Span> vendorSpan;
        bool hasLibrary = false;
        for (const auto& a : anns)
        {
            if (a.m_Space == "link" && a.m_Name == "vendor")
            {
                if (!allowExtern)
                {
                    return failAt(unit,
                                  "'@link::vendor' attaches only to an 'extern' function "
                                  "or 'extern' "
                                  "variable",
                                  a.m_Span);
                }
                vendorSpan = a.m_Span;
                continue;
            }
            if (a.m_Space != "link" || a.m_Name != "library")
            {
                continue;
            }
            hasLibrary = true;
            if (!allowExtern)
            {
                return failAt(unit,
                              "'@link::library' attaches only to an 'extern' function or "
                              "'extern' variable",
                              a.m_Span);
            }
            names.clear();
            CollectAnnotationLibraryNames(a, names);
            if (names.size() > max_link_libraries)
            {
                return failAt(unit,
                              "'@link::library' lists more than " + std::to_string(max_link_libraries) + " libraries",
                              a.m_Span);
            }
            for (const auto k_Name : names)
            {
                if (!ValidDeclaredLinkLibrary(k_Name))
                {
                    return failAt(unit,
                                  "invalid library name '" + std::string(k_Name) + "' in '@link::library': use 1.." +
                                      std::to_string(max_link_library_name) +
                                      " ASCII alphanumeric, '_', '-', or '.' characters "
                                      "(no leading '-' "
                                      "or '.', no trailing '.', no '..')",
                                  a.m_Span);
                }
                modLibs.emplace(k_Name);
                if (modLibs.size() > max_link_libraries)
                {
                    return failAt(unit,
                                  "module exceeds maximum of " + std::to_string(max_link_libraries) +
                                      " distinct '@link::library' libraries",
                                  a.m_Span);
                }
                programLibs.emplace(k_Name);
                if (programLibs.size() > max_link_libraries)
                {
                    return failAt(unit,
                                  "program exceeds maximum of " + std::to_string(max_link_libraries) +
                                      " distinct '@link::library' libraries",
                                  a.m_Span);
                }
            }
        }
        if (vendorSpan && !hasLibrary)
        {
            return failAt(unit,
                          "'@link::vendor' requires '@link::library(...)' on the same "
                          "declaration",
                          *vendorSpan);
        }
        return true;
    };
    for (const auto& unit : program.m_Units)
    {
        std::set<std::string, std::less<>> modLibs;
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (!k_CheckAnnotations(*unit, f.m_Annotations, f.m_CAbi == Function::CAbi::Extern && !f.m_Builtin,
                                    modLibs))
            {
                return false;
            }
        }
        for (const auto& g : unit->m_Module.m_Globals)
        {
            if (!k_CheckAnnotations(*unit, g.m_Annotations, g.m_CExtern, modLibs))
            {
                return false;
            }
        }
    }
    return true;
}

namespace
{
auto CollectProgramLinkDemandsImpl(const Program& program, const Partition& cgus,
                                   std::expected<Fs::path, std::string> (*resolveVendorRoot)(),
                                   Fs::path (*resolveVendorRootLegacy)())
    -> std::expected<ProgramLinkDemands, std::string>
{
    ProgramLinkDemands out;
    std::optional<Fs::path> resolvedVendorDir;
    std::optional<std::string> vendorError;
    auto vendorDir = [&]() -> const Fs::path*
    {
        if (!resolvedVendorDir && !vendorError)
        {
            if (resolveVendorRoot)
            {
                auto resolved = resolveVendorRoot();
                if (!resolved)
                {
                    vendorError = std::move(resolved.error());
                    return nullptr;
                }
                resolvedVendorDir = std::move(*resolved);
            }
            else if (resolveVendorRootLegacy)
            {
                resolvedVendorDir = resolveVendorRootLegacy();
            }
            else
            {
                resolvedVendorDir.emplace();
            }
        }
        return vendorError ? nullptr : &*resolvedVendorDir;
    };
    const auto k_RecordFromAnnotations = [&](size_t unitIdx, const std::vector<BuiltinAnnotation>& anns)
    {
        if (unitIdx >= program.m_Units.size())
        {
            return;
        }
        bool markedVendor = false;
        for (const auto& a : anns)
        {
            if (a.m_Space == "link" && a.m_Name == "vendor")
            {
                markedVendor = true;
                break;
            }
        }
        std::vector<std::string_view> names;
        for (const auto& a : anns)
        {
            if (a.m_Space != "link" || a.m_Name != "library")
            {
                continue;
            }
            names.clear();
            CollectAnnotationLibraryNames(a, names);
            for (const auto k_Name : names)
            {
                if (!ValidDeclaredLinkLibrary(k_Name))
                {
                    continue;
                }
                bool isVendor = markedVendor;
                if (!isVendor)
                {
                    std::error_code ec;
                    const auto* vdir = vendorDir();
                    if (!vdir)
                    {
                        return;
                    }
                    isVendor = !vdir->empty() && Fs::is_regular_file(*vdir / k_Name / "DEPS", ec);
                }
                if (isVendor)
                {
                    AppendUnique(out.m_VendorNeeded, k_Name);
                }
                else
                {
                    AppendUnique(out.m_SystemLinks, k_Name);
                }
            }
        }
    };
    for (const auto& [k_UnitIdx, k_Fn] : cgus.m_ReachedExternFunctions)
    {
        if (k_Fn)
        {
            k_RecordFromAnnotations(k_UnitIdx, k_Fn->m_Annotations);
            if (vendorError)
            {
                return std::unexpected(std::move(*vendorError));
            }
        }
    }
    for (const auto& [k_UnitIdx, k_Gl] : cgus.m_ReachedExternGlobals)
    {
        if (k_Gl)
        {
            k_RecordFromAnnotations(k_UnitIdx, k_Gl->m_Annotations);
            if (vendorError)
            {
                return std::unexpected(std::move(*vendorError));
            }
        }
    }
    if (const auto k_FixtureEnv = TryEnvironmentValue("AGNI_INTERNAL_VENDOR_LINKS");
        k_FixtureEnv && *k_FixtureEnv && !(*k_FixtureEnv)->empty())
    {
        for (const auto& unit : program.m_Units)
        {
            AppendFixtureVendorLinks(**k_FixtureEnv, unit->m_Module.m_Name, out.m_VendorNeeded);
        }
    }
    return out;
}
} // namespace

auto TryCollectProgramLinkDemands(const Program& program, const Partition& cgus,
                                  std::expected<Fs::path, std::string> (*resolveVendorRoot)())
    -> std::expected<ProgramLinkDemands, std::string>
{
    return CollectProgramLinkDemandsImpl(program, cgus, resolveVendorRoot, nullptr);
}

auto CollectProgramLinkDemands(const Program& program, const Partition& cgus, Fs::path (*resolveVendorRoot)())
    -> ProgramLinkDemands
{
    auto result = CollectProgramLinkDemandsImpl(program, cgus, nullptr, resolveVendorRoot);
    return result ? std::move(*result) : ProgramLinkDemands{};
}

auto VendorArchiveSystemLinks(std::string_view vendorLib, std::string_view os) -> std::vector<std::string_view>
{
    if (vendorLib == "aws-lc")
    {
        if (os == "windows")
        {
            return {"advapi32"};
        }
        if (os == "linux")
        {
            return {"pthread"};
        }
    }
    else if (vendorLib == "argon2" || vendorLib == "sqlite")
    {
        if (os == "linux")
        {
            return {"pthread"};
        }
    }
    else if (vendorLib == "ngtcp2")
    {
        if (os == "windows")
        {
            return {"ws2_32"};
        }
    }
    return {};
}
} // namespace Agni
