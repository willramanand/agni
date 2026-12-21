#include "package/LockFormat.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

#include "package/Diagnostic.hpp"
#include "support/ToolName.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{

auto CheckLockFormat(const toml::table& data, const std::filesystem::path& lockFile) -> std::expected<void, Error>
{
    const int64_t k_Ver = data["format_version"].value_or(int64_t{0});
    if (k_Ver != k_LockFormatVersion && k_Ver != k_LockRegistryFormatVersion)
    {
        const std::string k_Name = lockFile.filename().string();
        return PackageError("PKG0007", k_Name +
                                           " is not format 3 or 4 (earlier locks are "
                                           "no longer read); delete " +
                                           k_Name + " and run " + std::string(k_ToolName) + " fetch");
    }
    return {};
}

auto ValidLockChecksum(std::string_view text) -> bool
{
    return text.size() == 64 && std::all_of(text.begin(), text.end(),
                                            [](char c)
                                            {
                                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                                            });
}

// RF2.c PK.1: a locked `subdir` (the package's directory inside its git
// checkout) is a plain relative path of printable-ASCII segments: no `..`, `.`,
// empty segment, separator other than
// '/', or drive colon, so it cannot name anything outside the checkout.
auto LockedSubdir(std::string_view text) -> bool
{
    if (text.empty() || text.size() > 1024)
    {
        return false;
    }
    for (size_t start = 0; start <= text.size();)
    {
        auto end = text.find('/', start);
        if (end == std::string_view::npos)
        {
            end = text.size();
        }
        const auto k_Part = text.substr(start, end - start);
        if (k_Part.empty() || k_Part == "." || k_Part == ".." ||
            std::any_of(k_Part.begin(), k_Part.end(),
                        [](char c)
                        {
                            const auto k_Byte = static_cast<unsigned char>(c);
                            return k_Byte <= 0x20 || k_Byte >= 0x7f || c == '\\' || c == ':';
                        }))
        {
            return false;
        }
        start = end + 1;
    }
    return true;
}

auto LowerHex64(std::string_view text) -> bool
{
    return text.size() == 64 && std::all_of(text.begin(), text.end(),
                                            [](char c)
                                            {
                                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                                            });
}

} // namespace Agni::Project::Internal
