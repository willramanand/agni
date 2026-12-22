#include "query/LanguageSelect.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "model/LanguageMode.hpp"
#include "package/Discovery.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

namespace Agni::Query
{
namespace
{

namespace Fs = std::filesystem;

auto ParseStrictMode(std::string_view text) noexcept -> std::optional<LanguageMode>
{
    if (text == "2026")
    {
        return LanguageMode::Beta2026;
    }
    if (text == "legacy")
    {
        return LanguageMode::Legacy;
    }
    return std::nullopt;
}

auto RelativePosixManifestPath(const Fs::path& path) -> std::string
{
    const auto k_NormalizeSlash = [](std::string s) -> std::string
    {
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    };
    const auto k_IsHostAbsolute = [](const Fs::path& p) -> bool
    {
        return p.is_absolute() || p.has_root_name() || p.has_root_directory();
    };

    std::error_code ec;
    const Fs::path k_Cwd = Fs::current_path(ec);
    if (!ec && !k_Cwd.empty())
    {
        const Fs::path k_NormBase = Fs::weakly_canonical(k_Cwd, ec);
        if (!ec)
        {
            ec.clear();
            const Fs::path k_NormPath = Fs::weakly_canonical(path, ec);
            if (!ec)
            {
                std::error_code relEc;
                const Fs::path k_Rel = Fs::relative(k_NormPath, k_NormBase, relEc);
                if (!relEc && !k_Rel.empty() && !k_IsHostAbsolute(k_Rel))
                {
                    return k_NormalizeSlash(k_Rel.generic_string());
                }
            }
        }
    }
    const Fs::path k_Normal = path.lexically_normal();
    if (!k_Normal.empty() && !k_IsHostAbsolute(k_Normal))
    {
        return k_NormalizeSlash(k_Normal.generic_string());
    }
    const Fs::path k_Name = path.filename();
    return k_Name.empty() ? std::string("agni.toml") : k_NormalizeSlash(k_Name.generic_string());
}

enum class ManifestLanguageStatus
{
    Absent,
    Found,
    InvalidFile,
    InvalidLanguage,
};

struct ManifestLanguageRead
{
    ManifestLanguageStatus m_Status = ManifestLanguageStatus::Absent;
    LanguageMode m_Mode = LanguageMode::Beta2026;
    std::string m_Error;
};

auto ReadManifestLanguageReadOnly(const Fs::path& manifestFile) -> ManifestLanguageRead
{
    const BoundedRead k_Read = ReadBounded(manifestFile, MetadataSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return ManifestLanguageRead{
            .m_Status = ManifestLanguageStatus::InvalidFile,
            .m_Mode = LanguageMode::Beta2026,
            .m_Error = "cannot read manifest: " + manifestFile.generic_string(),
        };
    }

    const auto k_Parsed = TryParseToml(k_Read.m_Text, manifestFile.generic_string());
    if (!k_Parsed)
    {
        return ManifestLanguageRead{
            .m_Status = ManifestLanguageStatus::InvalidFile,
            .m_Mode = LanguageMode::Beta2026,
            .m_Error =
                "invalid TOML in manifest " + manifestFile.generic_string() + ": " + k_Parsed.error().m_Description,
        };
    }

    const auto* package = (*k_Parsed)["package"].as_table();
    if (package == nullptr || !package->contains("language"))
    {
        return ManifestLanguageRead{
            .m_Status = ManifestLanguageStatus::Absent,
            .m_Mode = LanguageMode::Beta2026,
            .m_Error = {},
        };
    }

    const auto* language = (*package)["language"].as_string();
    const auto k_Mode = language != nullptr ? ParseStrictMode(language->get()) : std::nullopt;
    if (!k_Mode.has_value())
    {
        return ManifestLanguageRead{
            .m_Status = ManifestLanguageStatus::InvalidLanguage,
            .m_Mode = LanguageMode::Beta2026,
            .m_Error = "[package] language must be \"2026\" or \"legacy\"",
        };
    }

    return ManifestLanguageRead{
        .m_Status = ManifestLanguageStatus::Found,
        .m_Mode = *k_Mode,
        .m_Error = {},
    };
}

auto FindAncestorManifest(const Fs::path& startDir) -> std::optional<Fs::path>
{
    std::error_code ec;
    Fs::path current = Fs::absolute(startDir, ec);
    if (ec)
    {
        current = startDir;
    }
    current = current.lexically_normal();

    for (;;)
    {
        if (auto found = Project::FindManifestFile(current))
        {
            return found;
        }
        const Fs::path k_Parent = current.parent_path();
        if (k_Parent == current || k_Parent.empty())
        {
            return std::nullopt;
        }
        current = k_Parent;
    }
}

auto KnownTargetsText() -> std::string
{
    std::string out;
    for (const auto& description : TargetDescriptions())
    {
        if (description.m_Name == nullptr)
        {
            continue;
        }
        if (!out.empty())
        {
            out.append(", ");
        }
        out.append(description.m_Name);
    }
    return out;
}

} // namespace

auto ResolveModeAndTarget(std::optional<std::string_view> cliLanguage, std::optional<std::string_view> cliTarget,
                          std::optional<std::string_view> cliManifestPath) -> ModeSelection
{
    ModeSelection result;

    if (cliTarget.has_value())
    {
        const TargetDescription* const k_Target = FindTarget(*cliTarget);
        if (k_Target == nullptr || k_Target->m_Name == nullptr)
        {
            result.m_Error = "unknown target; supported targets are " + KnownTargetsText();
            return result;
        }
        result.m_Target = k_Target->m_Name;
    }
    else
    {
        const TargetDescription& host = HostTarget();
        result.m_Target = host.m_Name != nullptr ? std::string(host.m_Name) : std::string{};
    }

    std::optional<LanguageMode> parsedCliLanguage;
    if (cliLanguage.has_value())
    {
        parsedCliLanguage = ParseStrictMode(*cliLanguage);
        if (!parsedCliLanguage.has_value())
        {
            result.m_Error = "invalid language mode; expected \"2026\" or \"legacy\"";
            return result;
        }
    }

    if (cliManifestPath.has_value())
    {
        Fs::path candidate{*cliManifestPath};
        std::error_code ec;
        if (Fs::is_directory(candidate, ec) && !ec)
        {
            candidate /= "agni.toml";
        }
        ec.clear();
        if (!Fs::is_regular_file(candidate, ec) || ec)
        {
            result.m_Error = "manifest not found: " + Fs::path(*cliManifestPath).generic_string();
            return result;
        }
        const ManifestLanguageRead k_Read = ReadManifestLanguageReadOnly(candidate);
        if (k_Read.m_Status == ManifestLanguageStatus::InvalidFile ||
            k_Read.m_Status == ManifestLanguageStatus::InvalidLanguage)
        {
            result.m_Error = k_Read.m_Error;
            return result;
        }
        result.m_ManifestPath = RelativePosixManifestPath(candidate);
        if (k_Read.m_Status == ManifestLanguageStatus::Found)
        {
            result.m_Mode = k_Read.m_Mode;
            result.m_ModeName = std::string(LanguageModeName(k_Read.m_Mode));
            result.m_Source = "manifest";
        }
    }
    else
    {
        std::error_code cwdEc;
        const Fs::path k_Cwd = Fs::current_path(cwdEc);
        if (!cwdEc)
        {
            if (auto found = FindAncestorManifest(k_Cwd))
            {
                const ManifestLanguageRead k_Read = ReadManifestLanguageReadOnly(*found);
                if (k_Read.m_Status == ManifestLanguageStatus::Absent)
                {
                    result.m_ManifestPath = RelativePosixManifestPath(*found);
                }
                else if (k_Read.m_Status == ManifestLanguageStatus::Found)
                {
                    result.m_ManifestPath = RelativePosixManifestPath(*found);
                    result.m_Mode = k_Read.m_Mode;
                    result.m_ModeName = std::string(LanguageModeName(k_Read.m_Mode));
                    result.m_Source = "manifest";
                }
                // Broken or unreadable ancestor manifest during standalone query falls back gracefully to 2026/default.
            }
        }
    }

    if (parsedCliLanguage.has_value())
    {
        result.m_Mode = *parsedCliLanguage;
        result.m_ModeName = std::string(LanguageModeName(*parsedCliLanguage));
        result.m_Source = "cli";
    }

    return result;
}

} // namespace Agni::Query
