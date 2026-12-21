#include "package/Diagnostic.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <set>
#include <string>
#include <string_view>

#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "package/LinkInputs.hpp"

namespace Agni::Project::Internal
{

auto PackageError(const std::string& code, const std::string& message) -> std::unexpected<Error>
{
    return std::unexpected<Error>(Error(code, message));
}

// H5.5 security review: a manifest / lock key echoed in a diagnostic is
// untrusted text (a quoted TOML key may hold control bytes, terminal escapes or
// megabytes). Shown only when it is at most 64 bytes of printable ASCII;
// otherwise a fixed placeholder.
auto ShownKey(std::string_view key) -> std::string
{
    constexpr size_t k_MaxShown = 64;
    const bool k_Printable = std::all_of(key.begin(), key.end(),
                                         [](char c)
                                         {
                                             return c >= 0x20 && c < 0x7f;
                                         });
    if (key.empty() || key.size() > k_MaxShown || !k_Printable)
    {
        return "(key not shown: empty, over 64 bytes or not printable ASCII)";
    }
    return std::string(key);
}

auto RequireDependencyAlias(const std::string& alias) -> std::expected<void, Error>
{
    if (!ValidAlias(alias))
    {
        if (alias == "std")
        {
            return PackageError("PKG0004", "dependency alias 'std' is reserved for the standard library");
        }
        return PackageError("PKG0004", "dependency alias must be an explicit source identifier: " + ShownKey(alias));
    }
    return {};
}

// CI.2: a `library-dirs` entry (untrusted): `/`-separated segments of
// `[A-Za-z0-9_.+-]`, none empty, `.` / `..` or starting with `-`, at most
// max_library_dir_bytes in all. So never absolute, a drive (`C:`), UNC / `\`
// form, an alternate data stream or an escape by `..`.
auto ValidLibraryDir(std::string_view text) -> bool
{
    if (text.empty() || text.size() > k_MaxLibraryDirBytes)
    {
        return false;
    }
    size_t start = 0;
    while (start <= text.size())
    {
        const auto k_Slash = text.find('/', start);
        const auto k_Segment =
            text.substr(start, k_Slash == std::string_view::npos ? std::string_view::npos : k_Slash - start);
        if (k_Segment.empty() || k_Segment == "." || k_Segment == ".." || k_Segment.front() == '-' ||
            !std::all_of(k_Segment.begin(), k_Segment.end(),
                         [](char c)
                         {
                             return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                    c == '_' || c == '.' || c == '+' || c == '-';
                         }))
        {
            return false;
        }
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }
    return true;
}

} // namespace Agni::Project::Internal

namespace Agni::Project
{

auto ValidAlias(const std::string& value) -> bool
{
    if (value.empty() || ((value[0] < 'a' || value[0] > 'z') && (value[0] < 'A' || value[0] > 'Z') && value[0] != '_'))
    {
        return false;
    }
    static const std::set<std::string> k_Reserved = {
        "module", "import", "as",    "fn",       "struct", "enum", "let",    "var",       "return", "if",      "else",
        "while",  "for",    "break", "continue", "move",   "own",  "new",    "drop",      "defer",  "discard", "try",
        "fails",  "match",  "pub",   "true",     "false",  "null", "unsafe", "interface", "impl",   "const",   "std"};
    return !k_Reserved.contains(value) && std::all_of(value.begin(), value.end(),
                                                      [](char c)
                                                      {
                                                          return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                                                 (c >= '0' && c <= '9') || c == '_';
                                                      });
}

} // namespace Agni::Project
