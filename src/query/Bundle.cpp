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

constexpr size_t k_MaxStdIndexFileBytes = size_t{32} * 1024 * 1024;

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

auto MakeQueryError(std::string_view code, std::string message) -> QueryError
{
    return QueryError{
        .m_Code = std::string(code),
        .m_Message = std::move(message),
        .m_CauseCode = std::nullopt,
        .m_Candidates = {},
        .m_NextArgv = {},
    };
}

auto LoadBundleManifest(Fs::path& outRoot, Protocol::Json& outManifest) -> std::optional<QueryError>
{
    const auto k_Root = LocateBundleDir();
    if (!k_Root.has_value())
    {
        return MakeQueryError("bundle_missing", "agent bundle not found; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Fs::path k_ManifestPath = *k_Root / "bundle.json";
    const BoundedRead k_ManifestRead = ReadBounded(k_ManifestPath, k_MaxBundleFileBytes);
    if (k_ManifestRead.m_Status == BoundedRead::Status::TooLarge)
    {
        return MakeQueryError("index_mismatch",
                              "agent bundle manifest exceeds size limit; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }
    if (k_ManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        return MakeQueryError("bundle_missing",
                              "cannot read agent bundle manifest; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    auto parsedManifest = Protocol::TryParseJson(k_ManifestRead.m_Text);
    if (!parsedManifest.m_Value.has_value() || !parsedManifest.m_Value->IsObject())
    {
        return MakeQueryError("index_mismatch",
                              "invalid agent bundle manifest JSON; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const std::string* const k_Version = parsedManifest.m_Value->StringAt("schema_version");
    if (k_Version == nullptr || *k_Version != k_QuerySchemaVersion)
    {
        return MakeQueryError("index_mismatch", "incompatible agent bundle schema_version; expected \"" +
                                                    std::string(k_QuerySchemaVersion) +
                                                    "\"; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    outRoot = *k_Root;
    outManifest = std::move(*parsedManifest.m_Value);
    return std::nullopt;
}

auto LoadVerifiedText(const Fs::path& root, const Protocol::Json& manifest, std::string_view fileName, size_t maxBytes,
                      std::string& outText) -> std::optional<QueryError>
{
    const Protocol::Json* const k_Files = manifest.Get("files");
    if (k_Files == nullptr || !k_Files->IsObject())
    {
        return MakeQueryError(
            "index_mismatch",
            "agent bundle manifest missing \"files\" object; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Protocol::Json* const k_Entry = k_Files->Get(fileName);
    const std::string* const k_ExpectedSha =
        k_Entry != nullptr && k_Entry->IsObject() ? k_Entry->StringAt("sha256") : nullptr;
    if (k_ExpectedSha == nullptr || k_ExpectedSha->empty())
    {
        return MakeQueryError("index_mismatch", "agent bundle manifest missing sha256 entry for " +
                                                    std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const Fs::path k_FilePath = root / Fs::path{fileName};
    BoundedRead read = ReadBounded(k_FilePath, maxBytes);
    if (read.m_Status == BoundedRead::Status::TooLarge)
    {
        return MakeQueryError("index_mismatch", "agent bundle file exceeds size limit: " + std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeQueryError("bundle_missing", "missing or unreadable agent bundle file: " + std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    const std::string k_ActualSha = Sha256Hex(read.m_Text);
    if (k_ActualSha != *k_ExpectedSha)
    {
        return MakeQueryError("index_mismatch", "SHA-256 mismatch for agent bundle file " + std::string(fileName) +
                                                    "; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR");
    }

    outText = std::move(read.m_Text);
    return std::nullopt;
}

auto LoadVerifiedFile(const Fs::path& root, const Protocol::Json& manifest, std::string_view fileName, size_t maxBytes,
                      Protocol::Json& out) -> std::optional<QueryError>
{
    std::string text;
    if (auto err = LoadVerifiedText(root, manifest, fileName, maxBytes, text))
    {
        return err;
    }

    Protocol::JsonLimits limits{};
    if (maxBytes > k_MaxBundleFileBytes)
    {
        limits.m_MaxString = maxBytes;
        limits.m_MaxArray = 200000;
        limits.m_MaxNodes = 2000000;
    }

    auto parsed = Protocol::TryParseJson(text, limits);
    if (!parsed.m_Value.has_value())
    {
        return MakeQueryError("index_mismatch",
                              "invalid JSON in agent bundle file " + std::string(fileName) + ": " + parsed.m_Error);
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
    LoadedBundle bundle;
    if (auto err = LoadBundleManifest(bundle.m_Root, bundle.m_Manifest))
    {
        return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
    }

    if (requireGuide)
    {
        if (auto err =
                LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "guide.json", k_MaxBundleFileBytes, bundle.m_Guide))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }
    if (requireExamples)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "examples.json", k_MaxBundleFileBytes,
                                        bundle.m_Examples))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }
    if (requireExplainLinks)
    {
        if (auto err = LoadVerifiedFile(bundle.m_Root, bundle.m_Manifest, "explain_links.json", k_MaxBundleFileBytes,
                                        bundle.m_ExplainLinks))
        {
            return BundleResult{.m_Bundle = std::nullopt, .m_Error = std::move(err)};
        }
    }

    return BundleResult{.m_Bundle = std::move(bundle), .m_Error = std::nullopt};
}

auto LoadAgentStdIndex(std::string_view targetName) -> StdIndexBundleResult
{
    Fs::path root;
    Protocol::Json manifest;
    if (auto err = LoadBundleManifest(root, manifest))
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = std::move(err),
            .m_NotInManifest = false,
        };
    }

    const Protocol::Json* const k_Files = manifest.Get("files");
    if (k_Files == nullptr || !k_Files->IsObject())
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = MakeQueryError(
                "index_mismatch",
                "agent bundle manifest missing \"files\" object; reinstall Agni or set AGNI_AGENT_BUNDLE_DIR"),
            .m_NotInManifest = false,
        };
    }

    std::string chosenIndexFile;
    if (!targetName.empty())
    {
        const std::string k_TargetIndexFile = "std-index-" + std::string(targetName) + ".json";
        if (k_Files->Get(k_TargetIndexFile) != nullptr)
        {
            chosenIndexFile = k_TargetIndexFile;
        }
    }
    if (chosenIndexFile.empty() && k_Files->Get("std-index.json") != nullptr)
    {
        chosenIndexFile = "std-index.json";
    }
    if (chosenIndexFile.empty())
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = std::nullopt,
            .m_NotInManifest = true,
        };
    }

    std::string stdIndexText;
    if (auto err = LoadVerifiedText(root, manifest, chosenIndexFile, k_MaxStdIndexFileBytes, stdIndexText))
    {
        return StdIndexBundleResult{
            .m_StdIndexText = std::nullopt,
            .m_StdCoverage = std::nullopt,
            .m_Error = std::move(err),
            .m_NotInManifest = false,
        };
    }

    std::optional<Protocol::Json> stdCoverage;
    if (k_Files->Get("std-coverage.json") != nullptr)
    {
        Protocol::Json coverageJson;
        if (auto err = LoadVerifiedFile(root, manifest, "std-coverage.json", k_MaxStdIndexFileBytes, coverageJson))
        {
            return StdIndexBundleResult{
                .m_StdIndexText = std::nullopt,
                .m_StdCoverage = std::nullopt,
                .m_Error = std::move(err),
                .m_NotInManifest = false,
            };
        }
        stdCoverage = std::move(coverageJson);
    }

    return StdIndexBundleResult{
        .m_StdIndexText = std::move(stdIndexText),
        .m_StdCoverage = std::move(stdCoverage),
        .m_Error = std::nullopt,
        .m_NotInManifest = false,
    };
}

} // namespace Agni::Query
