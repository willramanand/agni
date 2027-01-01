#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "link/CrossLinkPlan.hpp"

namespace Agni
{

inline constexpr int k_DefaultAndroidApi = 28;
inline constexpr int k_MinSupportedAndroidApi = 21;
inline constexpr int k_MaxSupportedAndroidApi = 99;
inline constexpr std::uint64_t k_AndroidElfMaxPageSizeBytes = 16384;

enum class AndroidProductKind
{
    StaticArchive,
    SharedLibrary,
    Executable,
    TestExecutable,
    ReloadableLibrary
};

struct AndroidLinkError
{
    std::string m_Reason;
    std::string m_Message;

    [[nodiscard]]
    auto Format() const -> std::string;
};

struct AndroidLinkTarget
{
    std::string m_Profile;
    std::string m_Os;
    std::string m_Arch;
    std::string m_Abi;
    int m_ApiLevel = 0;
    std::string m_ApiLevelOrigin;
};

struct AndroidLinkTools
{
    std::filesystem::path m_NdkRoot;
    std::filesystem::path m_Clang;
    std::filesystem::path m_Lld;
    std::filesystem::path m_Archiver;
    std::filesystem::path m_Strip;
    std::filesystem::path m_Readelf;
    std::filesystem::path m_Nm;
};

struct AndroidLinkSdk
{
    std::filesystem::path m_Sysroot;
    std::vector<std::filesystem::path> m_LibraryRoots;
    std::string m_NdkRevision;
    int m_MinSupportedApi = k_MinSupportedAndroidApi;
    int m_MaxSupportedApi = k_MaxSupportedAndroidApi;
};

struct AndroidLinkOptions
{
    AndroidLinkTarget m_Target;
    AndroidProductKind m_Kind = AndroidProductKind::SharedLibrary;
    AndroidLinkTools m_Tools;
    AndroidLinkSdk m_Sdk;
    std::vector<std::string> m_Objects;
    std::filesystem::path m_Output;
    std::filesystem::path m_ResponseFile;
    std::filesystem::path m_ArchiveStagingDir;
    std::string m_Soname;
    std::filesystem::path m_VersionScript;
    std::filesystem::path m_EmitHeader;
    std::string m_AbiFingerprint;
    std::vector<std::string> m_ExtraLinkerArgs;
    std::vector<std::string> m_UndefinedSymbols;
    std::string m_Sanitize;
    bool m_LtoEnabled = false;
    bool m_PgoEnabled = false;
    bool m_CoverageEnabled = false;
    bool m_UseBuildId = true;
    bool m_GcSections = true;
    bool m_ValidateInputMachines = true;
    bool m_CheckNoMainInStatic = false;
    bool m_ExplicitApiRequired = false;
    std::vector<std::string> m_AmbientEnvNames;
};

struct AndroidLinkInvocation
{
    std::vector<std::string> m_Arguments;
    CrossLinkEnvironment m_Environment;
    std::filesystem::path m_ResponseFile;
    std::string m_ApiQualifiedTriple;
    std::string m_Soname;
    bool m_UsedResponseFile = false;
};

struct AndroidArtifactBundlePaths
{
    std::filesystem::path m_DeveloperOutput;
    std::filesystem::path m_PackagedStripped;
    std::filesystem::path m_UnstrippedSymbols;
    std::filesystem::path m_Header;
    std::filesystem::path m_Manifest;
};

[[nodiscard]]
auto AndroidAbiForArch(std::string_view arch) -> std::string_view;

[[nodiscard]]
auto AndroidBaseTripleForArch(std::string_view arch) -> std::string_view;

[[nodiscard]]
auto AndroidApiQualifiedTriple(std::string_view arch, int apiLevel) -> std::expected<std::string, AndroidLinkError>;

[[nodiscard]]
auto AndroidSysrootIncludeDirs(const std::filesystem::path& sysroot, std::string_view arch)
    -> std::vector<std::filesystem::path>;

[[nodiscard]]
auto IsAndroidPlatformStubLibrary(std::string_view pathOrName) -> bool;

[[nodiscard]]
auto IsForbiddenAndroidCrtObject(std::string_view pathOrName) -> bool;

[[nodiscard]]
auto SanitizedAndroidLinkEnv(const std::vector<std::string>& ambientNames = {}) -> CrossLinkEnvironment;

// Plans an Android NDK static archive (`llvm-ar rcsD`) or shared library (`clang -shared`).
// Never passes glibc startup objects, Linux PT_INTERP, Windows SDK libs, or GNU linker scripts.
// Rejects LTO, PGO, coverage, unsupported sanitizers, and executable/reloadable products.
[[nodiscard]]
auto PlanAndroidLink(const AndroidLinkOptions& options) -> std::expected<AndroidLinkInvocation, AndroidLinkError>;

// Builds an argv command to strip a validated unstripped DSO into a separate packaged file.
// Refuses identical source/destination paths so unstripped symbols are never destroyed in place.
[[nodiscard]]
auto PlanAndroidStrip(const std::filesystem::path& llvmStrip, const std::filesystem::path& unstrippedInput,
                      const std::filesystem::path& strippedOutput)
    -> std::expected<std::vector<std::string>, AndroidLinkError>;

// Computes distinct non-overlapping paths for developer output, packaged stripped DSO,
// unstripped debug symbols, generated header, and artifact manifest JSON.
[[nodiscard]]
auto ResolveAndroidBundlePaths(const std::filesystem::path& developerOutput, bool isShared,
                               const std::filesystem::path& emitHeader = {},
                               const std::filesystem::path& packagedRoot = {},
                               const std::filesystem::path& symbolsRoot = {}) -> AndroidArtifactBundlePaths;

// Returns missing sidecar files for an Android artifact bundle (used to repair deleted
// headers, manifests, stripped outputs, or unstripped symbols instead of false cache hits).
[[nodiscard]]
auto MissingAndroidSidecars(const AndroidArtifactBundlePaths& paths, bool requirePackaged, bool requireSymbols,
                            bool requireHeader, bool requireManifest) -> std::vector<std::filesystem::path>;

// Verifies an emitted C header contains the expected ABI fingerprint symbol text.
[[nodiscard]]
auto VerifyAndroidHeaderAbiFingerprint(const std::filesystem::path& headerPath, std::string_view abiSymbol)
    -> std::expected<void, AndroidLinkError>;

} // namespace Agni
