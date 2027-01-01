#include "LintPolicy.hpp"

#include "format/Formatter.hpp"
#include "platform/Files.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "TomlInclude.hpp"

#include <algorithm>
#include <cstdlib>
#include <expected>
#include <optional>
#include <sstream>
#include <system_error>

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
struct Rule
{
    std::string_view m_Code, m_Name, m_Description;
    LintLevel m_Recommended, m_Strict;
    LintLevel m_FirstParty = m_Strict;
};
constexpr Rule k_Rules[] = {
    {"W0922", "import.unused", "Unused explicit imports", LintLevel::Warn, LintLevel::Error},
    {"W0938", "discard.needless", "Unnecessary discard", LintLevel::Warn, LintLevel::Error},
    {"W0939", "move.redundant-return", "Unnecessary return move", LintLevel::Warn, LintLevel::Error},
    {"W0940", "recursion.direct", "Resolved calls to the enclosing function", LintLevel::Off, LintLevel::Off},
    {"W0941", "unsafe.explicit-block", "Explicit unsafe blocks", LintLevel::Off, LintLevel::Off},
    {"W0921", "redundant_conversion", "Redundant cast in a conversion context", LintLevel::Warn, LintLevel::Warn},
    {"W0927", "unused_private_declaration", "Private declaration with no reference outside its definition",
     LintLevel::Warn, LintLevel::Warn},
    {"W0928", "unexplained_error_discard", "Discarded result error without an explanation", LintLevel::Warn,
     LintLevel::Warn},
#define AGNI_IDIOM(enumName, name, code, severity, description)                                                        \
    {#code, #name, description, LintLevel::severity, LintLevel::severity},
#include "lint_idioms.def"
#undef AGNI_IDIOM
#define AGNI_IDIOM(enumName, name, code, severity, description)                                                        \
    {#code, #name, description, LintLevel::Off, LintLevel::Off, LintLevel::severity},
#include "lint_quality.def"
#undef AGNI_IDIOM
};
static_assert(std::size(k_Rules) == std::tuple_size_v<decltype(LintPolicy::m_Settings)>);
constexpr std::string_view k_Levels[] = {"off", "info", "warn", "error", "forbid"};
auto IndexOf(std::string_view rule) noexcept -> std::optional<size_t>
{
    for (size_t i = 0; i < std::size(k_Rules); ++i)
    {
        if (k_Rules[i].m_Name == rule)
        {
            return i;
        }
    }
    return std::nullopt;
}
} // namespace
auto IsLintRule(std::string_view name) -> bool
{
    return std::any_of(std::begin(k_Rules), std::end(k_Rules),
                       [&](const Rule& rule)
                       {
                           return rule.m_Name == name;
                       });
}
auto LintRuleName(std::string_view code) -> std::string_view
{
    for (const auto& rule : k_Rules)
    {
        if (rule.m_Code == code)
        {
            return rule.m_Name;
        }
    }
    return {};
}
auto LintPolicy::Level(std::string_view rule) const -> LintLevel
{
    const auto k_Index = IndexOf(rule);
    if (!k_Index)
    {
        std::abort();
    }
    return m_Settings[*k_Index].m_Level;
}
auto LintPolicy::Origin(std::string_view rule) const -> std::string
{
    const auto k_Index = IndexOf(rule);
    if (!k_Index)
    {
        std::abort();
    }
    return m_Settings[*k_Index].m_Origin;
}

namespace
{
constexpr auto ProfileName(LintProfile profile) -> std::string_view
{
    switch (profile)
    {
    case LintProfile::Strict:
        return "strict";
    case LintProfile::FirstParty:
        return "first-party";
    case LintProfile::Recommended:
        return "recommended";
    }
    return {};
}
constexpr auto k_PolicyFile = "agni-lint.toml";
auto ReadSettings(const Fs::path& path, size_t limit = 65536) -> std::expected<toml::table, std::string>
{
    const auto k_Data = ReadBounded(path, limit);
    if (k_Data.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected(path.string() + (k_Data.m_Status == BoundedRead::Status::TooLarge
                                                    ? ": configuration exceeds " + std::to_string(limit) + " bytes"
                                                    : ": cannot read configuration"));
    }
    auto parsed = TryParseToml(k_Data.m_Text, path.string());
    if (!parsed)
    {
        return std::unexpected(path.string() + ":" + std::to_string(parsed.error().m_Line) + ": " +
                               parsed.error().m_Description);
    }
    return std::move(*parsed);
}
auto ExistsConfig(const Fs::path& path) -> std::expected<bool, std::string>
{
    std::error_code ec;
    const auto k_Type = Fs::symlink_status(path, ec);
    if (k_Type.type() == Fs::file_type::not_found || ec == std::errc::no_such_file_or_directory ||
        ec == std::errc::not_a_directory)
    {
        return false;
    }
    if (ec)
    {
        return std::unexpected(path.string() + ": " + ec.message());
    }
    if (!Fs::exists(k_Type))
    {
        return false;
    }
    if (!Fs::is_regular_file(k_Type))
    {
        return std::unexpected(path.string() + ": expected a regular file");
    }
    return true;
}
// Standalone files have no project graph. Select the nearest manifest first, then only
// a workspace that actually lists that package. Never traverse dependency edges.
struct Scope
{
    Fs::path m_Root, m_Member;
};
auto DiscoverScope(Fs::path dir) -> std::expected<Scope, std::string>
{
    Fs::path standalone;
    for (;;)
    {
        std::error_code ec;
        if (Fs::is_regular_file(dir / "agni.toml", ec))
        {
            break;
        }
        if (standalone.empty())
        {
            const auto k_HasConfig = ExistsConfig(dir / k_PolicyFile);
            if (!k_HasConfig)
            {
                return std::unexpected(k_HasConfig.error());
            }
            if (*k_HasConfig)
            {
                standalone = dir;
            }
        }
        if (dir == dir.parent_path())
        {
            return Scope{standalone, standalone};
        }
        dir = dir.parent_path();
    }
    for (auto parent = dir.parent_path(); parent != parent.parent_path(); parent = parent.parent_path())
    {
        const auto k_Manifest = parent / "agni.toml";
        std::error_code ec;
        if (!Fs::is_regular_file(k_Manifest, ec))
        {
            continue;
        }
        const auto k_Table = ReadSettings(k_Manifest, size_t{1024} * 1024);
        if (!k_Table)
        {
            return std::unexpected(k_Table.error());
        }
        if (!k_Table->contains("workspace"))
        {
            continue;
        }
        const auto* members = (*k_Table)["workspace"]["members"].as_array();
        if (!members)
        {
            return std::unexpected(k_Manifest.string() + ": invalid workspace members");
        }
        for (const auto& item : *members)
        {
            const auto k_Name = item.value<std::string>();
            if (k_Name)
            {
                std::error_code canonEc;
                const auto k_MemberPath = Fs::weakly_canonical(parent / *k_Name, canonEc);
                if (!canonEc && k_MemberPath == dir)
                {
                    return Scope{parent, dir};
                }
            }
        }
        break;
    }
    return Scope{dir, dir};
}
// TOML already rejects duplicate keys. The bounded list is consumed in order,
// with no associative lookups or per-node allocations when moving layers.
using Settings = std::vector<std::pair<size_t, LintPolicy::Setting>>;
struct Override
{
    std::vector<std::string> m_Paths;
    Settings m_Changes;
};
struct Layer
{
    Fs::path m_Directory;
    std::optional<LintProfile> m_Profile;
    Settings m_Settings;
    std::vector<Override> m_Overrides;
    std::vector<std::string> m_Generated;
};
auto Where(const Fs::path& file, const toml::node& node) -> std::string
{
    return file.string() + ":" + std::to_string(node.source().begin.line);
}
auto ParseRules(const Fs::path& path, const toml::node& node) -> std::expected<Settings, std::string>
{
    Settings result;
    if (!node.is_table())
    {
        return std::unexpected(Where(path, node) + ": expected a rules table");
    }
    for (const auto& [key, value] : *node.as_table())
    {
        const auto k_Location = Where(path, value);
        const auto k_Index = IndexOf(key.str());
        if (!k_Index)
        {
            return std::unexpected(k_Location + ": unknown lint rule '" + std::string(key.str()) + "'");
        }
        const auto k_Text = value.value<std::string>();
        auto level = std::find(std::begin(k_Levels), std::end(k_Levels), k_Text.value_or(""));
        if (level == std::end(k_Levels))
        {
            return std::unexpected(k_Location + ": invalid level for '" + std::string(key.str()) +
                                   "', expected off, info, warn, error or forbid");
        }
        result.emplace_back(*k_Index,
                            LintPolicy::Setting{static_cast<LintLevel>(level - std::begin(k_Levels)), k_Location});
    }
    std::ranges::sort(result, {}, &Settings::value_type::first);
    return result;
}
auto ParsePaths(const Fs::path& file, const toml::node& node, bool generated)
    -> std::expected<std::vector<std::string>, std::string>
{
    const auto* array = node.as_array();
    if (!array || array->empty() || array->size() > 128)
    {
        return std::unexpected(Where(file, node) + ": expected 1 to 128 paths");
    }
    std::vector<std::string> result;
    for (const auto& item : *array)
    {
        const auto k_Text = item.value<std::string>().value_or("");
        const auto k_Star = k_Text.find('*');
        const bool k_Subtree = !generated && k_Text.ends_with("/**") && k_Star == k_Text.size() - 2;
        const auto k_Base = k_Subtree ? k_Text.substr(0, k_Text.size() - 3) : k_Text;
        const auto k_Path = Fs::path(k_Base);
        if (k_Base.empty() || k_Base.ends_with('/') || k_Text.size() > 512 || k_Path.has_root_path() ||
            k_Text.find_first_of("\\:[]?") != std::string::npos || k_Text.find('\0') != std::string::npos ||
            k_Path.lexically_normal().generic_string() != k_Base || *k_Path.begin() == ".." || k_Base == "." ||
            (!k_Subtree && (k_Star != std::string::npos || k_Path.extension() != ".agni")) ||
            std::find(result.begin(), result.end(), k_Text) != result.end())
        {
            return std::unexpected(Where(file, item) + ": invalid or duplicate relative path '" + k_Text + "'");
        }
        result.push_back(k_Text);
    }
    return result;
}
auto ReadLayer(const Fs::path& directory) -> std::expected<Layer, std::string>
{
    Layer layer;
    layer.m_Directory = directory;
    const auto k_Path = directory / k_PolicyFile;
    const auto k_Table = ReadSettings(k_Path);
    if (!k_Table)
    {
        return std::unexpected(k_Table.error());
    }
    for (const auto& [key, value] : *k_Table)
    {
        if (key.str() == "profile")
        {
            const auto k_Text = value.value<std::string>();
            if (k_Text == "first-party")
            {
                layer.m_Profile = LintProfile::FirstParty;
            }
            else if (k_Text == "strict")
            {
                layer.m_Profile = LintProfile::Strict;
            }
            else if (k_Text == "recommended")
            {
                layer.m_Profile = LintProfile::Recommended;
            }
            else
            {
                return std::unexpected(Where(k_Path, value) + ": profile must be recommended, strict or first-party");
            }
        }
        else if (key.str() == "rules")
        {
            auto parsed = ParseRules(k_Path, value);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            layer.m_Settings = std::move(*parsed);
        }
        else if (key.str() == "generated")
        {
            auto parsed = ParsePaths(k_Path, value, true);
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }
            layer.m_Generated = std::move(*parsed);
        }
        else if (key.str() == "overrides")
        {
            const auto* overrides = value.as_array();
            if (!overrides || overrides->empty() || overrides->size() > 64)
            {
                return std::unexpected(Where(k_Path, value) + ": expected 1 to 64 overrides");
            }
            for (const auto& entry : *overrides)
            {
                const auto* row = entry.as_table();
                if (!row || row->size() != 2 || !row->contains("files") || !row->contains("rules"))
                {
                    return std::unexpected(Where(k_Path, entry) + ": override needs only files and rules");
                }
                auto paths = ParsePaths(k_Path, *row->get("files"), false);
                if (!paths)
                {
                    return std::unexpected(paths.error());
                }
                auto rulesParsed = ParseRules(k_Path, *row->get("rules"));
                if (!rulesParsed)
                {
                    return std::unexpected(rulesParsed.error());
                }
                layer.m_Overrides.push_back({std::move(*paths), std::move(*rulesParsed)});
            }
        }
        else
        {
            return std::unexpected(Where(k_Path, value) + ": unknown lint setting '" + std::string(key.str()) + "'");
        }
    }
    return layer;
}
auto ApplySettings(LintPolicy& policy, const Settings& changes) -> std::expected<void, std::string>
{
    for (const auto& [k_Index, k_Change] : changes)
    {
        auto& current = policy.m_Settings[k_Index];
        if (current.m_Level == LintLevel::Forbid)
        {
            if (k_Change.m_Level != LintLevel::Forbid)
            {
                return std::unexpected(k_Change.m_Origin + ": cannot weaken '" + std::string(k_Rules[k_Index].m_Name) +
                                       "' forbidden at " + current.m_Origin);
            }
        }
        else
        {
            current = k_Change;
        }
    }
    return {};
}
auto Matches(std::string_view relative, std::string_view pattern) -> bool
{
    return pattern.ends_with("/**") ? relative.starts_with(pattern.substr(0, pattern.size() - 2)) : relative == pattern;
}
// Validate the entire configuration, even for files absent from this target. Bounds on
// the total number of patterns keep overlap checks independent of the number of sources.
auto ValidateLocks(const Scope& scope, const std::vector<Layer>& layers) -> std::expected<void, std::string>
{
    struct Lock
    {
        std::string m_Pattern, m_Origin;
    };
    std::array<std::vector<Lock>, std::size(k_Rules)> locks;
    const auto k_Inspect = [&](const Settings& settings, const std::string& pattern) -> std::expected<void, std::string>
    {
        for (const auto& [k_Index, k_Setting] : settings)
        {
            if (k_Setting.m_Level == LintLevel::Forbid)
            {
                locks[k_Index].push_back({pattern, k_Setting.m_Origin});
                continue;
            }
            for (const auto& lock : locks[k_Index])
            {
                if (lock.m_Pattern.empty() || Matches(pattern, lock.m_Pattern) || Matches(lock.m_Pattern, pattern))
                {
                    return std::unexpected(k_Setting.m_Origin + ": cannot weaken '" +
                                           std::string(k_Rules[k_Index].m_Name) + "' forbidden at " + lock.m_Origin);
                }
            }
        }
        return {};
    };
    const auto k_LayerPrefix = [&](const Layer& layer) -> std::string
    {
        return layer.m_Directory == scope.m_Root
                   ? ""
                   : layer.m_Directory.lexically_relative(scope.m_Root).generic_string() + "/";
    };
    for (const auto& layer : layers)
    {
        const std::string k_Prefix = k_LayerPrefix(layer);
        const std::string k_Pattern = k_Prefix.empty() ? "" : k_Prefix + "**";
        if (const auto k_Ok = k_Inspect(layer.m_Settings, k_Pattern); !k_Ok)
        {
            return k_Ok;
        }
    }
    for (const auto& layer : layers)
    {
        size_t count = 0;
        const std::string k_Prefix = k_LayerPrefix(layer);
        for (const auto& row : layer.m_Overrides)
        {
            count += row.m_Paths.size();
            if (count > 128)
            {
                return std::unexpected((layer.m_Directory / k_PolicyFile).string() +
                                       ": expected at most 128 override paths");
            }
            for (const auto& path : row.m_Paths)
            {
                if (const auto k_Ok = k_Inspect(row.m_Changes, k_Prefix + path); !k_Ok)
                {
                    return k_Ok;
                }
            }
        }
    }
    return {};
}
auto MakeDefaultPolicy() -> LintPolicy
{
    LintPolicy policy;
    const std::string k_Profile = "recommended (default)";
    for (size_t i = 0; i < std::size(k_Rules); ++i)
    {
        policy.m_Settings[i] = {k_Rules[i].m_Recommended, k_Profile};
    }
    return policy;
}
auto Effective(const Scope& scope, const std::vector<Layer>& layers, const Fs::path& file)
    -> std::expected<LintPolicy, std::string>
{
    LintPolicy policy;
    policy.m_Root = scope.m_Root;
    policy.m_Member = scope.m_Member;
    policy.m_Configured = !layers.empty();
    std::string profile = "recommended (default)";
    for (const auto& layer : layers)
    {
        if (layer.m_Profile)
        {
            if (layer.m_Directory != scope.m_Root && layers.front().m_Directory == scope.m_Root)
            {
                if (*layer.m_Profile == policy.m_Profile)
                {
                    continue;
                }
                return std::unexpected((layer.m_Directory / k_PolicyFile).string() + ": profile already selected at " +
                                       (scope.m_Root / k_PolicyFile).string());
            }
            policy.m_Profile = *layer.m_Profile;
            profile =
                (layer.m_Directory / k_PolicyFile).string() + " (" + std::string(ProfileName(policy.m_Profile)) + ")";
        }
    }
    for (size_t i = 0; i < std::size(k_Rules); ++i)
    {
        const auto& rule = k_Rules[i];
        const auto k_Level = policy.m_Profile == LintProfile::FirstParty ? rule.m_FirstParty
                             : policy.m_Profile == LintProfile::Strict   ? rule.m_Strict
                                                                         : rule.m_Recommended;
        policy.m_Settings[i] = {k_Level, profile};
    }
    for (const auto& layer : layers)
    {
        if (const auto k_Applied = ApplySettings(policy, layer.m_Settings); !k_Applied)
        {
            return std::unexpected(k_Applied.error());
        }
    }
    for (const auto& layer : layers)
    {
        const auto k_Relative = file.lexically_relative(layer.m_Directory).generic_string();
        for (const auto& name : layer.m_Generated)
        {
            if (name == k_Relative)
            {
                policy.m_Generated = true;
            }
        }
        for (const auto& row : layer.m_Overrides)
        {
            const bool k_Hit = std::any_of(row.m_Paths.begin(), row.m_Paths.end(),
                                           [&](const auto& path)
                                           {
                                               return Matches(k_Relative, path);
                                           });
            if (k_Hit)
            {
                if (const auto k_Applied = ApplySettings(policy, row.m_Changes); !k_Applied)
                {
                    return std::unexpected(k_Applied.error());
                }
            }
        }
    }
    return policy;
}
} // namespace

struct LintResolver::State
{
    Fs::path m_Owner;
    std::string m_OwnerError;
    std::string m_GeneratedTree, m_NestedTree;
    std::map<Fs::path, Scope> m_Scopes;
    std::map<Fs::path, std::vector<Layer>> m_Layers;
    std::map<Fs::path, LintPolicy> m_Policies;
    LintPolicy m_Defaults = MakeDefaultPolicy();
    LintPolicy m_Synthetic = []
    {
        auto p = MakeDefaultPolicy();
        p.m_Generated = true;
        return p;
    }();
};
LintResolver::LintResolver(const Fs::path& packageRoot, std::string_view generatedTree)
    : m_State(std::make_shared<State>())
{
    if (!generatedTree.empty())
    {
        m_State->m_GeneratedTree = generatedTree;
        m_State->m_NestedTree = "/" + m_State->m_GeneratedTree;
    }
    if (!packageRoot.empty())
    {
        std::error_code ec;
        const auto k_Abs = Fs::absolute(packageRoot, ec);
        if (ec)
        {
            m_State->m_OwnerError = packageRoot.string() + ": " + ec.message();
            return;
        }
        const auto k_Canon = Fs::weakly_canonical(k_Abs, ec);
        if (ec)
        {
            m_State->m_OwnerError = packageRoot.string() + ": " + ec.message();
            return;
        }
        m_State->m_Owner = k_Canon;
    }
}
auto LintResolver::TryResolve(const Fs::path& file) -> std::expected<const LintPolicy*, std::string>
{
    if (!m_State->m_OwnerError.empty())
    {
        return std::unexpected(m_State->m_OwnerError);
    }
    const auto k_Name = file.generic_string();
    if (k_Name.empty() || k_Name.front() == '<' || file.string().find("://") != std::string::npos ||
        (!m_State->m_GeneratedTree.empty() &&
         (k_Name.starts_with(m_State->m_GeneratedTree) || k_Name.find(m_State->m_NestedTree) != std::string::npos)))
    {
        return &m_State->m_Synthetic;
    }
    std::error_code ec;
    const auto k_Abs = Fs::absolute(file, ec);
    if (ec)
    {
        return std::unexpected(file.string() + ": " + ec.message());
    }
    const auto k_Full = Fs::weakly_canonical(k_Abs, ec);
    if (ec)
    {
        return std::unexpected(file.string() + ": " + ec.message());
    }
    // A nested manifest cannot detach a checked module from its selected package.
    auto [pos, fresh] =
        m_State->m_Scopes.try_emplace(m_State->m_Owner.empty() ? k_Full.parent_path() : m_State->m_Owner);
    if (fresh)
    {
        auto discovered = DiscoverScope(pos->first);
        if (!discovered)
        {
            m_State->m_Scopes.erase(pos);
            return std::unexpected(discovered.error());
        }
        pos->second = std::move(*discovered);
    }
    const auto& scope = pos->second;
    if (scope.m_Root.empty())
    {
        return &m_State->m_Defaults;
    }
    auto [entry, load] = m_State->m_Layers.try_emplace(scope.m_Member);
    auto& layers = entry->second;
    if (load)
    {
        const auto k_RootExists = ExistsConfig(scope.m_Root / k_PolicyFile);
        if (!k_RootExists)
        {
            m_State->m_Layers.erase(entry);
            return std::unexpected(k_RootExists.error());
        }
        if (*k_RootExists)
        {
            auto rootLayer = ReadLayer(scope.m_Root);
            if (!rootLayer)
            {
                m_State->m_Layers.erase(entry);
                return std::unexpected(rootLayer.error());
            }
            layers.push_back(std::move(*rootLayer));
        }
        if (scope.m_Member != scope.m_Root)
        {
            const auto k_MemberExists = ExistsConfig(scope.m_Member / k_PolicyFile);
            if (!k_MemberExists)
            {
                m_State->m_Layers.erase(entry);
                return std::unexpected(k_MemberExists.error());
            }
            if (*k_MemberExists)
            {
                auto memberLayer = ReadLayer(scope.m_Member);
                if (!memberLayer)
                {
                    m_State->m_Layers.erase(entry);
                    return std::unexpected(memberLayer.error());
                }
                layers.push_back(std::move(*memberLayer));
            }
        }
        if (const auto k_Locked = ValidateLocks(scope, layers); !k_Locked)
        {
            m_State->m_Layers.erase(entry);
            return std::unexpected(k_Locked.error());
        }
    }
    if (layers.empty())
    {
        auto computed = Effective(scope, layers, k_Full);
        if (!computed)
        {
            return std::unexpected(computed.error());
        }
        return &m_State->m_Policies.try_emplace(scope.m_Member, std::move(*computed)).first->second;
    }
    const bool k_ByFile = std::any_of(layers.begin(), layers.end(),
                                      [](const auto& layer)
                                      {
                                          return !layer.m_Overrides.empty() || !layer.m_Generated.empty();
                                      });
    const auto k_Key = k_ByFile ? k_Full : scope.m_Member;
    if (auto const k_Cached = m_State->m_Policies.find(k_Key); k_Cached != m_State->m_Policies.end())
    {
        return &k_Cached->second;
    }
    auto computed = Effective(scope, layers, k_Full);
    if (!computed)
    {
        return std::unexpected(computed.error());
    }
    return &m_State->m_Policies.emplace(k_Key, std::move(*computed)).first->second;
}
void CheckLintFormat(const Source& source, const LintPolicy& policy, std::vector<Diagnostic>& out)
{
    if (!policy.m_Configured || policy.m_Generated)
    {
        return;
    }
    const auto k_Report = [&](std::string message)
    {
        Diagnostic diagnostic{"F0002", std::move(message), {0, 0}, source.Locate({0, 0})};
        diagnostic.m_LintLevel = LintLevel::Error;
        out.push_back(std::move(diagnostic));
    };
    const auto k_Config = ReadFormatConfiguration(source.m_Path);
    if (!k_Config)
    {
        k_Report(k_Config.error().m_Message);
        return;
    }
    const auto k_Root = policy.m_Root / "agni-fmt.toml";
    std::error_code ec;
    if (Fs::is_regular_file(k_Root, ec))
    {
        std::error_code eqEc;
        const bool k_Same = !k_Config->m_Path.empty() && Fs::equivalent(k_Root, k_Config->m_Path, eqEc) && !eqEc;
        if (!k_Same)
        {
            k_Report("formatter settings conflict with " + k_Root.string() + ": " + k_Config->m_Path.string());
            return;
        }
    }
    Source copy{source.m_Path, source.m_Text, {}};
    const auto k_Formatted = FormatSource(copy, k_Config->m_Options);
    if (!k_Formatted)
    {
        if (k_Formatted.error().m_Code == "FMT0003")
        {
            k_Report("cannot safely format this source. Run agni fmt --check to inspect the diagnostics");
        }
        else
        {
            k_Report(k_Formatted.error().m_Message);
        }
        return;
    }
    if (*k_Formatted != source.m_Text)
    {
        k_Report("formatting differs. Run agni fmt \"" + source.m_Path + "\" and review the changes");
    }
}
auto DescribeLintPolicy(const LintPolicy& policy, const Fs::path& file, bool json)
    -> std::expected<std::string, std::string>
{
    std::ostringstream out;
    const auto k_Config = ReadFormatConfiguration(file);
    if (!k_Config)
    {
        return std::unexpected(k_Config.error().m_Message);
    }
    const auto k_Formatter = k_Config->m_Path;
    const std::string k_Profile(ProfileName(policy.m_Profile));
    if (json)
    {
        out << "{\"profile\":" << Agni::Support::JsonString(k_Profile)
            << ",\"build_checks\":" << (policy.BuildChecks() ? "true" : "false")
            << ",\"generated\":" << (policy.m_Generated ? "true" : "false")
            << ",\"file\":" << Agni::Support::JsonString(file.generic_string())
            << ",\"root\":" << Agni::Support::JsonString(policy.m_Root.generic_string())
            << ",\"member\":" << Agni::Support::JsonString(policy.m_Member.generic_string()) << ",\"formatter\":"
            << (k_Formatter.empty() ? "null" : Agni::Support::JsonString(k_Formatter.generic_string()))
            << ",\"rules\":{";
    }
    else
    {
        out << "Profile " << k_Profile << "\nBuild checks " << (policy.BuildChecks() ? "on" : "off") << "\nSource "
            << file.generic_string() << (policy.m_Generated ? " (generated)" : "") << "\nFormatter "
            << (k_Formatter.empty() ? "defaults" : k_Formatter.generic_string()) << '\n';
    }
    for (size_t i = 0; i < std::size(k_Rules); ++i)
    {
        const auto& setting = policy.m_Settings[i];
        const auto k_Level = k_Levels[static_cast<size_t>(setting.m_Level)];
        if (json)
        {
            out << (i ? "," : "") << Agni::Support::JsonString(k_Rules[i].m_Name) << ":{\"code\":\""
                << k_Rules[i].m_Code << "\",\"level\":\"" << k_Level
                << "\",\"locked\":" << (setting.m_Level == LintLevel::Forbid ? "true" : "false")
                << ",\"origin\":" << Agni::Support::JsonString(setting.m_Origin) << '}';
        }
        else
        {
            out << k_Rules[i].m_Name << " (" << k_Rules[i].m_Code << ") " << k_Level << "  " << setting.m_Origin << "  "
                << k_Rules[i].m_Description << '\n';
        }
    }
    if (json)
    {
        out << "}}\n";
    }
    return out.str();
}
} // namespace Agni
