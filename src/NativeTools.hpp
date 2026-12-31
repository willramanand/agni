#pragma once

#include "config.hpp"
#include "platform/Environment.hpp"
#include "platform/ToolState.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Agni::NativeTools
{
namespace Fs = std::filesystem;

// Shared with stdlib resolution. A copied executable never uses build-machine paths.
auto Development() -> bool;

#ifdef _WIN32
struct WindowsSdk
{
    std::vector<Fs::path> m_Libraries{};
    std::vector<Fs::path> m_Includes{};
};
auto InstalledWindowsSdk() -> const WindowsSdk&;
#endif

inline auto Regular(const Fs::path& path, bool preserveLeaf = false) -> Fs::path
{
    std::error_code ec;
    if (!path.is_absolute() || !Fs::is_regular_file(path, ec))
    {
        return {};
    }
    // Multicall binaries (ld.lld -> lld, llvm-ar, llvm-symbolizer) dispatch by argv[0].
    auto const k_Resolved = Fs::canonical(preserveLeaf ? path.parent_path() : path, ec);
    if (ec || !k_Resolved.is_absolute())
    {
        return {};
    }
    return preserveLeaf ? k_Resolved / path.filename() : k_Resolved;
}

inline auto SelectTool(const char* key, const char* configured, const char* windows, const char* linuxName) -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue(key); k_Requested && *k_Requested)
    {
        return Regular(**k_Requested, true);
    }
    if (Development())
    {
        return Regular(configured, true);
    }
#ifdef _WIN32
    (void)linuxName;
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_Root = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    return k_Root.is_absolute() ? Regular(k_Root / "LLVM" / "bin" / windows, true) : Fs::path{};
#elif defined(__linux__)
    (void)windows;
    if (auto file = Regular(Fs::path("/usr/lib/llvm-23/bin") / linuxName, true); !file.empty())
    {
        return file;
    }
    return Regular(Fs::path("/usr/bin") / (std::string(linuxName) + "-23"), true);
#else
    (void)windows;
    (void)linuxName;
    return {};
#endif
}

inline auto Clang() -> Fs::path
{
    return SelectTool("AGNI_CLANG", AGNI_CLANG_PATH, "clang.exe", "clang");
}
inline auto Linker() -> Fs::path
{
    return SelectTool("AGNI_LLD", AGNI_LINKER_PATH, "lld-link.exe", "ld.lld");
}
inline auto Archiver() -> Fs::path
{
#ifdef _WIN32
    return Linker(); // lld-link /lib
#else
    return SelectTool("AGNI_LLVM_AR", AGNI_ARCHIVER_PATH, "", "llvm-ar");
#endif
}
inline auto Symbolizer() -> Fs::path
{
    return SelectTool("AGNI_LLVM_SYMBOLIZER", AGNI_LLVM_SYMBOLIZER_PATH, "llvm-symbolizer.exe", "llvm-symbolizer");
}
inline auto ProfData() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_LLVM_PROFDATA");
        k_Requested && *k_Requested && !(*k_Requested)->empty())
    {
        return Regular(**k_Requested, true);
    }
    if (Development())
    {
#ifdef _WIN32
        constexpr const char* k_Name = "llvm-profdata.exe";
#else
        constexpr const char* k_Name = "llvm-profdata";
#endif
        if (const auto k_Clang = Regular(Clang()); !k_Clang.empty())
        {
            if (auto file = Regular(k_Clang.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
    }
    return SelectTool("AGNI_LLVM_PROFDATA", "", "llvm-profdata.exe", "llvm-profdata");
}
inline auto LlvmCov() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_LLVM_COV");
        k_Requested && *k_Requested && !(*k_Requested)->empty())
    {
        return Regular(**k_Requested, true);
    }
    if (Development())
    {
#ifdef _WIN32
        constexpr const char* k_Name = "llvm-cov.exe";
#else
        constexpr const char* k_Name = "llvm-cov";
#endif
        if (const auto k_Clang = Regular(Clang()); !k_Clang.empty())
        {
            if (auto file = Regular(k_Clang.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
    }
    return SelectTool("AGNI_LLVM_COV", "", "llvm-cov.exe", "llvm-cov");
}
inline auto Lldb() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_LLDB");
        k_Requested && *k_Requested && !(*k_Requested)->empty())
    {
        return Regular(**k_Requested, true);
    }
    if (Development())
    {
#ifdef _WIN32
        constexpr const char* k_Name = "lldb.exe";
#else
        constexpr const char* k_Name = "lldb";
#endif
        if (const auto k_Clang = Regular(Clang()); !k_Clang.empty())
        {
            if (auto file = Regular(k_Clang.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
    }
    return SelectTool("AGNI_LLDB", "", "lldb.exe", "lldb");
}
inline auto LldbDap() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_LLDB_DAP");
        k_Requested && *k_Requested && !(*k_Requested)->empty())
    {
        return Regular(**k_Requested, true);
    }
    if (Development())
    {
#ifdef _WIN32
        constexpr const char* k_Name = "lldb-dap.exe";
#else
        constexpr const char* k_Name = "lldb-dap";
#endif
        if (const auto k_Clang = Regular(Clang()); !k_Clang.empty())
        {
            if (auto file = Regular(k_Clang.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
    }
    return SelectTool("AGNI_LLDB_DAP", "", "lldb-dap.exe", "lldb-dap");
}

inline auto Library(bool frontend, bool preserveLeaf = false) -> Fs::path
{
    const auto k_SelectFile = [preserveLeaf](const Fs::path& file)
    {
        return Regular(file, preserveLeaf);
    };
    const char* key = frontend ? "AGNI_LIBCLANG" : "AGNI_LLVM_LIBRARY";
    if (const auto k_Requested = TryEnvironmentValue(key); k_Requested && *k_Requested)
    {
        return k_SelectFile(**k_Requested);
    }
    if (Development())
    {
        return k_SelectFile(frontend ? AGNI_LIBCLANG_LIBRARY : AGNI_LLVM_LIBRARY);
    }
#ifdef _WIN32
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_Root = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    if (k_Root.is_absolute())
    {
        return k_SelectFile(k_Root / "LLVM" / "bin" / (frontend ? "libclang.dll" : "LLVM-C.dll"));
    }
#elif defined(__linux__)
    // A versioned prefix may use an unversioned .so symlink. Generic system directories
    // require a major-versioned file. Never pass a bare name to dlopen.
    const Fs::path k_Prefix = "/usr/lib/llvm-23/lib";
    if (auto path = k_SelectFile(k_Prefix / (frontend ? "libclang.so" : "libLLVM.so")); !path.empty())
    {
        return path;
    }
    for (const auto& dir : {k_Prefix, Fs::path("/usr/lib/x86_64-linux-gnu"), Fs::path("/usr/lib")})
    {
        for (const auto* name :
             {frontend ? "libclang-23.so" : "libLLVM-23.so", frontend ? "libclang-23.so.1" : "libLLVM-23.so.1",
              frontend ? "libclang.so.23.1" : "libLLVM.so.23.1", frontend ? "libclang.so.23" : "libLLVM.so.23"})
        {
            if (auto path = k_SelectFile(dir / name); !path.empty())
            {
                return path;
            }
        }
    }
#endif
    return {};
}

inline auto UseCapturedSdk() -> bool
{
    if (!Development())
    {
        return false;
    }
    const auto k_SameDriver = [](const char* key, const char* configured)
    {
        const auto k_Value = TryEnvironmentValue(key);
        return !k_Value || !*k_Value || (!(*k_Value)->empty() && Fs::path(**k_Value) == Fs::path(configured));
    };
    return k_SameDriver("AGNI_CLANG", AGNI_CLANG_PATH) && k_SameDriver("AGNI_LLD", AGNI_LINKER_PATH);
}

inline auto Identity(const Fs::path& file) -> std::string
{
    if (file.empty())
    {
        return "missing";
    }
    std::error_code ec;
    const auto k_Size = Fs::file_size(file, ec);
    if (ec)
    {
        return "missing";
    }
    const auto k_Stamp = Fs::last_write_time(file, ec);
    return ec ? "missing"
              : file.string() + "\n" + std::to_string(k_Size) + "\n" +
                    std::to_string(k_Stamp.time_since_epoch().count());
}

inline auto LoadedIdentity() -> std::string
{
    return Identity(Library(false)) + "\n" + Identity(Library(true));
}

// CMake records a delta against the plain link. Reuse its flag order but locate
// compiler-rt beside the selected host Clang. LLVM's two supported x64 layouts
// differ in where they encode the target (directory or filename).
inline auto ResourceRoot() -> Fs::path
{
    const auto k_Driver = Regular(Clang());
    return k_Driver.empty() ? Fs::path{} : k_Driver.parent_path().parent_path() / "lib/clang/23/lib";
}

inline auto RuntimeFile(const Fs::path& captured) -> Fs::path
{
    if (captured.empty() || UseCapturedSdk())
    {
        return captured;
    }
    const auto k_Root = ResourceRoot();
    if (k_Root.empty())
    {
        return {};
    }
    const auto k_Name = captured.filename().string();
#ifdef _WIN32
    for (const auto* dir : {"windows", "x86_64-pc-windows-msvc"})
    {
        if (auto file = Regular(k_Root / dir / k_Name); !file.empty())
        {
            return file;
        }
    }
#else
    auto generic = k_Name;
    if (const auto k_Pos = generic.find("-x86_64."); k_Pos != std::string::npos)
    {
        generic.erase(k_Pos, 7);
    }
    if (auto file = Regular(k_Root / "x86_64-unknown-linux-gnu" / generic); !file.empty())
    {
        return file;
    }
    if (auto file = Regular(k_Root / "x86_64-pc-linux-gnu" / generic); !file.empty())
    {
        return file;
    }
    if (const auto k_Pos = generic.rfind(".a"); k_Pos != std::string::npos)
    {
        return Regular(k_Root / "linux" / generic.insert(k_Pos, "-x86_64"));
    }
#endif
    return {};
}

inline auto ProfileRuntime() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_PROFILE_RUNTIME");
        k_Requested && *k_Requested && !(*k_Requested)->empty())
    {
        return Regular(**k_Requested);
    }
    const auto k_Root = ResourceRoot();
#ifdef _WIN32
    if (!k_Root.empty())
    {
        for (const auto* candidate : {"windows/clang_rt.profile-x86_64.lib",
                                      "x86_64-pc-windows-msvc/clang_rt.profile.lib", "windows/clang_rt.profile.lib"})
        {
            if (auto file = Regular(k_Root / candidate); !file.empty())
            {
                return file;
            }
        }
    }
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_ProgramFiles = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    if (k_ProgramFiles.is_absolute())
    {
        return Regular(k_ProgramFiles / "LLVM" / "lib" / "clang" / "23" / "lib" / "windows" /
                       "clang_rt.profile-x86_64.lib");
    }
#elif defined(__linux__)
    if (!k_Root.empty())
    {
        for (const auto* candidate :
#if defined(__aarch64__) || defined(_M_ARM64)
             {"aarch64-unknown-linux-gnu/libclang_rt.profile.a", "aarch64-pc-linux-gnu/libclang_rt.profile.a",
              "linux/libclang_rt.profile-aarch64.a"})
#else
             {"x86_64-unknown-linux-gnu/libclang_rt.profile.a", "x86_64-pc-linux-gnu/libclang_rt.profile.a",
              "linux/libclang_rt.profile-x86_64.a"})
#endif
        {
            if (auto file = Regular(k_Root / candidate); !file.empty())
            {
                return file;
            }
        }
    }
#else
    (void)k_Root;
#endif
    return {};
}

inline auto SanitizerArgument(std::string_view captured) -> std::optional<std::string>
{
    if (UseCapturedSdk())
    {
        return std::string(captured);
    }
    std::string_view prefix;
    for (const auto k_Marker : {"-wholearchive:", "--dynamic-list="})
    {
        if (captured.starts_with(k_Marker))
        {
            prefix = k_Marker;
            captured.remove_prefix(prefix.size());
            break;
        }
    }
    const Fs::path k_Path(captured);
    if (!k_Path.is_absolute())
    {
        return std::string(prefix) + std::string(captured);
    }
    auto const k_File = RuntimeFile(k_Path);
    if (k_File.empty())
    {
        return std::nullopt;
    }
    return std::string(prefix) + k_File.string();
}

inline auto SanitizerAvailable(const char* const* args) -> bool
{
    if (!*args)
    {
        return false;
    }
    for (; *args; ++args)
    {
        if (!SanitizerArgument(*args))
        {
            return false;
        }
    }
    return true;
}

// A timing report must never cause the first load of LLVM.
inline auto IsLlvmMapped() -> bool
{
    return IsLibraryMapped(Library(false));
}
} // namespace Agni::NativeTools
