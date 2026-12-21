#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace Agni::Project
{

// R6a.9e (D-C236 / D-C237): one `[c-import.<name>]` table. `header` /
// `includes` are canonical paths inside the package root; `module` is the
// import path (`c::<name>` by default) with
// `::` segments; `defines` are bind-c `NAME` / `NAME=VALUE` texts.
struct CImport
{
    std::string m_Name, m_Module;
    std::filesystem::path m_Header;
    std::vector<std::filesystem::path> m_Includes;
    // Slice 3 (D793): read-only roots (`-isystem`: declarations there are not
    // bound) and libclang's builtin headers (stddef.h, D795). `includes` /
    // `system_includes` entries are package-relative or env-rooted
    // (`${NAME}/sub`, canonical, never above $NAME).
    std::vector<std::filesystem::path> m_SystemIncludes;
    // The canonical `${NAME}` value of each env-rooted entry (no duplicates):
    // what bind-c is confined to for those entries (HX1.7), since an entry itself
    // re-canonicalizes to itself.
    std::vector<std::filesystem::path> m_EnvBases;
    bool m_ClangBuiltins = false;
    std::vector<std::string> m_Defines;
    // CI.3 (D-CI3-1): bind-c `--dylib-table` name (empty = no table).
    std::string m_DylibTable;
};
// Slice 3 (D791): one `[[c_import]]` row of agni.lock: a table's generated
// output for one target. `headers` = BLAKE3 over the package-local inputs
// bind-c opened (root-relative path + digest; SDK / system roots excluded: they
// differ per machine), `output` = BLAKE3 of the `.agni`.
struct CImportLock
{
    std::string m_Name, m_Target, m_Headers, m_Output;
    int64_t m_Generator = 0;
    // CI.1: a vendored table out of date since `bind-c --vendor`: "headers"
    // (package-local headers no longer match the digests its vendored manifest
    // recorded) or "options" (its
    // `[c-import]` config no longer matches the manifest's options digest); "" =
    // current. Not written to the lock: the row keeps the vendored digest,
    // `--locked` fails PKG0007 naming the kind, a plain build warns. A cache
    // table (`check --locked` only) can be "options" too: its config changed
    // since the last build (`vendored` false: the hint is `build`).
    std::string m_Stale;
    bool m_Vendored = false;
    // A vendored manifest from before CI.1 (no options digest): its options are
    // not checked.
    bool m_OptionsUnchecked = false;
};
inline constexpr size_t k_MaxCImportLockEntries = 1024;
// G0.3 Phase 2A: declarative `[c-interop]`, `[c-interop.target.<t>]`,
// `[c-interop.<name>]`. NOLINTNEXTLINE(bugprone-exception-escape): std::map
// move allocates on MSVC
struct CInteropConfig
{
    std::vector<std::string> m_IncludeDirs;
    std::vector<std::string> m_SystemIncludes;
    std::vector<std::string> m_Defines;
    std::vector<std::string> m_Libs;
    std::vector<std::string> m_LibraryDirs;
    std::vector<std::string> m_PkgConfig;
    std::map<std::string, std::string> m_Headers; // alias -> header spec ("h.h" or "<h.h>")
    std::string m_Header;                         // [c-interop.<name>] header spec
    std::string m_Module;                         // optional override module ("c::<name>" default)
    std::string m_Overlay;
    std::optional<bool> m_ClangBuiltins;
    std::string m_StripPrefix;
    std::string m_DylibTable;
};
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CInteropSpec
{
    CInteropConfig m_Base;
    std::map<std::string, CInteropConfig> m_Targets;
    std::map<std::string, CInteropConfig> m_Named;
    std::map<std::string, std::map<std::string, CInteropConfig>> m_NamedTargets;
    bool m_Present = false;
};
inline constexpr size_t k_MaxCImportTargetBytes = 64;
// VG G3a/G3b (PK.2 / PK.2b): `[c-source.<name>]` host C / C++ library source
// definition. Typed fields only (no arbitrary cflags / script hooks). Untrusted
// manifest bounds below. NOLINTNEXTLINE(bugprone-exception-escape): std::map
// move allocates on MSVC
struct CSource
{
    std::string m_Name;
    std::string m_Lang = "c"; // "c" or "c++"
    std::string m_StdVer;     // "c99"|"c11"|"c17"|"c23" (default c11) / "c++17"|"c++20"
    std::string m_Git, m_Rev;
    std::filesystem::path m_Path, m_Subdir;
    std::vector<std::filesystem::path> m_Files;
    std::vector<std::filesystem::path> m_Includes;
    std::map<std::string, std::string> m_Defines;
    std::vector<std::filesystem::path> m_Headers;
    std::string m_Module;
    std::string m_License;
    std::filesystem::path m_Notice;
    std::map<std::string, std::vector<std::string>> m_Links;
    std::string m_Feature;
    std::string m_SymbolPrefix;
};
struct CSourceLock
{
    std::string m_Name, m_Source, m_Git, m_Rev, m_Checksum, m_License, m_Notice;
};
inline constexpr size_t k_MaxCSources = 32;
inline constexpr size_t k_MaxCSourceFiles = 256;
inline constexpr size_t k_MaxCSourceIncludes = 64;
inline constexpr size_t k_MaxCSourceDefines = 128;
inline constexpr size_t k_MaxCSourceDefineBytes = 1024;
inline constexpr size_t k_MaxCSourceTotalBytes = size_t{64} * 1024;
inline constexpr size_t k_MaxCSourceLockEntries = 256;
// Bounds on `[c-import.*]` (untrusted manifest, D985): tables, include roots,
// defines, one define's bytes, and every c-import string together.
inline constexpr size_t k_MaxCImports = 64;
inline constexpr size_t k_MaxCImportIncludes = 64;
inline constexpr size_t k_MaxCImportDefines = 256;
inline constexpr size_t k_MaxCImportDefineBytes = 1024;
inline constexpr size_t k_MaxCImportTotalBytes = size_t{64} * 1024;

} // namespace Agni::Project
