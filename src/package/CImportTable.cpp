#include "package/CImportTable.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "package/CInputs.hpp"
#include "package/Diagnostic.hpp"
#include "package/ManifestPathOptions.hpp"
#include "syntax/Identifier.hpp"
#include "toml_include.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;
namespace
{

// R6a.9e (D985): `[c-import.<name>]` is untrusted input. Names and module
// segments are ASCII identifiers that are not Agni reserved words; `std`,
// `crux` and `agni` roots are reserved; paths are relative, without `..`, and
// their canonical form (symlinks resolved) stays inside the package root;
// counts and bytes are bounded. Values are never echoed (the table name is,
// once valid). ASCII lower case: cache paths compare case-insensitively on
// Windows / macOS file systems.
auto CImportFolded(std::string_view text) -> std::string
{
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c)
                   {
                       return static_cast<char>(std::tolower(c));
                   });
    return lower;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto CImportIdentifier(std::string_view text) -> bool
{
    if (text.empty() || text.size() > 255 || ReservedWord(text) ||
        ((text[0] < 'a' || text[0] > 'z') && (text[0] < 'A' || text[0] > 'Z') && text[0] != '_'))
    {
        return false;
    }
    if (!std::all_of(text.begin(), text.end(),
                     [](char c)
                     {
                         return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
                     }))
    {
        return false;
    }
    // Segments become cache file names: a Windows device name (`nul.agni`,
    // `com1.agni`) would write to the device, not a file.
    static const std::set<std::string> k_Devices = {"con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4",
                                                    "com5", "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3",
                                                    "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    return !k_Devices.contains(CImportFolded(text));
}

auto CImportSegments(std::string_view path) -> std::vector<std::string>
{
    std::vector<std::string> segments;
    size_t start = 0;
    while (true)
    {
        const size_t k_End = path.find("::", start);
        segments.emplace_back(path.substr(start, k_End == std::string_view::npos ? k_End : k_End - start));
        if (k_End == std::string_view::npos)
        {
            return segments;
        }
        start = k_End + 2;
    }
}

} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{
namespace
{

auto CImportPath(const Fs::path& root, const std::string& relative, const std::string& where, bool directory)
    -> std::expected<Fs::path, Error>
{
    return ResolveRelativeManifestPath(root, relative, where, true, directory);
}

auto CImportEnvRoot(const std::string& text, const std::string& where, Fs::path& baseOut)
    -> std::expected<Fs::path, Error>
{
    return ResolveEnvManifestPath(text, where, baseOut, true);
}

// `env_bases` collects the canonical `${NAME}` value of each env-rooted entry:
// bind-c confines the generation to it (not to the entry, which it would
// canonicalize to the same place).
auto CImportRoot(const Fs::path& root, const std::string& text, const std::string& where,
                 std::vector<Fs::path>& envBases) -> std::expected<Fs::path, Error>
{
    if (!text.starts_with("${"))
    {
        return CImportPath(root, text, where, true);
    }
    Fs::path base;
    auto path = CImportEnvRoot(text, where, base);
    if (!path)
    {
        return path;
    }
    if (std::find(envBases.begin(), envBases.end(), base) == envBases.end())
    {
        envBases.push_back(std::move(base));
    }
    return path;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

auto CImports(const toml::node& node, const Fs::path& root) -> std::expected<std::map<std::string, CImport>, Error>
{
    const auto* tables = node.as_table();
    if (!tables)
    {
        return PackageError("PKG0001", "[c-import] must be a table of [c-import.<name>] tables");
    }
    if (tables->size() > k_MaxCImports)
    {
        return PackageError("PKG0001", "[c-import] holds at most " + std::to_string(k_MaxCImports) + " tables");
    }
    size_t total = 0;
    const auto k_TextOf = [&](const toml::node& value, const std::string& where) -> std::expected<std::string, Error>
    {
        const auto* entry = value.as_string();
        if (!entry || entry->get().empty())
        {
            return PackageError("PKG0001", where + " must be a non-empty string");
        }
        total += entry->get().size();
        if (total > k_MaxCImportTotalBytes)
        {
            return PackageError("PKG0001", "[c-import] strings exceed " + std::to_string(k_MaxCImportTotalBytes) +
                                               " bytes together");
        }
        return entry->get();
    };
    const auto k_ListOf = [&](const toml::node& value, const std::string& where,
                              size_t limit) -> std::expected<const toml::array*, Error>
    {
        const auto* list = value.as_array();
        if (!list)
        {
            return PackageError("PKG0001", where + " must be an array of strings");
        }
        if (list->size() > limit)
        {
            return PackageError("PKG0001", where + " holds at most " + std::to_string(limit) + " entries");
        }
        return list;
    };
    std::map<std::string, CImport> result;
    std::set<std::string> modules;
    for (const auto& [key, value] : *tables)
    {
        const std::string k_Name(key.str());
        if (!CImportIdentifier(k_Name))
        {
            return PackageError("PKG0001", "[c-import.*] names are ASCII identifiers that are "
                                           "not Agni reserved words or device names");
        }
        const std::string k_Where = "[c-import." + k_Name + "]";
        const auto* table = value.as_table();
        if (!table)
        {
            return PackageError("PKG0001", k_Where + " must be a table");
        }
        CImport import;
        import.m_Name = k_Name;
        import.m_Module = "c::" + k_Name;
        bool hasHeader = false;
        for (const auto& [field, entry] : *table)
        {
            if (field.str() == "header")
            {
                auto text = k_TextOf(entry, k_Where + " header");
                if (!text)
                {
                    return std::unexpected(text.error());
                }
                auto path = CImportPath(root, *text, k_Where, false);
                if (!path)
                {
                    return std::unexpected(path.error());
                }
                import.m_Header = std::move(*path);
                hasHeader = true;
            }
            else if (field.str() == "include")
            {
                const auto k_List = k_ListOf(entry, k_Where + " include", k_MaxCImportIncludes);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    auto text = k_TextOf(item, k_Where + " include");
                    if (!text)
                    {
                        return std::unexpected(text.error());
                    }
                    auto path = CImportRoot(root, *text, k_Where, import.m_EnvBases);
                    if (!path)
                    {
                        return std::unexpected(path.error());
                    }
                    import.m_Includes.push_back(std::move(*path));
                }
            }
            else if (field.str() == "system_include")
            {
                const auto k_List = k_ListOf(entry, k_Where + " system_include", k_MaxCImportIncludes);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    auto text = k_TextOf(item, k_Where + " system_include");
                    if (!text)
                    {
                        return std::unexpected(text.error());
                    }
                    auto path = CImportRoot(root, *text, k_Where, import.m_EnvBases);
                    if (!path)
                    {
                        return std::unexpected(path.error());
                    }
                    import.m_SystemIncludes.push_back(std::move(*path));
                }
            }
            else if (field.str() == "clang_builtins")
            {
                const auto* flag = entry.as_boolean();
                if (!flag)
                {
                    return PackageError("PKG0001", k_Where + " clang_builtins must be true or false");
                }
                import.m_ClangBuiltins = flag->get();
            }
            else if (field.str() == "define")
            {
                const auto k_List = k_ListOf(entry, k_Where + " define", k_MaxCImportDefines);
                if (!k_List)
                {
                    return std::unexpected(k_List.error());
                }
                for (const auto& item : **k_List)
                {
                    const auto k_Define = k_TextOf(item, k_Where + " define");
                    if (!k_Define)
                    {
                        return std::unexpected(k_Define.error());
                    }
                    const auto k_Equals = k_Define->find('=');
                    const auto k_Printable = std::all_of(k_Define->begin(), k_Define->end(),
                                                         [](char c)
                                                         {
                                                             return c >= ' ' && c <= '~';
                                                         });
                    const std::string_view k_Macro = std::string_view(*k_Define).substr(0, k_Equals);
                    if (k_Define->size() > k_MaxCImportDefineBytes || !k_Printable || k_Macro.empty() ||
                        (k_Macro[0] >= '0' && k_Macro[0] <= '9') ||
                        !std::all_of(k_Macro.begin(), k_Macro.end(),
                                     [](char c)
                                     {
                                         return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                                (c >= '0' && c <= '9') || c == '_';
                                     }))
                    {
                        return PackageError("PKG0001", k_Where +
                                                           " define entries are NAME or NAME=VALUE: an "
                                                           "ASCII C identifier, printable ASCII, at most " +
                                                           std::to_string(k_MaxCImportDefineBytes) + " bytes");
                    }
                    import.m_Defines.push_back(*k_Define);
                }
            }
            else if (field.str() == "module")
            {
                auto mod = k_TextOf(entry, k_Where + " module");
                if (!mod)
                {
                    return std::unexpected(mod.error());
                }
                import.m_Module = std::move(*mod);
                const auto k_Segments = CImportSegments(import.m_Module);
                if (k_Segments.size() < 2 || !std::all_of(k_Segments.begin(), k_Segments.end(), CImportIdentifier))
                {
                    return PackageError("PKG0001", k_Where + " module must be at least two identifiers joined "
                                                             "by :: (like vk::raw)");
                }
                if (k_Segments.front() == "std" || k_Segments.front() == "crux" || k_Segments.front() == "agni")
                {
                    return PackageError("PKG0001", k_Where + " module must not start with the reserved root " +
                                                       k_Segments.front());
                }
            }
            else if (field.str() == "dylib_table")
            {
                // CI.3 (D-CI3-1): bind-c `--dylib-table` (it rejects Agni reserved
                // names).
                auto dylib = k_TextOf(entry, k_Where + " dylib_table");
                if (!dylib)
                {
                    return std::unexpected(dylib.error());
                }
                import.m_DylibTable = std::move(*dylib);
                if (import.m_DylibTable.size() > 255 || !CImportIdentifier(import.m_DylibTable))
                {
                    return PackageError("PKG0001", k_Where + " dylib_table must be an ASCII identifier of "
                                                             "at most 255 bytes");
                }
            }
            else
            {
                return PackageError("PKG0001", k_Where + " supports only the header, include, "
                                                         "system_include, clang_builtins, define, module and "
                                                         "dylib_table keys");
            }
        }
        if (!hasHeader)
        {
            return PackageError("PKG0001", k_Where + " requires a header");
        }
        // Case-folded: `c::Demo` and `c::demo` would share one cache file on
        // Windows.
        if (!modules.insert(CImportFolded(import.m_Module)).second)
        {
            return PackageError("PKG0001", k_Where + " module is already used by another [c-import.*] "
                                                     "table (module paths compare ignoring ASCII case)");
        }
        result.emplace(k_Name, std::move(import));
    }
    return result;
}

} // namespace Agni::Project::Internal
