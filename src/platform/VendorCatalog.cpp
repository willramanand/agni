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
    VendorLink result;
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
        if (!ReadLines(vendorRoot / name / "DEPS", deps))
        {
            result.m_Error =
                "vendored library '" + name + "' is not installed under " + vendorRoot.string() + " (no DEPS)";
            return false;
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
        if (!ReadLines(vendorRoot / lib / "ARCHIVES", names) || names.empty())
        {
            return {{}, {}, "vendored library '" + lib + "' lists no ARCHIVES"};
        }
        for (const auto& name : names)
        {
            const Fs::path k_File = vendorRoot / lib / name;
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

auto TryVendorRoot() -> std::expected<Fs::path, std::string>
{
    const auto k_Root = TryEnvironmentValue("AGNI_INTERNAL_VENDOR_ROOT");
    if (!k_Root)
    {
        return std::unexpected(k_Root.error());
    }
    if (*k_Root && !(*k_Root)->empty())
    {
        return Fs::path(**k_Root);
    }
    const auto k_Exe = TryExecutablePath();
    if (!k_Exe)
    {
        return std::unexpected(k_Exe.error());
    }
    Fs::path installed = VendorRootFor(*k_Exe);
    std::error_code error;
    if (Fs::is_directory(installed, error))
    {
        return installed;
    }
    Fs::path staged = k_Exe->parent_path() / "vendor-stage";
    if (Fs::is_directory(staged, error))
    {
        return staged;
    }
    return installed;
}

} // namespace Agni
