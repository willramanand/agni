#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "toolchain/HostLayout.hpp"

namespace Agni::Toolchain
{

struct ScopedSubprocessEnv
{
    std::vector<std::string> m_UnsetKeys;
    std::vector<std::pair<std::string, std::string>> m_SetEntries;
    EnvMap m_EffectiveEnv;
};

// True for ambient compiler/linker search variables that contaminate bundled builds:
// LIB, LIBPATH, INCLUDE, CPATH, C_INCLUDE_PATH, CPLUS_INCLUDE_PATH, OBJC_INCLUDE_PATH,
// OBJCPLUS_INCLUDE_PATH, LIBRARY_PATH, LD_LIBRARY_PATH, LD_PRELOAD, DYLD_LIBRARY_PATH,
// DYLD_FALLBACK_LIBRARY_PATH, COMPILER_PATH, GCC_EXEC_PREFIX, LINK, _LINK_, CL, _CL_,
// and PKG_CONFIG_*.
[[nodiscard]]
auto IsImplicitCompilerEnvVar(std::string_view key) noexcept -> bool;

// True for OS essential environment variables preserved across bundled subprocesses:
// SystemRoot, WINDIR, COMSPEC, SystemDrive, TEMP, TMP, TMPDIR, HOME, USERPROFILE,
// HOMEDRIVE, HOMEPATH, LOCALAPPDATA, APPDATA, LANG, LC_*, TZ, TERM, PATH.
[[nodiscard]]
auto IsOsEssentialEnvVar(std::string_view key) noexcept -> bool;

// Builds a scoped subprocess environment compatible with `TryCaptureProcess`.
// - In `Bundled` mode: drops implicit compiler search variables (unless explicitly listed
//   in `preserveExplicit`), preserves OS essentials, and scopes `PATH` to `scopedPathPrefix`
//   plus OS system directories (never leaking ambient developer tool directories).
// - In `System` and `Development` modes: keeps ambient variables, optionally prepending
//   `scopedPathPrefix` to `PATH`.
// - `explicitOverrides` are always applied last.
[[nodiscard]]
auto BuildScopedSubprocessEnv(const EnvMap& ambientEnv, ToolchainMode mode,
                              const std::vector<std::string>& preserveExplicit = {},
                              const std::vector<std::filesystem::path>& scopedPathPrefix = {},
                              const std::vector<std::pair<std::string, std::string>>& explicitOverrides = {})
    -> ScopedSubprocessEnv;

} // namespace Agni::Toolchain
