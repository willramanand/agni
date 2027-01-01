#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

enum class CrossLinkFlavor
{
    ElfGnu,
    CoffGnu
};

enum class CrossProductKind
{
    Executable,
    SharedLibrary,
    StaticArchive,
    TestExecutable
};

struct CrossLinkTarget
{
    std::string m_Profile;
    std::string m_Triple;
    std::string m_Os;
    std::string m_Arch;
    // Empty = derive from target architecture (e.g. /lib/ld-linux-aarch64.so.1).
    std::string m_DynamicInterpreter;
};

struct CrossLinkTools
{
    std::filesystem::path m_Clang;
    std::filesystem::path m_Lld;
    std::filesystem::path m_Archiver;
};

struct CrossLinkSdk
{
    std::filesystem::path m_Sysroot;
    std::vector<std::filesystem::path> m_LibraryRoots;
    // Optional override; falls back to target/architecture default.
    std::string m_DynamicInterpreter;
};

struct CrossLinkEnvironment
{
    std::vector<std::string> m_UnsetVars;
    std::vector<std::pair<std::string, std::string>> m_SetVars;
};

struct CrossLinkOptions
{
    CrossLinkTarget m_Target;
    CrossLinkFlavor m_Flavor = CrossLinkFlavor::ElfGnu;
    CrossProductKind m_Kind = CrossProductKind::Executable;
    CrossLinkTools m_Tools;
    CrossLinkSdk m_Sdk;
    // Optional Clang resource directory (-resource-dir=...) for bundled/hermetic builds.
    std::filesystem::path m_ResourceDir;
    // Ordered link inputs (objects, archives, and optional --whole-archive / --no-whole-archive markers).
    std::vector<std::string> m_Objects;
    std::filesystem::path m_Output;
    std::filesystem::path m_ResponseFile;
    // Private directory used to flatten archive inputs when building StaticArchive.
    std::filesystem::path m_ArchiveStagingDir;
    // Optional SONAME for SharedLibrary (defaults to m_Output.filename().string()).
    std::string m_Soname;
    // Optional linker version script for controlled DSO exports (ElfGnu).
    std::filesystem::path m_VersionScript;
    // Optional PE/COFF import library output (-Wl,--out-implib,...) for CoffGnu SharedLibrary.
    std::filesystem::path m_ImportLibOutput;
    // Optional module definition (.def) file for CoffGnu SharedLibrary exports.
    std::filesystem::path m_DefFile;
    // Optional extra linker flags (passed verbatim via -Xlinker so commas stay intact).
    std::vector<std::string> m_ExtraLinkerArgs;
    std::vector<std::string> m_UndefinedSymbols;
    bool m_UseBuildId = true;
    bool m_GcSections = true;
    // When true, validate input object/archive machine types before planning.
    bool m_ValidateInputMachines = false;
    // Optional ambient environment variable names (e.g. from the current process) so any
    // PKG_CONFIG_* variable is explicitly stripped.
    std::vector<std::string> m_AmbientEnvNames;
};

struct CrossLinkInvocation
{
    std::vector<std::string> m_Arguments;
    CrossLinkEnvironment m_Environment;
    std::filesystem::path m_ResponseFile;
    bool m_UsedResponseFile = false;
};

[[nodiscard]]
auto DefaultDynamicInterpreter(std::string_view arch) -> std::string;

[[nodiscard]]
auto CollectAmbientCrossEnvNames() -> std::vector<std::string>;

[[nodiscard]]
auto SanitizedCrossLinkEnv(const std::vector<std::string>& ambientNames = {}) -> CrossLinkEnvironment;

// Rejects Windows COFF linkers (lld-link), Mach-O linkers (ld64.lld), and empty paths.
[[nodiscard]]
auto IsGnuElfLinkerPath(const std::filesystem::path& linkerPath) -> bool;

// Accepts GNU/MinGW LLD drivers (ld.lld, ld.lld.exe, lld, lld.exe, lld-*) for Windows CoffGnu;
// rejects MSVC linkers (lld-link, link.exe), Mach-O (ld64.lld), wasm-ld, and empty paths.
[[nodiscard]]
auto IsGnuCoffLinkerPath(const std::filesystem::path& linkerPath) -> bool;

// Builds a real GNU/Linux ELF (ElfGnu) or Windows GNU/UCRT COFF (CoffGnu) cross-link or
// deterministic static-archive command. Always uses GNU response-file quoting (even on
// Windows hosts) and never replays host captured link lines or leaks host include/library/
// pkg-config/LINK env vars.
[[nodiscard]]
auto PlanCrossLink(const CrossLinkOptions& options) -> std::expected<CrossLinkInvocation, std::string>;

struct OutputNamingRequest
{
    std::filesystem::path m_StateRoot = ".agni";
    std::string m_ModuleName;
    std::string m_TargetName;
    std::string m_TargetOs;
    std::string m_Profile;
    bool m_IsForeignTarget = false;
    bool m_EmitObj = false;
    // "", "static", "shared", "reloadable".
    std::string m_LibraryKind;
};

[[nodiscard]]
auto DefaultOutputFilename(std::string_view moduleName, std::string_view targetOs, std::string_view libraryKind)
    -> std::string;

// Keeps native default paths untouched; isolates foreign target builds under
// `<stateRoot>/build/<target>/<profile>/` and never appends `.exe` to Linux ELF outputs.
[[nodiscard]]
auto ResolveDefaultOutputPath(const OutputNamingRequest& request) -> std::filesystem::path;

struct ExplicitOutputClaim
{
    std::filesystem::path m_Destination;
    std::string m_OwnerLabel;
    bool m_CaseInsensitive = false;
};

// Detects concurrent explicit destination conflicts (including sidecars).
[[nodiscard]]
auto DetectOutputDestinationConflicts(const std::vector<ExplicitOutputClaim>& claims)
    -> std::expected<void, std::string>;

} // namespace Agni
