#include "platform/VendorCatalog.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "platform/Environment.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
// Library names as vendor_c.py lib_dir() accepts them: never a path, never
// `..`.
auto VendorName(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 64)
    {
        return false;
    }
    for (const char k_C : name)
    {
        if (!((k_C >= 'a' && k_C <= 'z') || (k_C >= '0' && k_C <= '9') || k_C == '-' || k_C == '_'))
        {
            return false;
        }
    }
    return name.front() != '-' && name.front() != '_';
}

auto ValidTargetProfileSegment(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 64)
    {
        return false;
    }
    for (const char k_C : name)
    {
        if (!((k_C >= 'a' && k_C <= 'z') || (k_C >= '0' && k_C <= '9') || k_C == '-' || k_C == '_'))
        {
            return false;
        }
    }
    return name.front() != '-' && name.front() != '_';
}

// Reads the first whitespace-delimited token from a small metadata file (e.g.
// TARGET = "<profile> <triple>\n"). Returns empty when absent or unreadable.
auto ReadTargetToken(const Fs::path& path) -> std::string
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return {};
    }
    std::string token;
    in >> token;
    return token;
}

// Resolves host profile name matching src/Target.cpp without creating a layer
// dependency from platform -> target.
auto HostProfileName() -> std::string_view
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-arm64";
#else
    return "windows-x64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "macos-arm64";
#else
    return "macos-x64";
#endif
#elif defined(__linux__)
#if defined(__aarch64__) || defined(__arm64__)
    return "linux-arm64";
#else
    return "linux-x64";
#endif
#else
    return "";
#endif
}

// Non-empty, trimmed lines of a small text file (ARCHIVES / DEPS); false if
// unreadable.
auto ReadLines(const Fs::path& path, std::vector<std::string>& lines) -> bool
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    std::string line;
    while (std::getline(in, line))
    {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        {
            line.pop_back();
        }
        if (!line.empty())
        {
            lines.push_back(line);
        }
    }
    return true;
}
} // namespace

auto VendorLinkInputs(const std::vector<std::string>& needed, const Fs::path& vendorRoot) -> VendorLink
{
    return VendorLinkInputs(needed, vendorRoot, {});
}

auto VendorLinkInputs(const std::vector<std::string>& needed, const Fs::path& vendorRoot,
                      std::string_view targetProfile) -> VendorLink
{
    VendorLink result;
    if (needed.empty())
    {
        return result;
    }
    Fs::path effectiveRoot = vendorRoot;
    bool requireTargetMetadata = false;
    if (!targetProfile.empty())
    {
        if (!ValidTargetProfileSegment(targetProfile))
        {
            return {{}, {}, "invalid vendored target profile '" + std::string(targetProfile) + "'"};
        }
        std::error_code ec;
        const Fs::path k_TargetSubdir = vendorRoot / targetProfile;
        if (Fs::is_directory(k_TargetSubdir, ec))
        {
            effectiveRoot = k_TargetSubdir;
        }
        else if (targetProfile != HostProfileName())
        {
            // Foreign target: NEVER fall back to untagged flat host archives by
            // basename. Accept `vendorRoot` directly only if every resolved lib
            // carries matching TARGET metadata (e.g. caller pointed directly at
            // `vendor-stage/<target>`).
            requireTargetMetadata = true;
        }
    }
    // Depth-first post-order (deps first), reversed: every library before its
    // deps, each once. A library on the current path again = cycle.
    enum class Mark
    {
        None,
        Active,
        Done
    };
    std::vector<std::pair<std::string, Mark>> marks;
    std::vector<std::string> post;
    auto markOf = [&](const std::string& name) -> Mark&
    {
        for (auto& entry : marks)
        {
            if (entry.first == name)
            {
                return entry.second;
            }
        }
        return marks.emplace_back(name, Mark::None).second;
    };
    auto visit = [&](auto& self, const std::string& name, std::size_t depth) -> bool
    {
        if (!VendorName(name))
        {
            result.m_Error = "invalid vendored library name '" + name + "'";
            return false;
        }
        if (depth > 64)
        {
            result.m_Error = "vendored library dependencies nest deeper than 64 at '" + name + "'";
            return false;
        }
        if (markOf(name) == Mark::Done)
        {
            return true;
        }
        if (markOf(name) == Mark::Active)
        {
            result.m_Error = "vendored library dependency cycle through '" + name + "'";
            return false;
        }
        markOf(name) = Mark::Active;
        std::vector<std::string> deps;
        if (!ReadLines(effectiveRoot / name / "DEPS", deps))
        {
            result.m_Error =
                "vendored library '" + name + "' is not installed under " + effectiveRoot.string() +
                (targetProfile.empty() ? " (no DEPS)" : " for target '" + std::string(targetProfile) + "' (no DEPS)");
            return false;
        }
        if (!targetProfile.empty())
        {
            const std::string k_TaggedTarget = ReadTargetToken(effectiveRoot / name / "TARGET");
            if (!k_TaggedTarget.empty() && k_TaggedTarget != targetProfile)
            {
                result.m_Error = "vendored library '" + name + "' under " + effectiveRoot.string() +
                                 " is staged for target '" + k_TaggedTarget + "', not '" + std::string(targetProfile) +
                                 "'";
                return false;
            }
            if (requireTargetMetadata && k_TaggedTarget.empty())
            {
                result.m_Error = "vendored library '" + name + "' under " + effectiveRoot.string() +
                                 " has no TARGET metadata matching '" + std::string(targetProfile) +
                                 "' (refusing to reuse untagged archive by basename)";
                return false;
            }
        }
        // Reverse so the reversed post-order keeps DEPS order (curl: aws-lc,
        // nghttp2, c-ares).
        for (auto dep = deps.rbegin(); dep != deps.rend(); ++dep)
        {
            if (!self(self, *dep, depth + 1))
            {
                return false;
            }
        }
        markOf(name) = Mark::Done;
        post.push_back(name);
        return true;
    };
    for (auto lib = needed.rbegin(); lib != needed.rend(); ++lib)
    {
        if (!visit(visit, *lib, 0))
        {
            return {{}, {}, result.m_Error};
        }
    }
    result.m_Libs.assign(post.rbegin(), post.rend());
    for (const auto& lib : result.m_Libs)
    {
        std::vector<std::string> names;
        if (!ReadLines(effectiveRoot / lib / "ARCHIVES", names) || names.empty())
        {
            return {{}, {}, "vendored library '" + lib + "' lists no ARCHIVES"};
        }
        for (const auto& name : names)
        {
            const Fs::path k_File = effectiveRoot / lib / name;
            std::error_code error;
            if (name.find_first_of("/\\:") != std::string::npos || name == ".." || !Fs::is_regular_file(k_File, error))
            {
                std::string message = "vendored archive '";
                message.append(name).append("' of '").append(lib).append("' is missing");
                return {{}, {}, message};
            }
            result.m_Archives.push_back(k_File);
        }
    }
    return result;
}

auto VendorRootFor(const Fs::path& compiler) -> Fs::path
{
    return compiler.parent_path().parent_path() / "lib" / "agni" / "vendor";
}

auto VendorRootFor(const Fs::path& compiler, std::string_view targetProfile) -> Fs::path
{
    Fs::path base = VendorRootFor(compiler);
    if (targetProfile.empty() || !ValidTargetProfileSegment(targetProfile))
    {
        return base;
    }
    return base / targetProfile;
}

auto TryVendorRoot() -> std::expected<Fs::path, std::string>
{
    return TryVendorRoot({});
}

auto TryVendorRoot(std::string_view targetProfile) -> std::expected<Fs::path, std::string>
{
    const auto k_Root = TryEnvironmentValue("AGNI_INTERNAL_VENDOR_ROOT");
    if (!k_Root)
    {
        return std::unexpected(k_Root.error());
    }
    const bool k_ValidTarget = !targetProfile.empty() && ValidTargetProfileSegment(targetProfile);
    if (!targetProfile.empty() && !k_ValidTarget)
    {
        return std::unexpected("invalid vendored target profile '" + std::string(targetProfile) + "'");
    }
    const bool k_Foreign = k_ValidTarget && targetProfile != HostProfileName();
    if (*k_Root && !(*k_Root)->empty())
    {
        Fs::path overrideRoot(**k_Root);
        if (k_ValidTarget)
        {
            std::error_code error;
            Fs::path targetSub = overrideRoot / targetProfile;
            if (Fs::is_directory(targetSub, error))
            {
                return targetSub;
            }
        }
        return overrideRoot;
    }
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        return std::unexpected(k_Exe.error());
    }
    Fs::path installed = VendorRootFor(*k_Exe);
    Fs::path staged = k_Exe->parent_path() / "vendor-stage";
    std::error_code error;
    if (k_ValidTarget)
    {
        Fs::path installedTarget = installed / targetProfile;
        if (Fs::is_directory(installedTarget, error))
        {
            return installedTarget;
        }
        Fs::path stagedTarget = staged / targetProfile;
        if (Fs::is_directory(stagedTarget, error))
        {
            return stagedTarget;
        }
        if (k_Foreign)
        {
            // Do NOT fall back to flat host vendor directories for a foreign target.
            return installedTarget;
        }
    }
    if (Fs::is_directory(installed, error))
    {
        return installed;
    }
    if (Fs::is_directory(staged, error))
    {
        return staged;
    }
    return installed;
}

} // namespace Agni
