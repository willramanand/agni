#include "ffi/bind_c/Options.hpp"

#include <algorithm>
#include <charconv>
#include <ostream>
#include <system_error>
#include <utility>

#include "model/Type.hpp"
#include "support/ToolName.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::BindC
{

auto AsciiCIdentifier(std::string_view name) -> bool
{
    if (name.empty())
    {
        return false;
    }
    const auto k_Head = [](char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    if (!k_Head(name.front()))
    {
        return false;
    }
    for (const char k_C : name)
    {
        if (!k_Head(k_C) && (k_C < '0' || k_C > '9'))
        {
            return false;
        }
    }
    return true;
}

// The names the checker reserves for built-in types (E0101 "duplicate or
// reserved declaration name"): scalars (`u8`, `c_int`, `bool`, ..) and the
// std-less generics.
auto ReservedTypeName(const std::string& name) -> bool
{
    return Type{name}.Bits() || name == "void" || name == "Result" || name == "Slice" || name == "SliceMut";
}

// D985: a C name that is an Agni reserved word or built-in type name gets a
// trailing `_`
// (`type` -> `type_`, `u8` -> `u8_`).
auto AgniName(const std::string& cName) -> std::string
{
    return ReservedWord(cName) || ReservedTypeName(cName) ? cName + "_" : cName;
}

auto ModulePathOk(std::string_view path) -> bool
{
    size_t start = 0;
    while (true)
    {
        const size_t end = path.find("::", start);
        const std::string_view k_Part =
            path.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!ValidIdentifier(k_Part))
        {
            return false;
        }
        if (end == std::string_view::npos)
        {
            return true;
        }
        start = end + 2;
    }
}

auto CanonicalOrEmpty(const fs::path& path) -> fs::path
{
    const std::error_code k_Error;
    fs::path result = fs::weakly_canonical(fs::absolute(path, error), error);
    return error ? fs::path() : result;
}

auto Under(const fs::path& file, const fs::path& root) -> bool
{
    const fs::path k_Relative = file.lexically_relative(root);
    return !k_Relative.empty() && *k_Relative.begin() != ".." && !k_Relative.is_absolute();
}

// Parses `bind-c` arguments: `--opt value` or `--opt=value`.
auto ParseOptions(int argc, char** argv) -> std::expected<Options, std::string>
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        std::string arg = argv[i];
        std::string value;
        bool hasValue = false;
        if (const size_t k_Eq = arg.find('='); arg.starts_with("--") && k_Eq != std::string::npos)
        {
            value = arg.substr(k_Eq + 1);
            arg.resize(k_Eq);
            hasValue = true;
        }
        std::string takeError;
        const auto k_Take = [&]() -> std::optional<std::string>
        {
            if (hasValue)
            {
                return value;
            }
            if (i + 1 >= argc)
            {
                takeError = "missing value after " + arg;
                return std::nullopt;
            }
            return std::string(argv[++i]);
        };
        if (arg == "--header")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_RawHeader = std::move(*v);
            options.m_Header = options.m_RawHeader;
        }
        else if (arg == "--module")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Module = std::move(*v);
        }
        else if (arg == "--target")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Target = std::move(*v);
        }
        else if (arg == "--include")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Includes.emplace_back(std::move(*v));
        }
        else if (arg == "--define")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Defines.push_back(std::move(*v));
        }
        else if (arg == "--sysroot")
        {
            const auto k_V = k_Take();
            if (!k_V)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Sysroot = fs::path(std::move(*v));
        }
        else if (arg == "--system-include")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_SystemIncludes.emplace_back(std::move(*v));
        }
        else if (arg == "--confine")
        {
            if (options.m_Confine.size() >= 256)
            {
                return std::unexpected("--confine is given at most 256 times");
            }
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Confine.emplace_back(std::move(*v));
        }
        else if (arg == "--overlay")
        {
            if (options.m_Overlay)
            {
                return std::unexpected("--overlay is given at most once");
            }
            const auto k_V = k_Take();
            if (!k_V)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Overlay = fs::path(std::move(*v));
        }
        else if (arg == "--com" && !hasValue)
        {
            options.m_Com = true;
        }
        else if (arg == "--com-implement")
        {
            if (options.m_ComImplement.size() >= 4096)
            {
                return std::unexpected("--com-implement is given at most 4096 times");
            }
            auto specOpt = k_Take();
            if (!specOpt)
            {
                return std::unexpected(std::move(takeError));
            }
            const std::string k_Spec = std::move(*specOpt);
            const size_t k_Colon = k_Spec.find(':');
            const std::string k_Name = k_Spec.substr(0, k_Colon);
            bool valid = AsciiCIdentifier(k_Name);
            if (k_Colon != std::string::npos)
            {
                const std::string k_Bases = k_Spec.substr(k_Colon + 1);
                for (size_t at = 0; valid && at <= k_Bases.size();)
                {
                    const size_t k_Comma = std::min(k_Bases.find(',', at), k_Bases.size());
                    valid = AsciiCIdentifier(k_Bases.substr(at, k_Comma - at));
                    at = k_Comma + 1;
                }
            }
            if (!valid)
            {
                return std::unexpected("--com-implement takes a C interface name, optionally "
                                       "`:Base1,Base2`");
            }
            const auto k_At = std::ranges::lower_bound(options.m_ComImplement, k_Spec);
            if (k_At == options.m_ComImplement.end() || *k_At != k_Spec)
            {
                for (const std::string& other : options.m_ComImplement)
                {
                    if (other.substr(0, other.find(':')) == k_Name)
                    {
                        return std::unexpected("--com-implement names " + k_Name + " twice");
                    }
                }
                options.m_ComImplement.insert(k_At, k_Spec);
            }
        }
        else if (arg == "--clang-builtins" && !hasValue)
        {
            options.m_ClangBuiltins = true;
        }
        else if (arg == "--strip-prefix")
        {
            if (!options.m_StripPrefix.empty())
            {
                return std::unexpected("--strip-prefix is given at most once");
            }
            auto prefixOpt = k_Take();
            if (!prefixOpt)
            {
                return std::unexpected(std::move(takeError));
            }
            const std::string k_Prefix = std::move(*prefixOpt);
            if (!AsciiCIdentifier(k_Prefix))
            {
                return std::unexpected("--strip-prefix takes a non-empty ASCII C identifier prefix");
            }
            options.m_StripPrefix = k_Prefix;
        }
        else if (arg == "--dylib-table")
        {
            if (!options.m_DylibTable.empty())
            {
                return std::unexpected("--dylib-table is given at most once");
            }
            auto nameOpt = k_Take();
            if (!nameOpt)
            {
                return std::unexpected(std::move(takeError));
            }
            const std::string k_Name = std::move(*nameOpt);
            if (!AsciiCIdentifier(k_Name) || k_Name.size() > k_DylibTableMaxName || AgniName(k_Name) != k_Name)
            {
                return std::unexpected("--dylib-table takes an ASCII identifier of at most 255 bytes that "
                                       "is not an Agni reserved word or built-in type name");
            }
            options.m_DylibTable = k_Name;
        }
        else if (arg == "--out")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_Out = std::move(*v);
        }
        else if (arg == "--timeout")
        {
            auto secondsOpt = k_Take();
            if (!secondsOpt)
            {
                return std::unexpected(std::move(takeError));
            }
            const std::string k_Seconds = std::move(*secondsOpt);
            unsigned parsed = 0;
            const auto [end, k_Error] = std::from_chars(k_Seconds.data(), k_Seconds.data() + k_Seconds.size(), parsed);
            if (k_Error != std::errc() || end != k_Seconds.data() + k_Seconds.size() || parsed == 0 || parsed > 86400)
            {
                return std::unexpected("--timeout takes whole seconds from 1 to 86400");
            }
            options.m_TimeoutSeconds = parsed;
        }
        else if (arg == "--cimport" && !hasValue)
        {
            options.m_CimportMode = true;
            options.m_StringMacros = true;
            options.m_ClangFallback = true;
        }
        else if (arg == "--string-macros" && !hasValue)
        {
            options.m_StringMacros = true;
        }
        else if (arg == "--dependency" && !hasValue)
        {
            options.m_DependencyMode = true;
        }
        else if (arg == "--clang-fallback" && !hasValue)
        {
            options.m_ClangFallback = true;
        }
        else if (arg == "--force-clang-fallback" && !hasValue)
        {
            options.m_ClangFallback = true;
            options.m_ForceClangFallback = true;
        }
        else if (arg == "--caller-dir")
        {
            const auto k_V = k_Take();
            if (!k_V)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_CallerDir = fs::path(std::move(*v));
        }
        else if (arg == "--cache-dir")
        {
            const auto k_V = k_Take();
            if (!k_V)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_CacheDir = fs::path(std::move(*v));
        }
        else if (arg == "--clang-bin")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_ClangBin = std::move(*v);
        }
        else if (arg == "--pkg-config")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_PkgConfigs.push_back(std::move(*v));
        }
        else if (arg == "--pkg-config-bin")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_PkgConfigBin = std::move(*v);
        }
        else if (arg == "--env-include")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_EnvIncludes.push_back(std::move(*v));
        }
        else if (arg == "--env-system-include")
        {
            auto v = k_Take();
            if (!v)
            {
                return std::unexpected(std::move(takeError));
            }
            options.m_EnvSystemIncludes.push_back(std::move(*v));
        }
        else
        {
            return std::unexpected("unknown bind-c option (see " + std::string(k_ToolName) + " bind-c --help)");
        }
    }
    if (options.m_Header.empty() || options.m_Module.empty() || options.m_Target.empty() ||
        (options.m_Out.empty() && options.m_CacheDir.empty()))
    {
        return std::unexpected("--header, --module, --target and --out (or --cache-dir) are required");
    }
    if (!ModulePathOk(options.m_Module))
    {
        return std::unexpected("--module must be an Agni module path (identifiers joined by ::)");
    }
    for (const std::string& define : options.m_Defines)
    {
        const size_t k_Eq = define.find('=');
        if (!AsciiCIdentifier(std::string_view(define).substr(0, k_Eq)))
        {
            return std::unexpected("--define takes NAME or NAME=VALUE with an ASCII C identifier NAME");
        }
    }
    return options;
}

void Usage(std::ostream& out)
{
    out << "usage: " << k_ToolName
        << " bind-c --header FILE.h --module PATH --target PROFILE --out "
           "FILE.agni\n"
           "                   [--include DIR].. [--define NAME[=VALUE]].. "
           "[--sysroot DIR]\n"
           "                   [--system-include DIR].. [--clang-builtins] "
           "[--timeout SECONDS]\n"
           "                   [--confine DIR].. [--overlay FILE.toml] [--com]\n"
           "                   [--com-implement INTERFACE[:BASE,..]]..\n"
           "                   [--strip-prefix PREFIX] [--dylib-table NAME]\n"
           "  Every file the header opens must lie under the header's directory, "
           "an --include\n"
           "  directory, a --system-include directory or the sysroot (no default "
           "system include\n"
           "  paths). Declarations under the sysroot or a --system-include are "
           "not bound.\n"
           "  --clang-builtins adds libclang's lib/clang/<version>/include as a "
           "system root.\n"
           "  --timeout bounds the libclang work (default 600 s); past it bind-c "
           "exits 1 and\n"
           "  writes nothing.\n"
           "  --confine: the header and every --include / --system-include must "
           "resolve (links\n"
           "  followed, at bind-c time) under one of these directories.\n"
           "  --overlay: pointer contracts (SAL / vk.xml / hand) and COM config; "
           "a contract the\n"
           "  header's SAL contradicts is E0803. See the manual, chapter 25, "
           "Binding overlays.\n"
           "  --com (windows targets): CINTERFACE `X` / `XVtbl` pairs bind as "
           "std::os::windows::com\n"
           "  interfaces (DEFINE_GUID IID, member-form record returns, wrapper "
           "methods on X).\n"
           "  --com-implement X[:Base,..] (repeatable): also `XImpl` + "
           "`X.implement(value)`, a\n"
           "  Agni object COM callers reach through X's vtable (opt-in: each one "
           "costs compile\n"
           "  time); QueryInterface also answers each listed base (a vtable "
           "prefix of X).\n"
           "  --strip-prefix PREFIX: strip a vendored-C symbol prefix from bound "
           "function\n"
           "  names while emitting `@link::name` to keep linking against the "
           "prefixed symbols.\n"
           "  --dylib-table NAME: also emit `pub reflect c struct NAME`, one "
           "extern fn-pointer\n"
           "  field per bound function, for std::dylib `load_table` / "
           "`resolve_table`.\n";
}

} // namespace Agni::BindC
