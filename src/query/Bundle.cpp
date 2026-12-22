#include "query/Bundle.hpp"

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "DiagnosticRender.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "query/QueryTypes.hpp"

namespace Agni::Query
{
namespace
{

namespace Fs = std::filesystem;

auto NormalizeDir(const Fs::path& dir) -> Fs::path
{
    std::error_code ec;
    const Fs::path k_Canonical = Fs::canonical(dir, ec);
    return ec ? dir.lexically_normal() : k_Canonical;
}

auto HasBundleManifest(const Fs::path& dir) -> bool
{
    std::error_code ec;
    if (!Fs::is_directory(dir, ec) || ec)
    {
        return false;
    }
    ec.clear();
    return Fs::is_regular_file(dir / "bundle.json", ec) && !ec;
}

auto MakeBundleError(std::string_view code, std::string message) -> BundleResult
{
    return BundleResult{
        .m_Bundle = std::nullopt,
        .m_Error =
            QueryError{
                .m_Code = std::string(code),
                .m_Message = std::move(message),
                .m_CauseCode = std::nullopt,
                .m_Candidates = {},
                .m_NextArgv = {},
            },
    };
}

auto LoadVerifiedFile(const Fs::path& root, const Protocol::Json& manifest, std::string_view fileName,
                      Protocol::Json& out) -> std::optional<QueryError>
{
    const Protocol::Json* const k_Files = manifest.Get("files");
    if (k_Files == nullptr || !k_Files->IsObject())
    {
        return QueryError{
            .m_Code = "index_mismatch",
            .m_Message = "agent bundle manifest missing \"files\" object; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }

    const Protocol::Json* const k_Entry = k_Files->Get(fileName);
    const std::string* const k_ExpectedSha =
        k_Entry != nullptr && k_Entry->IsObject() ? k_Entry->StringAt("sha256") : nullptr;
    if (k_ExpectedSha == nullptr || k_ExpectedSha->empty())
    {
        return QueryError{
            .m_Code = "index_mismatch",
            .m_Message = "agent bundle manifest missing sha256 entry for " + std::string(fileName) +
                         "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }

    const Fs::path k_FilePath = root / Fs::path{fileName};
    const BoundedRead k_Read = ReadBounded(k_FilePath, k_MaxBundleFileBytes);
    if (k_Read.m_Status == BoundedRead::Status::TooLarge)
    {
        return QueryError{
            .m_Code = "index_mismatch",
            .m_Message = "agent bundle file exceeds size limit: " + std::string(fileName) +
                         "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return QueryError{
            .m_Code = "bundle_missing",
            .m_Message = "missing or unreadable agent bundle file: " + std::string(fileName) +
                         "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }

    const std::string k_ActualSha = Sha256Hex(k_Read.m_Text);
    if (k_ActualSha != *k_ExpectedSha)
    {
        return QueryError{
            .m_Code = "index_mismatch",
            .m_Message = "SHA-256 mismatch for agent bundle file " + std::string(fileName) +
                         "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR",
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }

    auto parsed = Protocol::TryParseJson(k_Read.m_Text);
    if (!parsed.m_Value.has_value())
    {
        return QueryError{
            .m_Code = "index_mismatch",
            .m_Message = "invalid JSON in agent bundle file " + std::string(fileName) + ": " + parsed.m_Error,
            .m_CauseCode = std::nullopt,
            .m_Candidates = {},
            .m_NextArgv = {},
        };
    }

    out = std::move(*parsed.m_Value);
    return std::nullopt;
}

} // namespace

auto LocateBundleDir() -> std::optional<Fs::path>
{
    const auto k_EnvValue = TryEnvironmentValue("AGNI_AGENT_BUNDLE_DIR");
    if (!k_EnvValue)
    {
        return std::nullopt;
    }
    if (k_EnvValue->has_value() && !(*k_EnvValue)->empty())
    {
        const Fs::path k_Override{**k_EnvValue};
        if (HasBundleManifest(k_Override))
        {
            return NormalizeDir(k_Override);
        }
        // Do not fall back when AGNI_AGENT_BUNDLE_DIR is explicitly set.
        return std::nullopt;
    }

    const auto k_ExePath = TryExecutablePath();
    if (!k_ExePath)
    {
        return std::nullopt;
    }
    const Fs::path k_ExeDir = k_ExePath->parent_path();
    const std::array<Fs::path, 3> k_Candidates = {
        k_ExeDir / ".." / "share" / "agni" / "agents",
        k_ExeDir / ".." / "data" / "agents",
        k_ExeDir / ".." / ".." / "data" / "agents",
    };
    for (const auto& candidate : k_Candidates)
    {
        if (HasBundleManifest(candidate))
        {
            return NormalizeDir(candidate);
        }
    }
    return std::nullopt;
}

auto LoadAgentBundle(bool requireGuide, bool requireExamples, bool requireExplainLinks) -> BundleResult
{
    const auto k_Root = LocateBundleDir();
    if (!k_Root.has_value())
    {
        return MakeBundleError("bundle_missing", "agent bundle not found; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Fs::path k_ManifestPath = *k_Root / "bundle.json";
    const BoundedRead k_ManifestRead = ReadBounded(k_ManifestPath, k_MaxBundleFileBytes);
    if (k_ManifestRead.m_Status == BoundedRead::Status::TooLarge)
    {
        return MakeBundleError("index_mismatch",
                               "agent bundle manifest exceeds size limit; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }
    if (k_ManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        return MakeBundleError("bundle_missing",
                               "cannot read agent bundle manifest; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    auto parsedManifest = Protocol::TryParseJson(k_ManifestRead.m_Text);
    if (!parsedManifest.m_Value.has_value() || !parsedManifest.m_Value->IsObject())
    {
        return MakeBundleError("index_mismatch",
                               "invalid agent bundle manifest JSON; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const std::string* const k_Version = parsedManifest.m_Value->StringAt("schema_version");
    if (k_Version == nullptr || *k_Version != k_QuerySchemaVersion)
    {
        return MakeBundleError("index_mismatch", "incompatible agent bundle schema_version; expected \"" +
                                                     std::string(k_QuerySchemaVersion) +
                                                     "\"; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    LoadedBundle bundle;
    bundle.m_Root = *k_Root;
    bundle.m_Manifest = std::move(*parsedManifest.m_Value);

    if (requireGuide)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "guide.json", bundle.m_Guide))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }
    if (requireExamples)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "examples.json", bundle.m_Examples))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }
    if (requireExplainLinks)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "explain_links.json", bundle.m_ExplainLinks))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }

    return BundleResult{.m_Bundle = std::move(bundle), .m_Error = std::nullopt};
}

} // namespace Agni::Query
