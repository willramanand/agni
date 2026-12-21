#include "modules/SourcePlan.hpp"
#include "source/PackagePlan.hpp"

#include "diagnostics/Recovery.hpp"
#include "model/LanguageMode.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "platform/InputLimits.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni
{
auto TryParseToml(std::string_view text, std::string_view sourcePath) -> std::expected<toml::table, TomlParseError>
{
    toml::parse_result parsed = toml::parse(text, sourcePath);
    if (!parsed)
    {
        return std::unexpected(
            TomlParseError{std::string(parsed.error().description()), parsed.error().source().begin.line});
    }
    return std::move(parsed).table();
}
namespace Fs = std::filesystem;
namespace
{
auto Inside(const Fs::path& child, const Fs::path& parent) -> bool
{
    auto at = child.begin();
    for (const auto& part : parent)
    {
        if (at == child.end() || *at++ != part)
        {
            return false;
        }
    }
    return true;
}
auto Identifier(const std::string& value) -> bool
{
    if (value.empty() ||
        !((value[0] >= 'a' && value[0] <= 'z') || (value[0] >= 'A' && value[0] <= 'Z') || value[0] == '_'))
    {
        return false;
    }
    return std::all_of(value.begin(), value.end(),
                       [](char c)
                       {
                           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                  c == '_';
                       });
}
// A package name or version as it may appear in runtime panic paths: bounded printable text that
// cannot read as a path step.
auto LabelPart(const std::string& value, std::string_view extra) -> bool
{
    return !value.empty() && value.size() <= 64 && value != "." && value != ".." &&
           std::all_of(value.begin(), value.end(),
                       [&](char c)
                       {
                           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                  c == '_' || c == '-' || extra.find(c) != std::string_view::npos;
                       });
}
} // namespace
void AssignPackageLabels(SourcePlan& plan)
{
    // Only labels: text outside the safe form drops back to the identity, never fails.
    for (auto& [k_Id, package] : plan.m_Packages)
    {
        (void)k_Id;
        if (!LabelPart(package.m_Name, ""))
        {
            package.m_Name.clear();
        }
        if (!LabelPart(package.m_Version, ".+"))
        {
            package.m_Version.clear();
        }
    }
    // Runtime path prefix: the name, `name@version` when names repeat, else the identity.
    std::map<std::string, size_t> names;
    std::map<std::string, size_t> versions;
    for (const auto& [k_Id, k_Package] : plan.m_Packages)
    {
        (void)k_Id;
        ++names[k_Package.m_Name];
        ++versions[k_Package.m_Name + '@' + k_Package.m_Version];
    }
    for (auto& [k_Id, package] : plan.m_Packages)
    {
        const auto k_Both = package.m_Name + '@' + package.m_Version;
        if (!package.m_Name.empty() && names[package.m_Name] == 1)
        {
            package.m_Label = package.m_Name;
        }
        else if (!package.m_Name.empty() && !package.m_Version.empty() && versions[k_Both] == 1)
        {
            package.m_Label = k_Both;
        }
        else
        {
            package.m_Label = k_Id;
        }
    }
}
auto TryReadSourcePlan(Source& diagnostics, const Fs::path& path, const std::string* text)
    -> std::unique_ptr<SourcePlan>
{
    Source input{path.string(), {}, {}};
    const auto k_Fail = [&](const std::string& message) -> std::unique_ptr<SourcePlan>
    {
        diagnostics.m_Diagnostics.push_back({"E0005", "invalid source plan: " + message, {0, 0}, input.Locate({0, 0})});
        return nullptr;
    };
    auto read = text ? BoundedRead{BoundedRead::Status::Ok, *text} : ReadBounded(path, MetadataSizeLimit());
    if (read.m_Status == BoundedRead::Status::Ok && read.m_Text.size() > MetadataSizeLimit())
    {
        read.m_Status = BoundedRead::Status::TooLarge;
    }
    if (read.m_Status == BoundedRead::Status::TooLarge)
    {
        return k_Fail("compiler source plan exceeds " + MetadataSizeLimitText());
    }
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return k_Fail("cannot read compiler source plan " + path.string());
    }
    input.m_Text = std::move(read.m_Text);
    auto parsed = TryParseToml(input.m_Text);
    if (!parsed)
    {
        return k_Fail(parsed.error().m_Description);
    }
    auto& data = *parsed;
    for (const auto& [key, unused] : data)
    {
        (void)unused;
        if (key.str() != "schema_version" && key.str() != "entry_package" && key.str() != "packages" &&
            key.str() != "profiles")
        {
            return k_Fail("unknown source-plan field: " + std::string(key.str()));
        }
    }
    if (data["schema_version"].value<int64_t>() != 2)
    {
        return k_Fail("unsupported compiler source-plan schema; expected version 2");
    }
    auto result = std::make_unique<SourcePlan>();
    // H5.3a slice 2 (schema 2): `profiles` = the active chain (own name, then what it
    // inherits: at most one custom name over dev / release, D-H5.7); `features` /
    // `declared_features` per package. Bounded like the manifest (D-H5.5) and checked by
    // spelling; values are never echoed.
    if (data.contains("profiles"))
    {
        const auto* chain = data["profiles"].as_array();
        if (!chain || chain->empty() || chain->size() > 2 ||
            !std::all_of(chain->begin(), chain->end(),
                         [](const toml::node& name)
                         {
                             const auto* textNode = name.as_string();
                             return textNode && ValidBuildName(textNode->get());
                         }))
        {
            return k_Fail("source-plan profiles must be 1 or 2 profile names");
        }
        for (const auto& name : *chain)
        {
            result->m_Profiles.push_back(name.as_string()->get());
        }
        const auto& base = result->m_Profiles.back();
        if (base != "dev" && base != "release")
        {
            return k_Fail("source-plan profiles must end in dev or release");
        }
    }
    const auto k_Names = [&](const toml::table& table,
                             std::string_view key) -> std::expected<std::vector<std::string>, std::string>
    {
        std::vector<std::string> list;
        if (!table.contains(key))
        {
            return list;
        }
        const auto* array = table[key].as_array();
        if (!array || array->size() > k_MaxBuildFeatures)
        {
            return std::unexpected("source-plan package " + std::string(key) + " must be an array of at most " +
                                   std::to_string(k_MaxBuildFeatures) + " names");
        }
        for (const auto& item : *array)
        {
            const auto* textNode = item.as_string();
            if (!textNode || !ValidBuildName(textNode->get()))
            {
                return std::unexpected("source-plan package " + std::string(key) + " holds feature names");
            }
            list.push_back(textNode->get());
        }
        std::sort(list.begin(), list.end());
        if (std::adjacent_find(list.begin(), list.end()) != list.end())
        {
            return std::unexpected("source-plan package " + std::string(key) + " repeats a name");
        }
        return list;
    };
    result->m_Identity = Fingerprint(input.m_Text);
    result->m_EntryPackage = data["entry_package"].value_or(std::string{});
    const auto* packages = data["packages"].as_array();
    if (!packages || packages->empty())
    {
        return k_Fail("compiler source plan requires at least one package");
    }
    for (const auto& node : *packages)
    {
        const auto* table = node.as_table();
        if (!table)
        {
            return k_Fail("source-plan package must be a table");
        }
        for (const auto& [key, unused] : *table)
        {
            (void)unused;
            static const std::set<std::string_view> k_Fields = {
                "id",    "name",         "version",           "root",     "source_root",
                "entry", "dependencies", "declared_features", "features", "language"};
            if (!k_Fields.contains(key.str()))
            {
                return k_Fail("unknown compiler package field: " + std::string(key.str()));
            }
            if (key.str() == "features" || key.str() == "declared_features")
            {
                continue; // checked by `names`
            }
            if (key.str() == "dependencies" ? !unused.is_table() : !unused.is_string())
            {
                return k_Fail("incorrect compiler package field type: " + std::string(key.str()));
            }
        }
        const auto k_Id = (*table)["id"].value_or(std::string{});
        if (k_Id == "std")
        {
            return k_Fail("compiler package identity 'std' is reserved");
        }
        if (!Identifier(k_Id) || result->m_Packages.contains(k_Id))
        {
            return k_Fail("duplicate or invalid compiler package identity: " + k_Id);
        }
        const auto k_Root = (*table)["root"].value_or(std::string{});
        std::error_code ec;
        if (k_Root.empty() || !Fs::is_directory(k_Root, ec) || ec)
        {
            return k_Fail("compiler package root is unavailable: " + k_Root);
        }
        CompilerPackage package;
        auto declaredFeatures = k_Names(*table, "declared_features");
        if (!declaredFeatures)
        {
            return k_Fail(declaredFeatures.error());
        }
        auto features = k_Names(*table, "features");
        if (!features)
        {
            return k_Fail(features.error());
        }
        package.m_DeclaredFeatures = std::move(*declaredFeatures);
        package.m_Features = std::move(*features);
        if (!std::includes(package.m_DeclaredFeatures.begin(), package.m_DeclaredFeatures.end(),
                           package.m_Features.begin(), package.m_Features.end()))
        {
            return k_Fail("source-plan package enables an undeclared feature");
        }
        package.m_Name = (*table)["name"].value_or(std::string{});
        package.m_Version = (*table)["version"].value_or(std::string{});
        package.m_Language = (*table)["language"].value_or(std::string{});
        if (!package.m_Language.empty() && !ParseLanguageMode(package.m_Language))
        {
            return k_Fail("source-plan package language must be \"legacy\" or \"2026\": " + package.m_Language);
        }
        package.m_Root = Fs::canonical(k_Root, ec);
        if (ec)
        {
            return k_Fail("compiler package root is unavailable: " + k_Root);
        }
        const auto k_SourceRoot = (*table)["source_root"].value_or(std::string{"src"});
        const auto k_Entry = (*table)["entry"].value_or(std::string{});
        const auto k_EntryExt = Fs::path(k_Entry).extension();
        if (!k_Entry.empty() && k_EntryExt != ".agni")
        {
            return k_Fail("resolved entry sources must use .agni");
        }
        if (Fs::path(k_SourceRoot).is_absolute() || Fs::path(k_Entry).is_absolute())
        {
            return k_Fail("source_root and entry must be relative to the package root");
        }
        package.m_SourceRoot = Fs::weakly_canonical(package.m_Root / k_SourceRoot, ec);
        if (ec || !Inside(package.m_SourceRoot, package.m_Root))
        {
            return k_Fail("source root escapes its declared package");
        }
        if (!k_Entry.empty())
        {
            package.m_Entry = Fs::weakly_canonical(package.m_Root / k_Entry, ec);
            if (ec || !Inside(package.m_Entry, package.m_Root))
            {
                return k_Fail("entry escapes its declared package");
            }
        }
        if (const auto* dependencies = (*table)["dependencies"].as_table())
        {
            for (const auto& [alias, target] : *dependencies)
            {
                if (alias.str() == "std")
                {
                    return k_Fail("dependency alias 'std' is reserved");
                }
                auto selected = target.value<std::string>();
                if (!Identifier(std::string{alias.str()}) || !selected)
                {
                    return k_Fail("source-plan dependency aliases require package identities");
                }
                package.m_Dependencies.emplace(alias.str(), *selected);
            }
        }
        result->m_Packages.emplace(k_Id, package);
    }
    if (!result->m_Packages.contains(result->m_EntryPackage))
    {
        return k_Fail("source plan does not define its entry package");
    }
    AssignPackageLabels(*result);
    for (const auto& [k_Id, k_Package] : result->m_Packages)
    {
        (void)k_Id;
        for (const auto& [k_Alias, k_Target] : k_Package.m_Dependencies)
        {
            (void)k_Alias;
            if (!result->m_Packages.contains(k_Target))
            {
                return k_Fail("source plan refers to an unknown package: " + k_Target);
            }
        }
    }
    return result;
}
auto ReadSourcePlan(Source& diagnostics, const Fs::path& path, const std::string* text) -> std::unique_ptr<SourcePlan>
{
    auto result = TryReadSourcePlan(diagnostics, path, text);
    if (!result)
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return result;
}
} // namespace Agni
