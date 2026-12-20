#include "ffi/bind_c/Cache.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <system_error>

#include "base/Hash.hpp"
#include "ffi/bind_c/ClangFallback.hpp"
#include "ffi/bind_c/Libclang.hpp"
#include "ffi/CInteropConfig.hpp"
#include "native_tools.hpp"
#include "platform/Files.hpp"

namespace Agni::BindC
{
namespace
{
auto ClangBuiltinIncludeFromBinary(const fs::path& binOrLib) -> std::optional<fs::path>
{
    if (binOrLib.empty() || !binOrLib.is_absolute())
    {
        return std::nullopt;
    }
    const std::error_code k_Error;
    std::vector<fs::path> found;
    for (const fs::path& base :
         {binOrLib.parent_path().parent_path() / "lib" / "clang", binOrLib.parent_path() / "clang"})
    {
        if (!fs::is_directory(base, error))
        {
            continue;
        }
        for (fs::directory_iterator it(base, error), end; !error && it != end; it.increment(error))
        {
            if (fs::is_regular_file(it->path() / "include" / "stddef.h", error))
            {
                found.push_back(it->path() / "include");
            }
        }
    }
    if (found.empty())
    {
        return std::nullopt;
    }
    return *std::max_element(found.begin(), found.end(),
                             [](const fs::path& a, const fs::path& b)
                             {
                                 const auto k_Version = [](const fs::path& p)
                                 {
                                     const std::string k_Name = p.parent_path().filename().string();
                                     int number = 0;
                                     const auto k_Parsed =
                                         std::from_chars(k_Name.data(), k_Name.data() + k_Name.size(), number);
                                     return k_Parsed.ec == std::errc() ? number : 0;
                                 };
                                 return k_Version(a) < k_Version(b);
                             });
}

} // namespace

// D795: `<dir>/../lib/clang/<v>/include` (Windows bin/libclang.dll) or
// `<dir>/clang/<v>/include` (lib/libclang.so) holding stddef.h; the highest
// version wins. Path arithmetic only.
auto ClangBuiltinInclude(bool allowFallbackClang, std::string_view explicitClang) -> std::optional<fs::path>
{
    // Debian keeps Clang headers in the versioned LLVM prefix. Its libclang
    // symlink points outside that prefix into a multiarch library directory.
    // Only resource lookup uses the link name. Loading and hashing use its
    // target.
    const auto k_Selected = native_tools::library(true, /*preserve_leaf=*/true);
    if (const auto k_FromPrefix = ClangBuiltinIncludeFromBinary(k_Selected))
    {
        return k_FromPrefix;
    }
    const auto k_Resolved = LibclangPath();
    if (k_Resolved != k_Selected)
    {
        if (const auto k_FromLib = ClangBuiltinIncludeFromBinary(k_Resolved))
        {
            return k_FromLib;
        }
    }
    if (allowFallbackClang)
    {
        const std::string k_ClangExe = FallbackDetail::FindClangExecutable(explicitClang);
        if (!k_ClangExe.empty())
        {
            return ClangBuiltinIncludeFromBinary(CanonicalConfinedPath(fs::path(k_ClangExe)));
        }
    }
    return std::nullopt;
}

namespace
{
// rf1-c nit: the libclang identity in the cache key = BLAKE3 of its bytes
// (streamed), so an upgrade to a same-size build is a miss; still no load.
// Unreadable -> "?" (the load then fails).
auto HashLibclang(const fs::path& library) -> std::string
{
    std::ifstream file(library, std::ios::binary);
    if (!file)
    {
        return "?";
    }
    Hasher hasher;
    std::vector<char> chunk(size_t{1} << 20);
    while (file)
    {
        file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        hasher.Update(chunk.data(), static_cast<size_t>(file.gcount()));
    }
    return file.bad() ? std::string("?") : hasher.GetHexDigest();
}

// Review fix (perf): the digest streams the whole library (84 MB for
// libclang.dll), and a no-op `agni build` over a c-import pays it on every run.
// Memoized per library path by (size, mtime) in a one-line file beside the
// per-user cache secret: "<size> <mtime> <digest>". A hint only (any read
// problem, mismatch or unwritable directory -> hash again); the stat is taken
// before the read so a change during the hash can only cause a later miss.
auto StatStamp(const fs::path& library) -> std::string
{
    const std::error_code k_Error;
    const auto k_Size = fs::file_size(library, error);
    if (k_Error)
    {
        return {};
    }
    const auto k_Time = fs::last_write_time(library, error);
    if (k_Error)
    {
        return {};
    }
    return std::to_string(k_Size) + " " + std::to_string(k_Time.time_since_epoch().count());
}

auto ReadEnvPathNoThrow(const char* name) -> std::optional<fs::path>
{
#ifdef _WIN32
    const std::wstring k_Wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    const auto k_Status = _wdupenv_s(&value, &size, k_Wide.c_str());
    std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
    if (k_Status || !value || !*value)
    {
        return std::nullopt;
    }
    return fs::path(value);
#else
    const char* value = std::getenv(name);
    if (!value || !*value)
    {
        return std::nullopt;
    }
    return fs::path(value);
#endif
}

auto LocateCacheSecretDir() -> fs::path
{
    if (const auto k_File = ReadEnvPathNoThrow("AGNI_INTERNAL_CACHE_SECRET_FILE"))
    {
        if (!k_File->is_absolute() || !k_File->has_filename())
        {
            return {};
        }
        return k_File->parent_path();
    }
#ifdef _WIN32
    const auto k_Local = ReadEnvPathNoThrow("LOCALAPPDATA");
    if (!k_Local || !k_Local->is_absolute())
    {
        return {};
    }
    return *k_Local / "agni";
#else
    if (const auto xdg = ReadEnvPathNoThrow("XDG_CACHE_HOME"); xdg && xdg->is_absolute())
    {
        return *xdg / "agni";
    }
    const auto home = ReadEnvPathNoThrow("HOME");
    if (!home || !home->is_absolute())
    {
        return {};
    }
    return *home / ".cache" / "agni";
#endif
}

auto LibclangMemoFile(const fs::path& library) -> fs::path
{
    const fs::path k_Dir = LocateCacheSecretDir();
    if (k_Dir.empty())
    {
        return {}; // no locatable cache directory: no memo
    }
    return k_Dir / ("libclang-" + HashHex(library.generic_string()).substr(0, 16));
}

} // namespace

auto LibclangDigest() -> std::string
{
    static std::string memoPath; // per process: the key is computed twice on a miss
    static std::string memoDigest;
    const fs::path k_Library = LibclangPath();
    if (k_Library.string() == memoPath)
    {
        return memoDigest;
    }
    const std::string k_Stamp = StatStamp(k_Library);
    const fs::path k_File = k_Stamp.empty() ? fs::path() : LibclangMemoFile(k_Library);
    std::string digest;
    if (!k_File.empty())
    {
        std::ifstream memo(k_File, std::ios::binary);
        std::string line;
        // "<size> <mtime> <64 hex>": bounded read, never trusted beyond a matching
        // stamp.
        if (memo && std::getline(memo, line) && line.size() == k_Stamp.size() + 1 + 64 &&
            line.compare(0, k_Stamp.size() + 1, k_Stamp + " ") == 0 &&
            HexDigest(std::string_view(line).substr(k_Stamp.size() + 1)))
        {
            digest = line.substr(k_Stamp.size() + 1);
        }
    }
    if (digest.empty())
    {
        digest = HashLibclang(k_Library);
        if (!k_File.empty() && digest.size() == 64)
        {
            const std::error_code k_Error;
            fs::create_directories(k_File.parent_path(), error);
            const fs::path k_Temporary = k_File.string() + ".tmp";
            {
                std::ofstream out(k_Temporary, std::ios::binary | std::ios::trunc);
                out << k_Stamp << " " << digest << "\n";
            }
            fs::rename(k_Temporary, k_File, error);
            if (k_Error)
            {
                fs::remove(k_Temporary, error);
            }
        }
    }
    memoPath = k_Library.string();
    memoDigest = digest;
    return digest;
}

// R6a.9c cache key: generator version, target, module, header name, root count,
// defines, libclang content digest (a toolchain change is a miss without
// loading it) and every opened header's root index, relative path and digest.
// Length-prefixed fields, so no two option lists hash alike. RF1.k (Rhift
// F-019, D-C372): content only, no absolute root path or libclang path / mtime
// (libclang by content digest), so the same headers bound from another (temp)
// directory or machine give the same key.
auto CacheKey(const Options& options, const std::vector<fs::path>& roots, const std::vector<ManifestInput>& inputs)
    -> std::string
{
    Hasher hasher;
    const auto k_Field = [&](std::string_view value)
    {
        hasher.Update(std::to_string(value.size()));
        hasher.Update(":");
        hasher.Update(value);
    };
    k_Field("crux-bind-c");
    k_Field(std::to_string(k_GeneratorVersion));
    k_Field(options.m_Target);
    k_Field(options.m_Module);
    k_Field(options.m_Header.filename().generic_string());
    k_Field(options.m_Sysroot ? "sysroot" : "no-sysroot");
    k_Field(std::to_string(options.m_SystemIncludes.size()));
    k_Field(std::to_string(roots.size()));
    k_Field(std::to_string(options.m_Defines.size()));
    for (const std::string& define : options.m_Defines)
    {
        k_Field(define);
    }
    k_Field(options.m_OverlayDigest);
    if (options.m_Com)
    {
        k_Field("com"); // absent otherwise: non-COM cache keys stay as before
        if (!options.m_ComImplement.empty())
        {
            k_Field("com-implement");
            k_Field(std::to_string(options.m_ComImplement.size()));
            for (const std::string& name : options.m_ComImplement)
            {
                k_Field(name);
            }
        }
    }
    if (!options.m_StripPrefix.empty())
    {
        k_Field("strip-prefix");
        k_Field(options.m_StripPrefix);
    }
    if (!options.m_DylibTable.empty())
    {
        k_Field("dylib-table"); // absent otherwise: existing cache keys stay as before
        k_Field(options.m_DylibTable);
    }
    k_Field(LibclangDigest());
    k_Field(std::to_string(inputs.size()));
    for (const ManifestInput& input : inputs)
    {
        k_Field(std::to_string(input.m_Root));
        k_Field(input.m_Path);
        k_Field(input.m_Digest);
    }
    return hasher.GetHexDigest();
}

// CI.1 (D-CI1-2): the options alone (no libclang, no header bytes), so a
// vendored table can be checked against its current `[c-import]` config without
// libclang. Paths are spelled relative to the first --confine directory holding
// them (the package root under `build`, then each env root), so the digest is
// the same on every checkout; a path outside all of them counts by its filename
// (header) or as `outside` (roots). Header bytes outside the package are not
// part of any check (SDK / system headers differ per machine).
// Written to the manifest as `options`; generator version excluded (a vendored
// output is frozen across Agni upgrades on purpose).
auto OptionsDigest(const Options& options) -> std::string
{
    Hasher hasher;
    const auto k_Field = [&](std::string_view value)
    {
        hasher.Update(std::to_string(value.size()));
        hasher.Update(":");
        hasher.Update(value);
    };
    // A path under a later --confine root (an env-rooted `${NAME}/sub` entry: the
    // canonical
    // ${NAME} value, D793) is spelled `confine<i>/sub`: the same on every
    // machine, and a `sub` edit in the toml changes the digest.
    const auto k_Spell = [&](const fs::path& path, bool header)
    {
        const fs::path k_Normal = path.lexically_normal();
        for (size_t i = 0; i < options.m_Confine.size(); ++i)
        {
            const fs::path k_Relative = k_Normal.lexically_relative(options.m_Confine[i].lexically_normal());
            if (!k_Relative.empty() && *k_Relative.begin() != "..")
            {
                return i == 0 ? k_Relative.generic_string()
                              : "confine" + std::to_string(i) + "/" + k_Relative.generic_string();
            }
        }
        return header ? "outside/" + path.filename().generic_string() : std::string("outside");
    };
    k_Field("crux-bind-c-options");
    k_Field(options.m_Target);
    k_Field(options.m_Module);
    k_Field(k_Spell(options.m_Header, true));
    k_Field(std::to_string(options.m_Includes.size()));
    for (const fs::path& include : options.m_Includes)
    {
        k_Field(k_Spell(include, false));
    }
    k_Field(std::to_string(options.m_SystemIncludes.size()));
    for (const fs::path& include : options.m_SystemIncludes)
    {
        k_Field(k_Spell(include, false));
    }
    k_Field(options.m_Sysroot ? "sysroot" : "no-sysroot");
    k_Field(options.m_ClangBuiltins ? "clang-builtins" : "no-clang-builtins");
    k_Field(std::to_string(options.m_Defines.size()));
    for (const std::string& define : options.m_Defines)
    {
        k_Field(define);
    }
    k_Field(options.m_OverlayDigest);
    k_Field(options.m_Com ? "com" : "no-com");
    k_Field(std::to_string(options.m_ComImplement.size()));
    for (const std::string& name : options.m_ComImplement)
    {
        k_Field(name);
    }
    k_Field(options.m_StripPrefix);
    if (!options.m_DylibTable.empty())
    {
        k_Field("dylib-table"); // absent otherwise: vendored digests stay as before
        k_Field(options.m_DylibTable);
    }
    if (options.m_StringMacros)
    {
        k_Field("string-macros");
    }
    for (const std::string& spec : options.m_PkgConfigs)
    {
        k_Field("pkg-config");
        k_Field(spec);
    }
    return hasher.GetHexDigest();
}

// Whether `old` (an untrusted manifest) still describes `out`: every input
// re-read from the current roots (confined to its root), the key recomputed,
// the output bytes unchanged.
auto UpToDate(const Manifest& old, const Options& options, const std::vector<fs::path>& roots, const fs::path& out)
    -> bool
{
    if (old.m_Generator != k_GeneratorVersion || old.m_Target != options.m_Target || old.m_Module != options.m_Module ||
        old.m_Options != OptionsDigest(options))
    {
        return false; // an older manifest without `options` regenerates once
    }
    std::vector<ManifestInput> current;
    current.reserve(old.m_Inputs.size());
    for (const ManifestInput& input : old.m_Inputs)
    {
        if (input.m_Root >= roots.size())
        {
            return false;
        }
        const fs::path k_File = roots[input.m_Root] / fs::path(input.m_Path);
        // A link inside the root pointing out of it is not followed into the key.
        if (!Under(CanonicalOrEmpty(k_File), roots[input.m_Root]))
        {
            return false;
        }
        const BoundedRead k_Bytes = ReadBounded(k_File, k_HeaderMaxBytes);
        if (k_Bytes.m_Status != BoundedRead::Status::Ok)
        {
            return false;
        }
        current.push_back({input.m_Root, input.m_Path, TextDigest(k_Bytes.m_Text)});
    }
    if (CacheKey(options, roots, current) != old.m_Key)
    {
        return false;
    }
    const BoundedRead k_Output = ReadBounded(out, k_HeaderMaxBytes);
    return k_Output.m_Status == BoundedRead::Status::Ok && TextDigest(k_Output.m_Text) == old.m_Output;
}

// The skip report: every declaration not bound, with its reason (E0606 for
// macros).
void ReportSkips(const std::vector<ManifestSkip>& skips)
{
    for (const ManifestSkip& skip : skips)
    {
        std::cerr << "warning: bind-c: not bound: " << skip.m_Kind << " " << skip.m_Name << ": " << skip.m_Reason
                  << "\n";
    }
}

} // namespace Agni::BindC
