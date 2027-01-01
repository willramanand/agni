#include "integrations/veyl/ProjectBuild.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "config.hpp"
#include "integrations/veyl/Cache.hpp"
#include "integrations/veyl/Manifest.hpp"
#include "integrations/veyl/SymbolIndex.hpp"
#include "package/Diagnostic.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "Target.hpp"
#include "TomlInclude.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;

auto ReadFileText(const Fs::path& path, size_t limit = size_t{256} * 1024 * 1024) -> std::expected<std::string, Error>
{
    auto read = ReadBounded(path, limit);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return Internal::PackageError("", "cannot read file: " + path.string());
    }
    return std::move(read.m_Text);
}

auto WriteAtomic(const Fs::path& path, const std::string& text) -> std::expected<void, Error>
{
    if (auto ok = TryReplaceFileContents(path, text); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    return {};
}

auto ExpectedAndroidAbi(const std::string& target) -> std::string_view
{
    if (target == "android-arm64")
    {
        return "arm64-v8a";
    }
    if (target == "android-x64")
    {
        return "x86_64";
    }
    return {};
}

auto IsAndroidTarget(const std::string& target) -> bool
{
    return !ExpectedAndroidAbi(target).empty();
}

auto ParseAndroidApiEnv() -> std::uint32_t
{
    for (const char* name : {"VEYL_ANDROID_API", "ANDROID_API"})
    {
        auto env = TryAgniEnv(name);
        if (env && *env && !(*env)->empty())
        {
            std::uint32_t parsed = 0;
            bool ok = true;
            for (char ch : **env)
            {
                if (ch < '0' || ch > '9')
                {
                    ok = false;
                    break;
                }
                const std::uint32_t k_Digit = static_cast<std::uint32_t>(ch - '0');
                if (parsed > (std::numeric_limits<std::uint32_t>::max() - k_Digit) / 10)
                {
                    ok = false;
                    break;
                }
                parsed = parsed * 10 + k_Digit;
            }
            if (ok && parsed > 0)
            {
                return parsed;
            }
        }
    }
    return 0;
}

auto FileSha256Hex(const Fs::path& path) -> std::expected<std::string, Error>
{
    auto text = ReadFileText(path);
    if (!text)
    {
        return std::unexpected(text.error());
    }
    return HashHex(*text);
}

auto ComputeHostDigest(const HostVeylTools& host) -> std::string
{
    Hasher h;
    VeylCache::Part(h, "host");
    VeylCache::Part(h, host.m_PackageVersion);
    VeylCache::Part(h, host.m_Schema);
    VeylCache::Part(h, host.m_HostPlatform);
    VeylCache::Part(h, host.m_CompilerVersion);
    VeylCache::Part(h, host.m_Cli.generic_string());
    VeylCache::Part(h, host.m_Veneer.generic_string());
    if (auto d = FileSha256Hex(host.m_Cli))
    {
        VeylCache::Part(h, *d);
    }
    if (auto d = FileSha256Hex(host.m_Veneer))
    {
        VeylCache::Part(h, *d);
    }
    return h.GetHexDigest();
}

auto ComputeTargetDigest(const TargetVeylRuntime& target) -> std::string
{
    Hasher h;
    VeylCache::Part(h, "target");
    VeylCache::Part(h, target.m_PackageVersion);
    VeylCache::Part(h, target.m_Schema);
    VeylCache::Part(h, target.m_Target);
    VeylCache::Part(h, target.m_Abi);
    VeylCache::Part(h, target.m_CompilerVersion);
    VeylCache::Part(h, target.m_RhiftVersion);
    VeylCache::Part(h, std::to_string(target.m_MinApi));
    VeylCache::Part(h, target.m_LinkMode == VeylLinkMode::Static ? "static" : "shared");
    VeylCache::Part(h, target.m_SingleGraph ? "single_graph" : "split_graph");
    VeylCache::Part(h, target.m_Runtime.generic_string());
    if (auto d = FileSha256Hex(target.m_Runtime))
    {
        VeylCache::Part(h, *d);
    }
    return h.GetHexDigest();
}

auto ParseLegacyVersion(const Fs::path& versionPath, std::string& outVersion, std::string& outSchema,
                        std::string& outPlatform, std::string& outCompiler) -> std::expected<void, Error>
{
    auto infoRes = ReadFileText(versionPath, 4096);
    if (!infoRes)
    {
        return std::unexpected(infoRes.error());
    }
    auto info = std::move(*infoRes);
    std::erase(info, '\r');
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= info.size())
    {
        const size_t k_Nl = info.find('\n', pos);
        if (k_Nl == std::string::npos)
        {
            const auto k_Tail = info.substr(pos);
            if (!k_Tail.empty())
            {
                lines.push_back(k_Tail);
            }
            break;
        }
        lines.push_back(info.substr(pos, k_Nl - pos));
        pos = k_Nl + 1;
    }
    if (lines.size() != 4 || !lines[0].starts_with("Veyl "))
    {
        return Internal::PackageError("PKG0002", "incompatible Veyl SDK version metadata in " + versionPath.string());
    }
    outVersion = lines[0].substr(5);
    outSchema = lines[1];
    outPlatform = lines[2];
    outCompiler = lines[3];
    return {};
}

auto VerifyIndexArtifactDigest(const Fs::path& root, const Json& index, const Fs::path& artifact)
    -> std::expected<void, Error>
{
    auto artifacts = index.Get("artifacts");
    if (!artifacts || !artifacts->IsArray())
    {
        return {};
    }
    std::error_code ec;
    const auto k_Rel = artifact.lexically_relative(root).generic_string();
    for (const auto& entry : artifacts->Items())
    {
        auto path = entry.StringAt("path");
        auto sha = entry.StringAt("sha256");
        if (path && *path == k_Rel && sha && !sha->empty())
        {
            auto actual = FileSha256Hex(artifact);
            if (!actual)
            {
                return std::unexpected(actual.error());
            }
            std::string expectedLower = *sha;
            std::transform(expectedLower.begin(), expectedLower.end(), expectedLower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (*actual != expectedLower)
            {
                return Internal::PackageError("PKG0002", "Veyl SDK artifact digest mismatch for " + k_Rel);
            }
        }
    }
    return {};
}

auto ResolveDefaultSdkRoot() -> std::expected<Fs::path, Error>
{
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        return Internal::PackageError("", k_Exe.error());
    }
    return k_Exe->parent_path().parent_path() / "veyl-sdk";
}

auto LoadHostTools(const Fs::path& root) -> std::expected<HostVeylTools, Error>
{
#ifdef _WIN32
    const auto k_Cli = root / "bin/veyl.exe";
    const auto k_ExpectedPlatform = "Windows";
#elif defined(__linux__)
    const auto k_Cli = root / "bin/veyl";
    const auto k_ExpectedPlatform = "Linux";
#else
    return Internal::PackageError("PKG0002", "[veyl] host SDK unavailable for this platform");
#endif
    const auto k_Veneer = root / "bindings/agni/veyl.agni";
    const auto k_Version = root / "VERSION";
    const auto k_Index = root / "index.json";
    std::error_code ec;
    if (!root.is_absolute() || !Fs::is_regular_file(k_Cli, ec) || ec || !Fs::is_regular_file(k_Veneer, ec) || ec)
    {
        return Internal::PackageError("PKG0002", "install the Veyl host tools SDK and set AGNI_VEYL_HOST_SDK or "
                                                 "AGNI_VEYL_SDK to its absolute directory: " +
                                                     root.string());
    }
    HostVeylTools host;
    host.m_Root = root;
    host.m_Cli = k_Cli;
    host.m_Veneer = k_Veneer;
    host.m_Version = k_Version;
    if (Fs::is_regular_file(k_Index, ec) && !ec)
    {
        auto indexText = ReadFileText(k_Index, 65536);
        if (!indexText)
        {
            return std::unexpected(indexText.error());
        }
        auto parsed = TryParseJson(*indexText);
        if (!parsed.m_Value)
        {
            return Internal::PackageError("PKG0002", "invalid Veyl host SDK index.json: " + parsed.m_Error);
        }
        const auto& idx = *parsed.m_Value;
        if (idx.IntegerAt("schema") != 1)
        {
            return Internal::PackageError("PKG0002", "unsupported Veyl host SDK index schema in " + k_Index.string());
        }
        const auto k_Role = idx.StringAt("role");
        if (k_Role && *k_Role != "host" && *k_Role != "all")
        {
            return Internal::PackageError("PKG0002", "expected host or combined Veyl SDK at " + root.string());
        }
        auto ver = idx.StringAt("veyl_version");
        auto schema = idx.StringAt("uix_sdk_schema");
        auto plat = idx.StringAt("host");
        auto comp = idx.StringAt("compiler");
        if (!ver || !schema || !plat || !comp)
        {
            return Internal::PackageError("PKG0002", "incomplete Veyl host SDK index.json in " + root.string());
        }
        host.m_PackageVersion = *ver;
        host.m_Schema = *schema;
        host.m_HostPlatform = *plat;
        host.m_CompilerVersion = *comp;
        if (auto ok = VerifyIndexArtifactDigest(root, idx, k_Cli); !ok)
        {
            return std::unexpected(ok.error());
        }
        if (auto ok = VerifyIndexArtifactDigest(root, idx, k_Veneer); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    else if (Fs::is_regular_file(k_Version, ec) && !ec)
    {
        if (auto ok = ParseLegacyVersion(k_Version, host.m_PackageVersion, host.m_Schema, host.m_HostPlatform,
                                         host.m_CompilerVersion);
            !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    else
    {
        return Internal::PackageError("PKG0002", "missing VERSION or index.json in Veyl host SDK: " + root.string());
    }
    if (host.m_HostPlatform != k_ExpectedPlatform || host.m_Schema != "UIX SDK 2" ||
        host.m_CompilerVersion != std::string("agni " AGNI_COMPILER_VERSION) ||
        !VeylCache::CompatibleVersion(host.m_PackageVersion))
    {
        return Internal::PackageError("PKG0002",
                                      "incompatible Veyl host SDK platform, schema or version in " + root.string());
    }
    host.m_IdentityDigest = ComputeHostDigest(host);
    return host;
}

auto LoadTargetRuntime(const Fs::path& root, const std::string& target) -> std::expected<TargetVeylRuntime, Error>
{
    std::error_code ec;
    if (!root.is_absolute() || !Fs::is_directory(root, ec) || ec)
    {
        return Internal::PackageError("PKG0002", "install the Veyl target runtime SDK for " + target +
                                                     " and set AGNI_VEYL_TARGET_SDK to its absolute directory: " +
                                                     root.string());
    }
    TargetVeylRuntime rt;
    rt.m_Root = root;
    rt.m_Version = root / "VERSION";
    const auto k_Index = root / "index.json";
    if (Fs::is_regular_file(k_Index, ec) && !ec)
    {
        auto indexText = ReadFileText(k_Index, 65536);
        if (!indexText)
        {
            return std::unexpected(indexText.error());
        }
        auto parsed = TryParseJson(*indexText);
        if (!parsed.m_Value)
        {
            return Internal::PackageError("PKG0002", "invalid Veyl target SDK index.json: " + parsed.m_Error);
        }
        const auto& idx = *parsed.m_Value;
        if (idx.IntegerAt("schema") != 1)
        {
            return Internal::PackageError("PKG0002", "unsupported Veyl target SDK index schema in " + k_Index.string());
        }
        const auto k_Role = idx.StringAt("role");
        if (k_Role && *k_Role != "target" && *k_Role != "all")
        {
            return Internal::PackageError("PKG0002", "expected target or combined Veyl SDK at " + root.string());
        }
        auto ver = idx.StringAt("veyl_version");
        auto schema = idx.StringAt("uix_sdk_schema");
        auto comp = idx.StringAt("compiler");
        auto tgt = idx.StringAt("target");
        auto abi = idx.StringAt("abi");
        auto rhift = idx.StringAt("rhift_version");
        auto linkMode = idx.StringAt("link_mode");
        auto minApi = idx.IntegerAt("min_api");
        if (!ver || !schema || !comp)
        {
            return Internal::PackageError("PKG0002", "incomplete Veyl target SDK index.json in " + root.string());
        }
        rt.m_PackageVersion = *ver;
        rt.m_Schema = *schema;
        rt.m_CompilerVersion = *comp;
        rt.m_Target = tgt ? *tgt : target;
        rt.m_Abi = abi ? *abi : std::string{ExpectedAndroidAbi(target)};
        rt.m_RhiftVersion = rhift ? *rhift : std::string{};
        if (minApi && *minApi > 0)
        {
            rt.m_MinApi = static_cast<std::uint32_t>(*minApi);
        }
        const bool k_Static = linkMode && *linkMode == "static";
        rt.m_LinkMode = k_Static ? VeylLinkMode::Static : VeylLinkMode::Shared;
        const auto k_Single = idx.Get("single_graph");
        rt.m_SingleGraph = (k_Single && k_Single->AsBoolean()) || k_Static;
        if (auto runtimeRel = idx.StringAt("runtime_path"); runtimeRel && !runtimeRel->empty())
        {
            rt.m_Runtime = root / Fs::path(*runtimeRel);
        }
        else if (IsAndroidTarget(target))
        {
            rt.m_Runtime = root / (k_Static ? "lib/libveyl.a" : "lib/libveyl.so");
        }
        else if (target.starts_with("win"))
        {
            rt.m_Runtime = root / "bin/veyl.dll";
        }
        else
        {
            rt.m_Runtime = root / (k_Static ? "lib/libveyl.a" : "lib/libveyl.so");
        }
        if (!Fs::is_regular_file(rt.m_Runtime, ec) || ec)
        {
            return Internal::PackageError("PKG0002", "missing Veyl target runtime artifact: " + rt.m_Runtime.string());
        }
        if (auto ok = VerifyIndexArtifactDigest(root, idx, rt.m_Runtime); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    else
    {
        if (IsAndroidTarget(target))
        {
            return Internal::PackageError("PKG0002",
                                          "cross-target Android Veyl SDK requires versioned index.json in " +
                                              root.string());
        }
        std::string platform;
        if (!Fs::is_regular_file(rt.m_Version, ec) || ec)
        {
            return Internal::PackageError("PKG0002",
                                          "missing VERSION or index.json in Veyl target SDK: " + root.string());
        }
        if (auto ok = ParseLegacyVersion(rt.m_Version, rt.m_PackageVersion, rt.m_Schema, platform,
                                         rt.m_CompilerVersion);
            !ok)
        {
            return std::unexpected(ok.error());
        }
#ifdef _WIN32
        rt.m_Runtime = root / "bin/veyl.dll";
#elif defined(__linux__)
        rt.m_Runtime = root / "lib/libveyl.so";
#else
        return Internal::PackageError("PKG0002", "[veyl] SDK unavailable for this platform");
#endif
        if (!Fs::is_regular_file(rt.m_Runtime, ec) || ec)
        {
            return Internal::PackageError("PKG0002", "missing Veyl runtime artifact: " + rt.m_Runtime.string());
        }
        rt.m_Target = target;
        rt.m_LinkMode = VeylLinkMode::Shared;
        rt.m_SingleGraph = false;
    }
    rt.m_IdentityDigest = ComputeTargetDigest(rt);
    return rt;
}

auto SdkFor(const std::string& target, std::uint32_t requestedApi) -> std::expected<VeylSdkPair, Error>
{
    const auto k_HostName = HostTarget().m_Name;
    const bool k_Cross = (target != k_HostName);
    const auto k_HostEnv = TryAgniEnv("VEYL_HOST_SDK");
    if (!k_HostEnv)
    {
        return Internal::PackageError("", k_HostEnv.error());
    }
    const auto k_LegacyEnv = TryAgniEnv("VEYL_SDK");
    if (!k_LegacyEnv)
    {
        return Internal::PackageError("", k_LegacyEnv.error());
    }
    const auto k_TargetEnv = TryAgniEnv("VEYL_TARGET_SDK");
    if (!k_TargetEnv)
    {
        return Internal::PackageError("", k_TargetEnv.error());
    }

    Fs::path hostRoot;
    if (*k_HostEnv && !(*k_HostEnv)->empty())
    {
        hostRoot = Fs::path(**k_HostEnv);
    }
    else if (*k_LegacyEnv && !(*k_LegacyEnv)->empty())
    {
        hostRoot = Fs::path(**k_LegacyEnv);
    }
    else
    {
        auto def = ResolveDefaultSdkRoot();
        if (!def)
        {
            return std::unexpected(def.error());
        }
        hostRoot = *def;
        std::error_code ec;
        if (k_Cross && Fs::is_directory(hostRoot / "host", ec) && !ec)
        {
            hostRoot = hostRoot / "host";
        }
    }

    auto hostTools = LoadHostTools(hostRoot);
    if (!hostTools)
    {
        return std::unexpected(hostTools.error());
    }

    Fs::path targetRoot;
    if (!k_Cross)
    {
        targetRoot = (*k_TargetEnv && !(*k_TargetEnv)->empty()) ? Fs::path(**k_TargetEnv) : hostRoot;
    }
    else if (*k_TargetEnv && !(*k_TargetEnv)->empty())
    {
        targetRoot = Fs::path(**k_TargetEnv);
    }
    else
    {
        std::error_code ec;
        const Fs::path k_CandidateA = hostRoot / "targets" / target;
        const Fs::path k_CandidateB = hostRoot.parent_path() / "targets" / target;
        if (Fs::is_directory(k_CandidateA, ec) && !ec)
        {
            targetRoot = k_CandidateA;
        }
        else if (Fs::is_directory(k_CandidateB, ec) && !ec)
        {
            targetRoot = k_CandidateB;
        }
        else
        {
            return Internal::PackageError("PKG0002",
                                          "[veyl] cross-target build for '" + target +
                                              "' requires AGNI_VEYL_TARGET_SDK (or targets/" + target +
                                              " beside host SDK)");
        }
    }

    auto targetRuntime = LoadTargetRuntime(targetRoot, target);
    if (!targetRuntime)
    {
        return std::unexpected(targetRuntime.error());
    }
    const std::uint32_t k_EffectiveApi =
        requestedApi > 0 ? requestedApi : (IsAndroidTarget(target) ? (ParseAndroidApiEnv() > 0 ? ParseAndroidApiEnv() : 28u) : 0u);
    if (auto ok = ValidateVeylSdkPair(*hostTools, *targetRuntime, target, k_EffectiveApi); !ok)
    {
        return std::unexpected(ok.error());
    }
    return VeylSdkPair{std::move(*hostTools), std::move(*targetRuntime)};
}

auto Run(const std::vector<std::string>& command, const char* phase) -> std::expected<void, Error>
{
    auto result = TryCaptureProcess(command, size_t{1024} * 1024);
    if (!result)
    {
        return Internal::PackageError("PKG0002", result.error());
    }
    if (result->m_ExitCode != 0)
    {
        return Internal::PackageError("PKG0002",
                                      std::string("Veyl ") + phase + " failed\n" + result->m_Err + result->m_Out);
    }
    return {};
}

auto Watch(Hasher& key, const Fs::path& path) -> std::expected<void, Error>
{
    VeylCache::Part(key, path.generic_string());
    std::error_code ec;
    if (Fs::is_regular_file(path, ec) && !ec)
    {
        auto text = ReadFileText(path);
        if (!text)
        {
            return std::unexpected(text.error());
        }
        VeylCache::Part(key, "file");
        VeylCache::Part(key, *text);
    }
    else if (Fs::is_directory(path, ec) && !ec)
    {
        // UIX globs report each visited directory. Include new matches as well as
        // deletions.
        VeylCache::Part(key, "directory");
        std::set<std::string> names;
        Fs::directory_iterator it(path, ec);
        const Fs::directory_iterator k_End;
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        for (; it != k_End; it.increment(ec))
        {
            std::error_code entryEc;
            names.insert(it->path().filename().generic_string() + (it->is_directory(entryEc) && !entryEc ? "/" : ""));
        }
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        for (const auto& name : names)
        {
            VeylCache::Part(key, name);
        }
    }
    else
    {
        VeylCache::Part(key, "absent");
    }
    return {};
}

auto GeneratorKey(const ProjectInputs& options, const VeylSdkPair& sdk, const std::string& target, bool embed)
    -> std::expected<std::string, Error>
{
    Hasher key;
    VeylCache::Part(key, target);
    VeylCache::Part(key, options.m_Module);
    VeylCache::Part(key, embed ? "embedded" : "external");
    VeylCache::Part(key, "host_sdk");
    VeylCache::Part(key, sdk.m_Host.m_IdentityDigest);
    VeylCache::Part(key, "target_sdk");
    VeylCache::Part(key, sdk.m_Target.m_IdentityDigest);
    VeylCache::Part(key, sdk.m_Target.m_Abi);
    VeylCache::Part(key, std::to_string(sdk.m_Target.m_MinApi));
    VeylCache::Part(key, sdk.m_Target.m_LinkMode == VeylLinkMode::Static ? "static" : "shared");
    VeylCache::Part(key, sdk.m_Target.m_SingleGraph ? "single_graph" : "split_graph");
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        return Internal::PackageError("", k_Exe.error());
    }
    for (const auto& path : {sdk.m_Host.m_Version, sdk.m_Host.m_Cli, sdk.m_Host.m_Veneer,
                             sdk.m_Host.m_Veneer.parent_path() / "veyl_views.agni", *k_Exe})
    {
        if (auto ok = Watch(key, path); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    VeylCache::Part(key, options.m_Models.generic_string());
    return key.GetHexDigest();
}

auto CollectDeps(const Fs::path& revision) -> std::expected<std::vector<std::string>, Error>
{
    auto depsText = ReadFileText(revision / "inputs.json");
    if (!depsText)
    {
        return std::unexpected(depsText.error());
    }
    auto depsOutcome = TryParseJson(*depsText);
    if (!depsOutcome.m_Value)
    {
        return Internal::PackageError("", depsOutcome.m_Error);
    }
    const auto& deps = *depsOutcome.m_Value;
    auto paths = deps.Get("inputs");
    if (deps.IntegerAt("format") != 1 || !paths || !paths->IsArray() || paths->Items().empty())
    {
        return Internal::PackageError("PKG0002", "invalid Veyl input report");
    }
    std::vector<std::string> out;
    out.reserve(paths->Items().size());
    for (const auto& path : paths->Items())
    {
        if (!path.IsString() || !Fs::path(path.Text()).is_absolute())
        {
            return Internal::PackageError("PKG0002", "expected absolute Veyl input path");
        }
        out.push_back(path.Text());
    }
    return out;
}

auto Inputs(const Package& package, const ProjectInputs& options, const Fs::path& revision,
            const std::string& generator) -> std::expected<std::string, Error>
{
    Hasher key;
    VeylCache::Part(key, generator);
    if (auto ok = Watch(key, options.m_Project); !ok)
    {
        return std::unexpected(ok.error());
    }
    std::error_code ec;
    if (!options.m_Models.empty())
    {
        if (auto ok = Watch(key, options.m_Models); !ok)
        {
            return std::unexpected(ok.error());
        }
        std::set<Fs::path> files;
        Fs::recursive_directory_iterator it(package.m_SourceRoot, ec);
        const Fs::recursive_directory_iterator k_End;
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        for (; it != k_End; it.increment(ec))
        {
            std::error_code entryEc;
            const auto& path = it->path();
            if ((it->is_symlink(entryEc) && !entryEc) || path.filename() == ".agni" || path.filename() == ".git")
            {
                it.disable_recursion_pending();
            }
            else if (it->is_regular_file(entryEc) && !entryEc && path.extension() == ".agni")
            {
                files.insert(path);
            }
        }
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (!package.m_Entry.empty() && Fs::is_regular_file(package.m_Entry, ec) && !ec)
        {
            files.insert(package.m_Entry);
        }
        for (const auto& file : files)
        {
            if (auto ok = Watch(key, file); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    auto depsText = ReadFileText(revision / "inputs.json");
    if (!depsText)
    {
        return std::unexpected(depsText.error());
    }
    auto depsOutcome = TryParseJson(*depsText);
    if (!depsOutcome.m_Value)
    {
        return Internal::PackageError("", depsOutcome.m_Error);
    }
    const auto& deps = *depsOutcome.m_Value;
    auto paths = deps.Get("inputs");
    if (deps.IntegerAt("format") != 1 || !paths || !paths->IsArray() || paths->Items().empty())
    {
        return Internal::PackageError("PKG0002", "invalid Veyl input report");
    }
    for (const auto& path : paths->Items())
    {
        if (!path.IsString() || !Fs::path(path.Text()).is_absolute())
        {
            return Internal::PackageError("PKG0002", "expected absolute Veyl input path");
        }
        // The model export is a derived artifact covered by tree_hash. Its numbered
        // directory must not change the identity of otherwise equal input sets.
        const auto k_Relative = Fs::path(path.Text()).lexically_relative(revision);
        if (options.m_Models.empty() || k_Relative.empty() || *k_Relative.begin() != "models")
        {
            if (auto ok = Watch(key, path.Text()); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    return key.GetHexDigest();
}

auto Facade(const Fs::path& revision, bool embed) -> std::expected<std::string, Error>
{
    std::string code = "module lib;\npub import veyl::{App, Window, Bundle, Component, "
                       "Instance, "
                       "ModeFlags, VeylError, Subscription, Change, Changes, EventOrigin, "
                       "MAX_PENDING_NOTICES, VeylReloadReport};\n";
    std::map<std::string, std::vector<std::string>> components;
    std::set<std::string> props;
    const std::set<std::string> k_Reserved{"App",
                                           "Window",
                                           "Bundle",
                                           "Component",
                                           "Instance",
                                           "ModeFlags",
                                           "VeylError",
                                           "Subscription",
                                           "Change",
                                           "Changes",
                                           "EventOrigin",
                                           "MAX_PENDING_NOTICES",
                                           "VeylReloadReport",
                                           "BUNDLE",
                                           "load",
                                           "reload"};
    std::error_code ec;
    Fs::directory_iterator metaIt(revision / "meta", ec);
    const Fs::directory_iterator k_MetaEnd;
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    for (; metaIt != k_MetaEnd; metaIt.increment(ec))
    {
        std::error_code entryEc;
        auto name = metaIt->path().filename().string();
        if (!name.ends_with(".meta.json"))
        {
            continue;
        }
        name.resize(name.size() - std::string_view(".meta.json").size());
        auto metaText = ReadFileText(metaIt->path());
        if (!metaText)
        {
            return std::unexpected(metaText.error());
        }
        auto metaOutcome = TryParseJson(*metaText);
        if (!metaOutcome.m_Value)
        {
            return Internal::PackageError("", metaOutcome.m_Error);
        }
        const auto& meta = *metaOutcome.m_Value;
        auto component = meta.StringAt("component");
        if (!component || !Fs::is_regular_file(revision / "src" / (name + ".agni"), entryEc) || entryEc)
        {
            return Internal::PackageError("PKG0002", "missing generated Agni component for " + name);
        }
        const auto k_Type = component->substr(component->rfind('.') + 1);
        components[k_Type].push_back(name);
        if (auto slots = meta.Get("slots"); slots && slots->IsArray())
        {
            for (const auto& slot : slots->Items())
            {
                auto kind = slot.StringAt("kind");
                const auto k_Writable = slot.Get("writable");
                if (kind && *kind == "prop" && k_Writable && k_Writable->AsBoolean())
                {
                    props.insert(name);
                }
            }
        }
    }
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    if (components.empty())
    {
        return Internal::PackageError("PKG0002", "no Veyl components generated");
    }
    for (auto& [k_Type, modules] : components)
    {
        std::sort(modules.begin(), modules.end());
        for (const auto& module : modules)
        {
            const bool k_Qualify = modules.size() > 1 || k_Reserved.contains(k_Type);
            std::string alias;
            if (k_Qualify)
            {
                alias.append(module).append("_");
            }
            alias.append(k_Type);
            const auto k_EmitImport = [&](std::string_view suffix)
            {
                code.append("pub import ").append(module).append("::").append(k_Type).append(suffix);
                if (k_Qualify)
                {
                    code.append(" as ").append(alias).append(suffix);
                }
                code += ";\n";
            };
            k_EmitImport("");
            if (props.contains(module) && !components.contains(alias + "_Props"))
            {
                k_EmitImport("_Props");
            }
        }
    }
    if (embed)
    {
        return code + R"(pub const BUNDLE: Slice<u8> = @build::embed("bundle.uib");
pub fn load(app: &App): Bundle fails VeylError {
    return app.bundle_load(BUNDLE);
}
)";
    }
    return code + R"(import std::env;
import std::fs;
import std::collection::ArrayList;

fn read_bundle(): ArrayList<u8> fails VeylError {
    let exe = match env::current_exe() {
        ok(p) => move p,
        err(_) => { return err(.not_found); },
    };
    var path = exe.to_string_lossy();
    path.push_str(".uib");
    let bytes = match fs::read_file(path.view()) {
        ok(b) => move b,
        err(_) => { return err(.not_found); },
    };
    return ok(move bytes);
}

pub fn load(app: &App): Bundle fails VeylError {
    let bytes = try read_bundle();
    return app.bundle_load(bytes.as_slice());
}

pub fn reload(app: &App, bundle: &Bundle): VeylReloadReport fails VeylError {
    let bytes = try read_bundle();
    return app.bundle_reload(bundle, bytes.as_slice());
}
)";
}

auto Generate(const Package& package, const ProjectInputs& options, const VeylSdkPair& sdk, const Fs::path& revision,
              bool embed, bool bindings) -> std::expected<void, Error>
{
    const auto k_Src = revision / "src";
    const auto k_Bundle = revision / "bundle.uib";
    std::vector<std::string> command{sdk.m_Host.m_Cli.string(),
                                     "build",
                                     options.m_Project.string(),
                                     "-o",
                                     k_Bundle.string(),
                                     "--meta-dir",
                                     (revision / "meta").string(),
                                     "--inputs",
                                     (revision / "inputs.json").string()};
    if (bindings)
    {
        command.insert(command.end(), {"--bindings-dir", k_Src.string(), "--lang", "agni"});
    }
    std::error_code ec;
    if (!options.m_Models.empty())
    {
        auto selText = ReadFileText(options.m_Models, size_t{1024} * 1024);
        if (!selText)
        {
            return std::unexpected(selText.error());
        }
        auto selRes = TryParseToml(*selText, options.m_Models.string());
        if (!selRes)
        {
            return Internal::PackageError("PKG0001", selRes.error().m_Description);
        }
        const auto& selection = *selRes;
        const auto k_Source =
            Fs::weakly_canonical(options.m_Models.parent_path() / selection["source"].value_or(std::string{}), ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        const auto k_Rel = k_Source.lexically_relative(package.m_SourceRoot);
        if (k_Rel.empty() || *k_Rel.begin() == ".." || k_Source.extension() != ".agni" ||
            selection["generated"].value_or(std::string("ui")) != options.m_Module)
        {
            return Internal::PackageError("PKG0001", "[veyl].models requires a source in the project source tree and "
                                                     "matching generated module");
        }
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return Internal::PackageError("", k_Exe.error());
        }
        const auto k_Models = revision / "models";
        if (auto ok = Run({k_Exe->string(), "check", k_Source.string(), "--module-root", package.m_SourceRoot.string(),
                           "--veyl-export", options.m_Models.string(), "--veyl-out", k_Models.string()},
                          "model export");
            !ok)
        {
            return ok;
        }
        command.insert(command.end(), {"--types", (k_Models / "types.uix").string()});
        if (bindings)
        {
            command.insert(command.end(), {"--origins", (k_Models / "types.origin.json").string()});
        }
    }
    if (auto ok = Run(command, "compilation"); !ok)
    {
        return ok;
    }
    if (!bindings)
    {
        return {};
    }
    Fs::copy_file(sdk.m_Host.m_Veneer, k_Src / "veyl.agni", ec);
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    const auto k_Views = sdk.m_Host.m_Veneer.parent_path() / "veyl_views.agni";
    if (Fs::is_regular_file(k_Views, ec) && !ec)
    {
        Fs::copy_file(k_Views, k_Src / "veyl_views.agni", ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (auto ok =
                WriteAtomic(k_Src / "views.agni", "module views;\npub import veyl_views::{Fields, Flag, Order, Page, "
                                                  "Query, "
                                                  "Selection, accept_page, select_local, MAX_LOCAL_ROWS, "
                                                  "MAX_PAGE_ROWS, "
                                                  "MAX_VIEW_BYTES};\n");
            !ok)
        {
            return ok;
        }
    }
    if (embed)
    {
        Fs::copy_file(k_Bundle, k_Src / "bundle.uib", ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
    }
    auto facade = Facade(revision, embed);
    if (!facade)
    {
        return std::unexpected(facade.error());
    }
    return WriteAtomic(k_Src / "lib.agni", *facade);
}

auto AttachAndVerify(Graph& graph, const std::string& sdkVersion, const Fs::path& src, const Fs::path& verify = {})
    -> std::expected<void, Error>
{
    const auto k_Id = VeylCache::Attach(graph, sdkVersion, src);
    if (!k_Id)
    {
        return std::unexpected(k_Id.error());
    }
    if (!verify.empty())
    {
        // A project may import only a subset of its views. Check the full interface
        // once.
        Graph check = graph;
        check.m_Entry = *k_Id;
        const auto k_Plan = verify / "check.toml";
        auto rendered = TryRenderSourcePlan(check, {}, {});
        if (!rendered)
        {
            return std::unexpected(rendered.error());
        }
        if (auto ok = WriteAtomic(k_Plan, *rendered); !ok)
        {
            return ok;
        }
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return Internal::PackageError("", k_Exe.error());
        }
        auto run = Run({k_Exe->string(), "check", (src / "lib.agni").string(), "--source-plan", k_Plan.string()},
                       "binding check");
        if (!run)
        {
            auto notes = TryBindingNotes(verify, src, run.error().what());
            // Preserve the original compiler diagnostic if a source changed
            // mid-check.
            return Internal::PackageError(run.error().m_Code,
                                          std::string(run.error().what()) + (notes ? *notes : std::string{}));
        }
    }
    return {};
}

} // namespace

auto ValidateVeylSdkPair(const HostVeylTools& host, const TargetVeylRuntime& target, const std::string& expectedTarget,
                         std::uint32_t requestedApi) -> std::expected<void, Error>
{
    if (host.m_Schema != target.m_Schema)
    {
        return Internal::PackageError("PKG0002", "Veyl SDK schema mismatch: host=" + host.m_Schema +
                                                     " target=" + target.m_Schema);
    }
    if (host.m_PackageVersion != target.m_PackageVersion)
    {
        return Internal::PackageError("PKG0002", "Veyl SDK version mismatch: host=" + host.m_PackageVersion +
                                                     " target=" + target.m_PackageVersion);
    }
    if (host.m_CompilerVersion != target.m_CompilerVersion)
    {
        return Internal::PackageError("PKG0002", "Veyl SDK compiler mismatch: host=" + host.m_CompilerVersion +
                                                     " target=" + target.m_CompilerVersion);
    }
    if (target.m_Target != expectedTarget)
    {
        return Internal::PackageError("PKG0002", "Veyl target SDK mismatch: expected=" + expectedTarget +
                                                     " actual=" + target.m_Target);
    }
    const auto k_ExpectedAbi = ExpectedAndroidAbi(expectedTarget);
    if (!k_ExpectedAbi.empty())
    {
        if (target.m_Abi != k_ExpectedAbi)
        {
            return Internal::PackageError("PKG0002", "Veyl target SDK ABI mismatch for " + expectedTarget +
                                                         ": expected=" + std::string{k_ExpectedAbi} +
                                                         " actual=" + target.m_Abi);
        }
        if (target.m_MinApi > 0 && requestedApi > 0 && target.m_MinApi > requestedApi)
        {
            return Internal::PackageError("PKG0002", "Veyl target SDK min_api (" + std::to_string(target.m_MinApi) +
                                                         ") exceeds requested Android API (" +
                                                         std::to_string(requestedApi) + ")");
        }
    }
    return {};
}

auto ResolveVeylSdkPair(const std::string& target, std::uint32_t requestedApi) -> std::expected<VeylSdkPair, Error>
{
    return SdkFor(target, requestedApi);
}

auto TryPrepareProjectInputs(Graph& graph, bool release, const std::string& target)
    -> std::expected<ProjectArtifacts, Error>
{
    const auto& owner = graph.m_Packages.at(graph.m_Entry);
    const auto& options = *graph.m_ProjectInputs.at(graph.m_Entry);
    const auto k_Sdk = SdkFor(target, 0);
    if (!k_Sdk)
    {
        return std::unexpected(k_Sdk.error());
    }
    const bool k_Cross = (target != HostTarget().m_Name);
    const bool k_Embed = options.m_Assets == ProjectInputs::Assets::Embed ||
                         (options.m_Assets == ProjectInputs::Assets::Profile && release);
    const auto k_Relative =
        k_Cross ? (Fs::path(".agni/veyl") / (release ? "release" : "dev") / target)
                : (Fs::path(".agni/veyl") / (release ? "release" : "dev"));
    if (auto ok = TryRequireNoLinks(owner.m_Root, k_Relative, "Veyl build directory"); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    const auto k_Cache = owner.m_Root / k_Relative;
    std::error_code ec;
    Fs::create_directories(k_Cache, ec);
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    auto lock = FileLock::TryAcquire(k_Cache / "generation.lock");
    if (!lock)
    {
        return Internal::PackageError("", lock.error());
    }
    const auto k_Pointer = k_Cache / "current.json";
    Json current;
    std::optional<Fs::path> previous;
    const auto k_Generator = GeneratorKey(options, *k_Sdk, target, k_Embed);
    if (!k_Generator)
    {
        return std::unexpected(k_Generator.error());
    }
    bool intact = false;
    std::string before;
    const auto k_Artifacts = [&](const Fs::path& revision, bool cached, std::vector<std::string> deps)
    {
        ProjectArtifacts out;
        out.m_Runtime = k_Sdk->m_Target.m_Runtime;
        out.m_Bundle = k_Embed ? Fs::path{} : revision / "bundle.uib";
        out.m_Cache = k_Cross ? k_Cache.parent_path().parent_path() : k_Cache.parent_path();
        out.m_Cached = cached;
        out.m_Phase = "veyl";
        out.m_Target = target;
        out.m_HostSdkId = k_Sdk->m_Host.m_IdentityDigest;
        out.m_TargetSdkId = k_Sdk->m_Target.m_IdentityDigest;
        out.m_LinkMode = k_Sdk->m_Target.m_LinkMode;
        out.m_SingleGraph = k_Sdk->m_Target.m_SingleGraph;
        out.m_DepInputs = std::move(deps);
        return out;
    };
    std::optional<Fs::path> revision;
    if (Fs::is_regular_file(k_Pointer, ec) && !ec)
    {
        // A missing or damaged local cache is a miss, never permission to use
        // stale output.
        bool cacheOk = false;
        if (auto pointerText = ReadFileText(k_Pointer, 16384))
        {
            if (auto currentOutcome = TryParseJson(*pointerText); currentOutcome.m_Value)
            {
                current = std::move(*currentOutcome.m_Value);
                auto revRes = VeylCache::Generation(k_Cache, current, "revision");
                auto prevRes = VeylCache::Generation(k_Cache, current, "sources");
                if (revRes && prevRes)
                {
                    revision = std::move(*revRes);
                    previous = std::move(*prevRes);
                    cacheOk = true;
                    if (revision)
                    {
                        if (auto inputs = Inputs(owner, options, *revision, *k_Generator))
                        {
                            before = std::move(*inputs);
                        }
                        else
                        {
                            cacheOk = false;
                        }
                    }
                    if (cacheOk && revision && previous)
                    {
                        auto revHash = VeylCache::TreeHash(*revision);
                        auto bindHash = VeylCache::TreeHash(*previous / "src");
                        if (revHash && bindHash)
                        {
                            intact = VeylCache::Matches(current, "outputs", *revHash) &&
                                     VeylCache::Matches(current, "bindings", *bindHash);
                        }
                        else
                        {
                            cacheOk = false;
                        }
                    }
                }
            }
        }
        if (!cacheOk)
        {
            previous.reset();
        }
    }
    if (intact && VeylCache::Matches(current, "inputs", before))
    {
        if (auto ok = AttachAndVerify(graph, k_Sdk->m_Host.m_PackageVersion, *previous / "src"); !ok)
        {
            return std::unexpected(ok.error());
        }
        if (auto ok = TryIndexSymbols(owner, options.m_Module, *revision, *previous / "src"); !ok)
        {
            return Internal::PackageError("", ok.error());
        }
        auto cachedDeps = CollectDeps(*revision);
        return k_Artifacts(*revision, true, cachedDeps ? std::move(*cachedDeps) : std::vector<std::string>{});
    }
    auto next = current.IntegerAt("revision").value_or(0);
    if (next < 0 || next == std::numeric_limits<int64_t>::max())
    {
        next = 0;
    }
    while (!Fs::create_directory(k_Cache / std::to_string(++next), ec))
    {
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (next == std::numeric_limits<int64_t>::max())
        {
            return Internal::PackageError("PKG0003", "no Veyl generation directory available");
        }
    }
    const auto k_Fresh = k_Cache / std::to_string(next);
    struct Unpublished
    {
        Fs::path m_Path;
        ~Unpublished() noexcept
        {
            if (!m_Path.empty())
            {
                RemoveTreeOrWarn(m_Path);
            }
        }
    } cleanup{k_Fresh};

    // The discovery pass never emits wrappers. External style-only edits can use
    // its bundle directly when the complete generator inputs still match.
    const bool k_Reusable = intact && !k_Embed && VeylCache::Matches(current, "generator", *k_Generator);
    const bool k_Discover = k_Reusable || before.empty();
    if (auto ok = Generate(owner, options, *k_Sdk, k_Fresh, k_Embed, !k_Discover); !ok)
    {
        return std::unexpected(ok.error());
    }
    const auto k_Discovered = Inputs(owner, options, k_Fresh, *k_Generator);
    if (!k_Discovered)
    {
        return std::unexpected(k_Discovered.error());
    }
    bool reuse = false;
    if (k_Reusable && before == *k_Discovered)
    {
        auto freshMeta = VeylCache::TreeHash(k_Fresh / "meta");
        auto prevMeta = VeylCache::TreeHash(*revision / "meta");
        if (!freshMeta)
        {
            return std::unexpected(freshMeta.error());
        }
        if (!prevMeta)
        {
            return std::unexpected(prevMeta.error());
        }
        reuse = (*freshMeta == *prevMeta);
        if (reuse && !options.m_Models.empty())
        {
            auto freshModels = VeylCache::TreeHash(k_Fresh / "models");
            auto prevModels = VeylCache::TreeHash(*revision / "models");
            if (!freshModels)
            {
                return std::unexpected(freshModels.error());
            }
            if (!prevModels)
            {
                return std::unexpected(prevModels.error());
            }
            reuse = (*freshModels == *prevModels);
        }
    }
    if (!reuse && (k_Discover || before != *k_Discovered))
    {
        // First build, a contract edit or a newly discovered dependency.
        Fs::remove_all(k_Fresh, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        Fs::create_directory(k_Fresh, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (auto ok = Generate(owner, options, *k_Sdk, k_Fresh, k_Embed, true); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    std::string signature;
    if (reuse)
    {
        signature = *current.StringAt("bindings");
    }
    else
    {
        auto hash = VeylCache::TreeHash(k_Fresh / "src");
        if (!hash)
        {
            return std::unexpected(hash.error());
        }
        signature = std::move(*hash);
    }
    bool same = reuse;
    if (!same && previous && Fs::is_directory(*previous / "src", ec) && !ec)
    {
        auto prevHash = VeylCache::TreeHash(*previous / "src");
        if (!prevHash)
        {
            return std::unexpected(prevHash.error());
        }
        same = (*prevHash == signature);
    }
    const auto k_Src = Fs::canonical((same ? *previous : k_Fresh) / "src", ec);
    if (ec)
    {
        return Internal::PackageError("", ec.message());
    }
    if (auto ok = TryIndexSymbols(owner, options.m_Module, k_Fresh, k_Src); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    if (auto ok = AttachAndVerify(graph, k_Sdk->m_Host.m_PackageVersion, k_Src,
                                  !same || !options.m_Models.empty() ? k_Fresh : Fs::path{});
        !ok)
    {
        return std::unexpected(ok.error());
    }
    auto freshDeps = CollectDeps(k_Fresh);
    if (!freshDeps)
    {
        return std::unexpected(freshDeps.error());
    }
    auto update = Json::Object();
    update.Set("revision", Json::Number(next));
    update.Set("sdk_version", Json::String(k_Sdk->m_Host.m_PackageVersion));
    update.Set("host_sdk_id", Json::String(k_Sdk->m_Host.m_IdentityDigest));
    update.Set("target_sdk_id", Json::String(k_Sdk->m_Target.m_IdentityDigest));
    update.Set("target", Json::String(k_Sdk->m_Target.m_Target));
    update.Set("abi", Json::String(k_Sdk->m_Target.m_Abi));
    update.Set("min_api", Json::Number(static_cast<int64_t>(k_Sdk->m_Target.m_MinApi)));
    update.Set("link_mode", Json::String(k_Sdk->m_Target.m_LinkMode == VeylLinkMode::Static ? "static" : "shared"));
    update.Set("single_graph", Json::Boolean(k_Sdk->m_Target.m_SingleGraph));
    update.Set("rhift_version", Json::String(k_Sdk->m_Target.m_RhiftVersion));
    update.Set("deps_count", Json::Number(static_cast<int64_t>(freshDeps->size())));
    update.Set("sources", Json::Number(same ? *current.IntegerAt("sources") : next));
    update.Set("generator", Json::String(*k_Generator));
    const auto k_RecheckGen = GeneratorKey(options, *k_Sdk, target, k_Embed);
    if (!k_RecheckGen)
    {
        return std::unexpected(k_RecheckGen.error());
    }
    const auto k_RecheckInputs = Inputs(owner, options, k_Fresh, *k_Generator);
    if (!k_RecheckInputs)
    {
        return std::unexpected(k_RecheckInputs.error());
    }
    if (*k_RecheckGen != *k_Generator || *k_RecheckInputs != *k_Discovered)
    {
        return Internal::PackageError("PKG0002", "Veyl inputs changed during generation. Run the build again.");
    }
    update.Set("inputs", Json::String(*k_Discovered));
    auto freshHash = VeylCache::TreeHash(k_Fresh);
    if (!freshHash)
    {
        return std::unexpected(freshHash.error());
    }
    update.Set("outputs", Json::String(*freshHash));
    update.Set("bindings", Json::String(signature));
    if (auto ok = WriteAtomic(k_Pointer, update.Dump()); !ok)
    {
        return std::unexpected(ok.error());
    }
    cleanup.m_Path.clear();
    return k_Artifacts(k_Fresh, false, std::move(*freshDeps));
}

} // namespace Agni::Project
