#include "ffi/bind_c/Manifest.hpp"
#ifdef _WIN32
#include <stdlib.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "ffi/bind_c/CImportCache.hpp"
#include "ffi/CInteropConfig.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "Target.hpp"
#include "support/ToolName.hpp"
#include "TomlInclude.hpp"

namespace Agni::BindC
{
namespace Fs = std::filesystem;
namespace
{
auto Printable(std::string_view text) -> bool
{
    for (const char k_C : text)
    {
        if (static_cast<unsigned char>(k_C) < 0x20 || static_cast<unsigned char>(k_C) > 0x7e)
        {
            return false;
        }
    }
    return true;
}

// A bounded, non-empty, printable string field (no terminal escapes reach a
// replayed report).
auto StringField(const toml::table& table, std::string_view key, std::string& error, std::string_view where)
    -> std::optional<std::string>
{
    auto value = table[key].value_exact<std::string>();
    if (!value || value->empty() || value->size() > k_ManifestMaxString || !Printable(*value))
    {
        error = std::string(where);
        error += ": ";
        error += key;
        error += " must be a non-empty printable string of at most 4096 bytes";
        return std::nullopt;
    }
    return value;
}

auto TableArray(const toml::table& doc, std::string_view key, bool required, std::string& error) -> const toml::array*
{
    const toml::node* node = doc.get(key);
    if (!node)
    {
        if (required)
        {
            error = "missing [[";
            error += key;
            error += "]]";
        }
        return nullptr;
    }
    const toml::array* array = node->as_array();
    if (!array || !array->is_array_of_tables())
    {
        error = std::string(key);
        error += " must be an array of tables";
        return nullptr;
    }
    if (array->size() > k_ManifestMaxEntries)
    {
        error = "too many [[";
        error += key;
        error += "]] entries";
        return nullptr;
    }
    return array;
}
} // namespace

auto ManifestPath(const Fs::path& out) -> Fs::path
{
    Fs::path result = out;
    result.replace_extension(".bind-c.toml");
    return result;
}

auto TomlQuote(std::string_view text) -> std::string
{
    static constexpr char k_Digits[] = "0123456789abcdef";
    std::string result = "\"";
    for (const char k_C : text)
    {
        const auto k_Byte = static_cast<unsigned char>(k_C);
        if (k_C == '"' || k_C == '\\')
        {
            result += '\\';
            result += k_C;
        }
        else if (k_Byte < 0x20 || k_Byte == 0x7f)
        {
            result += "\\u00";
            result += k_Digits[k_Byte >> 4U];
            result += k_Digits[k_Byte & 0xfU];
        }
        else
        {
            result += k_C;
        }
    }
    result += '"';
    return result;
}

auto TextDigest(std::string_view bytes) -> std::string
{
    if (bytes.find("\r\n") == std::string_view::npos)
    {
        return HashHex(bytes);
    }
    std::string folded;
    folded.reserve(bytes.size());
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        if (bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n')
        {
            continue;
        }
        folded += bytes[i];
    }
    return HashHex(folded);
}

auto HexDigest(std::string_view text) -> bool
{
    if (text.size() != 64)
    {
        return false;
    }
    for (const char k_C : text)
    {
        if ((k_C < '0' || k_C > '9') && (k_C < 'a' || k_C > 'f'))
        {
            return false;
        }
    }
    return true;
}

auto SafeRelativePath(std::string_view path) -> bool
{
    if (path.empty() || path.size() > k_ManifestMaxString || !Printable(path) || path.front() == '/' ||
        path.find('\\') != std::string_view::npos || path.find(':') != std::string_view::npos)
    {
        return false;
    }
    size_t start = 0;
    while (true)
    {
        const size_t k_End = path.find('/', start);
        const std::string_view k_Part =
            path.substr(start, k_End == std::string_view::npos ? std::string_view::npos : k_End - start);
        if (k_Part.empty() || k_Part == "." || k_Part == "..")
        {
            return false;
        }
        if (k_End == std::string_view::npos)
        {
            return true;
        }
        start = k_End + 1;
    }
}

auto ParseManifest(std::string_view text, std::string& error) -> std::optional<Manifest>
{
    if (text.size() > k_ManifestMaxBytes)
    {
        error = "manifest exceeds 16 MiB";
        return std::nullopt;
    }
    toml::parse_result parsed = toml::parse(text);
    if (!parsed)
    {
        error = "invalid TOML at line ";
        error += std::to_string(parsed.error().source().begin.line);
        return std::nullopt;
    }
    toml::table doc = std::move(parsed).table();
    const auto k_Version = doc["schema_version"].value_exact<int64_t>();
    if (!k_Version)
    {
        error = "schema_version missing or not an integer";
        return std::nullopt;
    }
    if (*k_Version != k_ManifestSchemaVersion)
    {
        error = "unsupported schema_version ";
        error += std::to_string(*k_Version);
        error += " (this ";
        error += k_ToolName;
        error += " reads 1)";
        return std::nullopt;
    }
    Manifest manifest;
    // Informational for the reader, but a cache check refuses a manifest from
    // another generator (absent = 0, never current): the same input may now
    // generate different text.
    if (doc.contains("generator"))
    {
        const auto k_Generator = doc["generator"].value_exact<int64_t>();
        if (!k_Generator)
        {
            error = "generator is not an integer";
            return std::nullopt;
        }
        manifest.m_Generator = *k_Generator;
    }
    for (auto [key, slot] : {std::pair{"target", &manifest.m_Target}, std::pair{"module", &manifest.m_Module},
                             std::pair{"key", &manifest.m_Key}, std::pair{"output", &manifest.m_Output}})
    {
        auto value = StringField(doc, key, error, "manifest");
        if (!value)
        {
            return std::nullopt;
        }
        *slot = std::move(*value);
    }
    if (!HexDigest(manifest.m_Key) || !HexDigest(manifest.m_Output))
    {
        error = "key and output must be 64 lower-case hex digits";
        return std::nullopt;
    }
    if (doc.contains("options"))
    {
        auto options = StringField(doc, "options", error, "manifest");
        if (!options)
        {
            return std::nullopt;
        }
        if (!HexDigest(*options))
        {
            error = "options must be 64 lower-case hex digits";
            return std::nullopt;
        }
        manifest.m_Options = std::move(*options);
    }
    const toml::array* inputs = TableArray(doc, "input", true, error);
    if (!inputs)
    {
        return std::nullopt;
    }
    for (const toml::node& node : *inputs)
    {
        const toml::table& table = *node.as_table();
        const auto k_Root = table["root"].value_exact<int64_t>();
        if (!k_Root || *k_Root < 0 || *k_Root > k_ManifestMaxRoot)
        {
            error = "input: root must be an integer in 0..65535";
            return std::nullopt;
        }
        auto path = StringField(table, "path", error, "input");
        auto digest = path ? StringField(table, "digest", error, "input") : std::nullopt;
        if (!path || !digest)
        {
            return std::nullopt;
        }
        if (!SafeRelativePath(*path))
        {
            error = "input: path must be relative inside its root (no .., no absolute "
                    "path)";
            return std::nullopt;
        }
        if (!HexDigest(*digest))
        {
            error = "input: digest must be 64 lower-case hex digits";
            return std::nullopt;
        }
        manifest.m_Inputs.push_back({static_cast<size_t>(*k_Root), std::move(*path), std::move(*digest)});
    }
    const toml::array* skipped = TableArray(doc, "skipped", false, error);
    if (!error.empty())
    {
        return std::nullopt;
    }
    if (skipped)
    {
        for (const toml::node& node : *skipped)
        {
            const toml::table& table = *node.as_table();
            ManifestSkip skip;
            for (auto [key, slot] : {std::pair{"kind", &skip.m_Kind}, std::pair{"name", &skip.m_Name},
                                     std::pair{"reason", &skip.m_Reason}})
            {
                auto value = StringField(table, key, error, "skipped");
                if (!value)
                {
                    return std::nullopt;
                }
                *slot = std::move(*value);
            }
            manifest.m_Skipped.push_back(std::move(skip));
        }
    }
    return manifest;
}

auto ReadManifest(const Fs::path& path, std::string& error) -> std::optional<Manifest>
{
    const BoundedRead k_Input = ReadBounded(path, k_ManifestMaxBytes);
    if (k_Input.m_Status == BoundedRead::Status::TooLarge)
    {
        error = "manifest exceeds 16 MiB";
        return std::nullopt;
    }
    if (k_Input.m_Status != BoundedRead::Status::Ok)
    {
        error = "cannot read manifest";
        return std::nullopt;
    }
    return ParseManifest(k_Input.m_Text, error);
}

namespace
{
auto LookupEnvVar(const char* name) -> std::optional<std::string>
{
#ifdef _WIN32
    char* raw = nullptr;
    size_t len = 0;
    const auto k_Status = _dupenv_s(&raw, &len, name);
    const std::unique_ptr<char, decltype(&std::free)> k_Storage(raw, &std::free);
    if (k_Status != 0 || !raw)
    {
        return std::nullopt;
    }
    return std::string(raw);
#else
    const char* raw = std::getenv(name);
    return raw ? std::optional<std::string>(raw) : std::nullopt;
#endif
}

auto ValidCMacroEntry(std::string_view entry) -> bool
{
    if (entry.empty() || entry.size() > 1024 || !Printable(entry))
    {
        return false;
    }
    const size_t k_Eq = entry.find('=');
    const std::string_view k_Macro = entry.substr(0, k_Eq);
    if (k_Macro.empty() || (k_Macro[0] >= '0' && k_Macro[0] <= '9'))
    {
        return false;
    }
    for (const char k_C : k_Macro)
    {
        if ((k_C < 'a' || k_C > 'z') && (k_C < 'A' || k_C > 'Z') && (k_C < '0' || k_C > '9') && k_C != '_')
        {
            return false;
        }
    }
    return true;
}

auto HasParentSegment(std::string_view raw) -> bool
{
    size_t start = 0;
    while (start <= raw.size())
    {
        const size_t k_Slash = raw.find_first_of("/\\", start);
        const std::string_view k_Seg =
            k_Slash == std::string_view::npos ? raw.substr(start) : raw.substr(start, k_Slash - start);
        if (k_Seg == "..")
        {
            return true;
        }
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }
    return false;
}

auto ValidPkgConfigDir(std::string_view dir) -> bool
{
    return !dir.empty() && dir.size() <= k_ManifestMaxString && Printable(dir) && dir.front() != '-' &&
           dir.front() != '@' && !HasParentSegment(dir);
}

auto TokenizeFlags(std::string_view text, std::vector<std::string>& out, std::string& error) -> bool
{
    std::string cur;
    bool inToken = false;
    bool inSingle = false;
    bool inDouble = false;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const char k_Ch = text[i];
        if (inSingle)
        {
            if (k_Ch == '\'')
            {
                inSingle = false;
            }
            else
            {
                cur.push_back(k_Ch);
            }
            continue;
        }
        if (inDouble)
        {
            if (k_Ch == '"')
            {
                inDouble = false;
            }
            else if (k_Ch == '\\' && i + 1 < text.size() &&
                     (text[i + 1] == '"'
#ifndef _WIN32
                      || text[i + 1] == '\\'
#endif
                      ))
            {
                cur.push_back(text[++i]);
            }
            else
            {
                cur.push_back(k_Ch);
            }
            continue;
        }
        if (k_Ch == ' ' || k_Ch == '\t' || k_Ch == '\r' || k_Ch == '\n')
        {
            if (inToken)
            {
                out.push_back(std::move(cur));
                cur.clear();
                inToken = false;
            }
            continue;
        }
        inToken = true;
        if (k_Ch == '\'')
        {
            inSingle = true;
        }
        else if (k_Ch == '"')
        {
            inDouble = true;
#ifndef _WIN32
        }
        else if (k_Ch == '\\' && i + 1 < text.size())
        {
            cur.push_back(text[++i]);
#endif
        }
        else
        {
            cur.push_back(k_Ch);
        }
    }
    if (inSingle || inDouble)
    {
        error = "pkg-config output contains an unterminated quoted argument";
        return false;
    }
    if (inToken)
    {
        out.push_back(std::move(cur));
    }
    return true;
}
} // namespace

auto ValidateHeaderSpec(std::string_view rawSpec, std::string& error) -> std::optional<ValidatedHeaderSpec>
{
    if (rawSpec.empty() || rawSpec.size() > k_ManifestMaxString || !Printable(rawSpec))
    {
        error = "header specifier must be a non-empty printable ASCII path";
        return std::nullopt;
    }
    ValidatedHeaderSpec result;
    std::string_view inner = rawSpec;
    const bool k_StartsAngle = rawSpec.front() == '<';
    const bool k_EndsAngle = rawSpec.back() == '>';
    if (k_StartsAngle || k_EndsAngle)
    {
        if (!k_StartsAngle || !k_EndsAngle || rawSpec.size() < 3)
        {
            error = "malformed angled system header specifier";
            return std::nullopt;
        }
        inner = rawSpec.substr(1, rawSpec.size() - 2);
        result.m_IsAngledSystem = true;
    }
    if (inner.find('<') != std::string_view::npos || inner.find('>') != std::string_view::npos)
    {
        error = "header specifier contains invalid '<' or '>' character";
        return std::nullopt;
    }
    if (!SafeRelativePath(inner))
    {
        error = "header specifier must be a relative '/'-separated path (no '..', "
                "leading '/', "
                "'\\', drive letter, or UNC prefix)";
        return std::nullopt;
    }
    result.m_InnerPath = std::string(inner);
    return result;
}

auto CanonicalConfinedPath(const Fs::path& path) -> Fs::path
{
    std::error_code ec;
    const Fs::path k_AbsPath = Fs::absolute(path, ec);
    if (ec)
    {
        return {};
    }
    const Fs::path k_Canon = Fs::weakly_canonical(k_AbsPath, ec);
    return ec ? Fs::path{} : k_Canon;
}

auto PathWithinRoot(const Fs::path& candidate, const Fs::path& root) -> bool
{
    if (candidate.empty() || root.empty())
    {
        return false;
    }
    if (candidate == root)
    {
        return true;
    }
    const Fs::path k_Rel = candidate.lexically_relative(root);
    return !k_Rel.empty() && *k_Rel.begin() != ".." && !k_Rel.is_absolute();
}

auto PathWithinAnyRoot(const Fs::path& candidate, const std::vector<Fs::path>& allowedRoots) -> bool
{
    for (const Fs::path& root : allowedRoots)
    {
        if (PathWithinRoot(candidate, root))
        {
            return true;
        }
    }
    return false;
}

auto ResolveInteropPath(const Fs::path& packageRoot, std::string_view entry, bool isRootPackage, std::string& error,
                        Fs::path* outEnvRoot) -> std::optional<Fs::path>
{
    if (entry.empty() || entry.size() > k_ManifestMaxString || !Printable(entry))
    {
        error = "interop path must be a non-empty printable ASCII string";
        return std::nullopt;
    }
    if (entry.starts_with("${"))
    {
        if (!isRootPackage)
        {
            error = "PKG0001: ${ENV} path roots are restricted to the root package";
            return std::nullopt;
        }
        const size_t k_Close = entry.find('}');
        if (k_Close == std::string_view::npos || k_Close == 2)
        {
            error = "PKG0001: malformed ${ENV} path syntax";
            return std::nullopt;
        }
        const std::string k_EnvName(entry.substr(2, k_Close - 2));
        for (size_t i = 0; i < k_EnvName.size(); ++i)
        {
            const char k_C = k_EnvName[i];
            const bool k_Alpha = (k_C >= 'A' && k_C <= 'Z') || (k_C >= 'a' && k_C <= 'z') || k_C == '_';
            const bool k_Digit = k_C >= '0' && k_C <= '9';
            if (!k_Alpha && (i == 0 || !k_Digit))
            {
                error = "PKG0001: invalid environment variable name in ${ENV}";
                return std::nullopt;
            }
        }
        const std::optional<std::string> k_RawEnv = LookupEnvVar(k_EnvName.c_str());
        if (!k_RawEnv || k_RawEnv->empty())
        {
            error = "PKG0001: environment variable '" + k_EnvName + "' is unset or empty";
            return std::nullopt;
        }
        const Fs::path k_EnvPath(*k_RawEnv);
        if (!k_EnvPath.is_absolute())
        {
            error = "PKG0001: environment variable '" + k_EnvName + "' must hold an absolute path";
            return std::nullopt;
        }
        const Fs::path k_EnvCanon = CanonicalConfinedPath(k_EnvPath);
        if (k_EnvCanon.empty())
        {
            error = "PKG0001: failed to canonicalize environment variable '" + k_EnvName + "'";
            return std::nullopt;
        }
        const std::string_view k_Rest = entry.substr(k_Close + 1);
        Fs::path target = k_EnvCanon;
        if (!k_Rest.empty())
        {
            if (k_Rest.front() != '/')
            {
                error = "PKG0001: ${ENV} sub-path must use '/' separator";
                return std::nullopt;
            }
            const std::string_view k_Sub = k_Rest.substr(1);
            if (!k_Sub.empty())
            {
                if (!SafeRelativePath(k_Sub))
                {
                    error = "PKG0001: ${ENV} sub-path contains forbidden segment or "
                            "character";
                    return std::nullopt;
                }
                target = CanonicalConfinedPath(k_EnvCanon / Fs::path(k_Sub));
                if (!PathWithinRoot(target, k_EnvCanon))
                {
                    error = "PKG0001: ${ENV} sub-path escapes environment root";
                    return std::nullopt;
                }
            }
        }
        if (outEnvRoot)
        {
            *outEnvRoot = k_EnvCanon;
        }
        return target;
    }

    if (!SafeRelativePath(entry))
    {
        error = "PKG0001: interop path must stay package-relative (no '..', leading "
                "'/', '\\', "
                "or drive colon)";
        return std::nullopt;
    }
    const Fs::path k_RootCanon = CanonicalConfinedPath(packageRoot);
    Fs::path resolved = CanonicalConfinedPath(k_RootCanon / Fs::path(entry));
    if (!PathWithinRoot(resolved, k_RootCanon))
    {
        error = "PKG0001: interop path escapes package root";
        return std::nullopt;
    }
    return resolved;
}

auto ValidLinkLibName(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 256 || !Printable(name))
    {
        return false;
    }
    if (name.front() == '-' || name.front() == ':')
    {
        return false;
    }
    for (const char k_C : name)
    {
        if (k_C == ' ' || k_C == '\t' || k_C == '/' || k_C == '\\' || k_C == '@')
        {
            return false;
        }
    }
    return true;
}

auto ParsePkgConfigFlags(std::string_view stdoutText, std::string& error) -> std::optional<ResolvedPkgConfig>
{
    std::vector<std::string> tokens;
    if (!TokenizeFlags(stdoutText, tokens, error))
    {
        return std::nullopt;
    }
    ResolvedPkgConfig cfg;
    for (size_t i = 0; i < tokens.size(); ++i)
    {
        const std::string& tok = tokens[i];
        const auto k_NeedNext = [&](std::string_view flagName) -> std::optional<std::string>
        {
            if (i + 1 >= tokens.size() || tokens[i + 1].empty())
            {
                error = "PKG0001: pkg-config flag '" + std::string(flagName) + "' missing value";
                return std::nullopt;
            }
            return tokens[++i];
        };

        if (tok == "-I" || tok.starts_with("-I"))
        {
            std::optional<std::string> val =
                tok.size() == 2 ? k_NeedNext("-I") : std::optional<std::string>(tok.substr(2));
            if (!val || !ValidPkgConfigDir(*val))
            {
                if (error.empty())
                {
                    error = "PKG0001: pkg-config -I directory invalid or disallowed prefix";
                }
                return std::nullopt;
            }
            cfg.m_IncludeDirs.push_back(std::move(*val));
        }
        else if (tok == "-isystem" || tok.starts_with("-isystem"))
        {
            std::optional<std::string> val =
                tok.size() == 8 ? k_NeedNext("-isystem") : std::optional<std::string>(tok.substr(8));
            if (!val || !ValidPkgConfigDir(*val))
            {
                if (error.empty())
                {
                    error = "PKG0001: pkg-config -isystem directory invalid or disallowed "
                            "prefix";
                }
                return std::nullopt;
            }
            cfg.m_SystemIncludes.push_back(std::move(*val));
        }
        else if (tok == "-D" || tok.starts_with("-D"))
        {
            std::optional<std::string> val =
                tok.size() == 2 ? k_NeedNext("-D") : std::optional<std::string>(tok.substr(2));
            if (!val || !ValidCMacroEntry(*val))
            {
                if (error.empty())
                {
                    error = "PKG0001: pkg-config -D macro is invalid";
                }
                return std::nullopt;
            }
            cfg.m_Defines.push_back(std::move(*val));
        }
        else if (tok == "-L" || tok.starts_with("-L"))
        {
            std::optional<std::string> val =
                tok.size() == 2 ? k_NeedNext("-L") : std::optional<std::string>(tok.substr(2));
            if (!val || !ValidPkgConfigDir(*val))
            {
                if (error.empty())
                {
                    error = "PKG0001: pkg-config -L directory invalid or disallowed prefix";
                }
                return std::nullopt;
            }
            cfg.m_LibraryDirs.push_back(std::move(*val));
        }
        else if (tok == "-l" || tok.starts_with("-l"))
        {
            std::optional<std::string> val =
                tok.size() == 2 ? k_NeedNext("-l") : std::optional<std::string>(tok.substr(2));
            if (!val || !ValidLinkLibName(*val))
            {
                if (error.empty())
                {
                    error = "PKG0001: pkg-config -l library rejected (disallowed "
                            "prefix/chars)";
                }
                return std::nullopt;
            }
            cfg.m_Libs.push_back(std::move(*val));
        }
        else
        {
            error = "PKG0001: pkg-config emitted disallowed flag '" + tok + "'";
            return std::nullopt;
        }
    }
    return cfg;
}

auto ResolvePkgConfig(const std::vector<std::string>& specs, bool isRootPackage, std::string_view pkgConfigBin,
                      unsigned timeoutMs, std::string& error) -> std::optional<ResolvedPkgConfig>
{
    return ResolvePkgConfigForTarget(specs, isRootPackage, pkgConfigBin, timeoutMs, HostTarget().m_LlvmTriple,
                                     std::nullopt, error);
}

auto ValidateSysrootConsistency(const Fs::path& sysroot, std::string_view targetProfile, std::string_view targetTriple,
                                std::string& outSdkDigest, std::string& error) -> std::optional<Fs::path>
{
    outSdkDigest.clear();
    std::error_code ec;
    Fs::path canon = Fs::canonical(sysroot, ec);
    if (ec || canon.empty() || !Fs::is_directory(canon, ec))
    {
        error = "--sysroot is not a directory: " + sysroot.string();
        return std::nullopt;
    }
    for (const Fs::path& manifest : {canon / "target-sdk.json", canon.parent_path() / "target-sdk.json"})
    {
        if (!Fs::is_regular_file(manifest, ec))
        {
            continue;
        }
        const BoundedRead k_Read = ReadBounded(manifest, size_t{1024} * 1024);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            error = "--sysroot target-sdk.json is unreadable or too large";
            return std::nullopt;
        }
        const Agni::Protocol::JsonLimits k_Limits;
        auto parsed = Agni::Protocol::TryParseJson(k_Read.m_Text, k_Limits);
        if (!parsed.m_Value || !parsed.m_Value->IsObject())
        {
            error = "--sysroot target-sdk.json must be a valid JSON object: " + parsed.m_Error;
            return std::nullopt;
        }
        const auto* profile = parsed.m_Value->StringAt("profile");
        if (!profile || *profile != targetProfile)
        {
            error = "--sysroot target-sdk.json profile '" + (profile ? *profile : "") + "' does not match target '" +
                    std::string(targetProfile) + "'";
            return std::nullopt;
        }
        const auto* triple = parsed.m_Value->StringAt("triple");
        if (!triple || *triple != targetTriple)
        {
            error = "--sysroot target-sdk.json triple '" + (triple ? *triple : "") + "' does not match target '" +
                    std::string(targetTriple) + "'";
            return std::nullopt;
        }
        outSdkDigest = TextDigest(k_Read.m_Text);
        break;
    }
    return canon;
}

namespace
{
auto SplitEnvSearchPaths(std::string_view value) -> std::vector<Fs::path>
{
    std::vector<Fs::path> out;
#ifdef _WIN32
    constexpr char k_Sep = ';';
#else
    constexpr char k_Sep = ':';
#endif
    size_t start = 0;
    while (start <= value.size())
    {
        size_t end = value.find(k_Sep, start);
        if (end == std::string_view::npos)
        {
            end = value.size();
        }
        const auto k_Part = value.substr(start, end - start);
        start = end + 1;
        if (!k_Part.empty())
        {
            out.emplace_back(k_Part);
        }
    }
    return out;
}
} // namespace

auto ResolvePkgConfigForTarget(const std::vector<std::string>& specs, bool isRootPackage, std::string_view pkgConfigBin,
                               unsigned timeoutMs, std::string_view targetTriple,
                               const std::optional<Fs::path>& sysroot, std::string& error)
    -> std::optional<ResolvedPkgConfig>
{
    if (specs.empty())
    {
        return ResolvedPkgConfig{};
    }
    if (!isRootPackage)
    {
        error = "PKG0001: pkg_config is restricted to the root package";
        return std::nullopt;
    }
    const bool k_IsCross = !targetTriple.empty() && targetTriple != std::string_view(HostTarget().m_LlvmTriple);
    std::vector<Fs::path> auditedRoots;
    if (k_IsCross)
    {
        const auto k_PkgPath = LookupEnvVar("PKG_CONFIG_PATH");
        if (k_PkgPath && !k_PkgPath->empty())
        {
            error = "PKG0001: PKG_CONFIG_PATH is disallowed when cross-compiling for '" + std::string(targetTriple) +
                    "' (may leak host .pc files); clear PKG_CONFIG_PATH and use PKG_CONFIG_LIBDIR";
            return std::nullopt;
        }
        const auto k_PkgSysroot = LookupEnvVar("PKG_CONFIG_SYSROOT_DIR");
        const auto k_PkgLibdir = LookupEnvVar("PKG_CONFIG_LIBDIR");
        if (!k_PkgSysroot || k_PkgSysroot->empty() || !k_PkgLibdir || k_PkgLibdir->empty())
        {
            error = "PKG0001: host pkg-config is disallowed when cross-compiling for '" + std::string(targetTriple) +
                    "'; set isolated PKG_CONFIG_SYSROOT_DIR and PKG_CONFIG_LIBDIR";
            return std::nullopt;
        }
        const Fs::path k_SysRaw(*k_PkgSysroot);
        std::error_code ec;
        if (!k_SysRaw.is_absolute() || !Fs::is_directory(k_SysRaw, ec))
        {
            error = "PKG0001: PKG_CONFIG_SYSROOT_DIR must be an existing absolute directory for cross pkg-config";
            return std::nullopt;
        }
        const Fs::path k_SysCanon = CanonicalConfinedPath(k_SysRaw);
        if (k_SysCanon.empty() || k_SysCanon == k_SysCanon.root_path())
        {
            error = "PKG0001: PKG_CONFIG_SYSROOT_DIR must be an isolated non-root directory for cross pkg-config";
            return std::nullopt;
        }
        if (sysroot)
        {
            const Fs::path k_FlagSysCanon = CanonicalConfinedPath(*sysroot);
            if (!k_FlagSysCanon.empty() && k_SysCanon != k_FlagSysCanon)
            {
                error = "PKG0001: PKG_CONFIG_SYSROOT_DIR does not match --sysroot for cross target '" +
                        std::string(targetTriple) + "'";
                return std::nullopt;
            }
        }
        auditedRoots.push_back(k_SysCanon);
        for (const Fs::path& libDir : SplitEnvSearchPaths(*k_PkgLibdir))
        {
            if (!libDir.is_absolute())
            {
                error = "PKG0001: PKG_CONFIG_LIBDIR entries must be absolute directories for cross pkg-config";
                return std::nullopt;
            }
            const Fs::path k_CanonLibDir = CanonicalConfinedPath(libDir);
            if (k_CanonLibDir.empty() || k_CanonLibDir == k_CanonLibDir.root_path() ||
                !Fs::is_directory(k_CanonLibDir, ec))
            {
                error = "PKG0001: PKG_CONFIG_LIBDIR entry must be an existing non-root directory: " + libDir.string();
                return std::nullopt;
            }
            auditedRoots.push_back(k_CanonLibDir);
        }
        if (auditedRoots.size() < 2)
        {
            error = "PKG0001: PKG_CONFIG_LIBDIR must list at least one isolated directory for cross pkg-config";
            return std::nullopt;
        }
    }
    std::vector<std::string> args;
    if (!pkgConfigBin.empty())
    {
        args.emplace_back(pkgConfigBin);
    }
    else if (const auto k_EnvBin = TryAgniEnv("PKG_CONFIG"); k_EnvBin && *k_EnvBin && !(*k_EnvBin)->empty())
    {
        args.push_back(**k_EnvBin);
    }
    else
    {
        args.emplace_back("pkg-config");
    }
    args.emplace_back("--cflags");
    args.emplace_back("--libs");
    args.emplace_back("--");
    for (const std::string& spec : specs)
    {
        if (spec.empty() || spec.size() > 256 || !Printable(spec) || spec.front() == '-')
        {
            error = "PKG0001: invalid pkg_config spec '" + spec +
                    "' (must be non-empty printable ASCII without leading '-')";
            return std::nullopt;
        }
        args.push_back(spec);
    }
    auto proc = TryCaptureProcess(args, size_t{1024} * 1024, false, timeoutMs);
    if (!proc)
    {
        error = "pkg-config invocation failed: " + proc.error();
        return std::nullopt;
    }
    if (proc->m_ExitCode != 0)
    {
        error = "pkg-config failed (exit " + std::to_string(proc->m_ExitCode) + "): " + proc->m_Err;
        return std::nullopt;
    }
    auto parsed = ParsePkgConfigFlags(proc->m_Out, error);
    if (!parsed)
    {
        return std::nullopt;
    }
    if (k_IsCross)
    {
        const auto k_CheckDir = [&](const std::string& dir, const char* flag) -> bool
        {
            const Fs::path k_Canon = CanonicalConfinedPath(Fs::path(dir));
            if (k_Canon.empty() || !PathWithinAnyRoot(k_Canon, auditedRoots))
            {
                error = std::string("PKG0001: cross pkg-config emitted host path outside "
                                    "PKG_CONFIG_SYSROOT_DIR/PKG_CONFIG_LIBDIR for ") +
                        flag + ": " + dir;
                return false;
            }
            return true;
        };
        for (const std::string& d : parsed->m_IncludeDirs)
        {
            if (!k_CheckDir(d, "-I"))
            {
                return std::nullopt;
            }
        }
        for (const std::string& d : parsed->m_SystemIncludes)
        {
            if (!k_CheckDir(d, "-isystem"))
            {
                return std::nullopt;
            }
        }
        for (const std::string& d : parsed->m_LibraryDirs)
        {
            if (!k_CheckDir(d, "-L"))
            {
                return std::nullopt;
            }
        }
    }
    return parsed;
}

auto ComputeCImportRequestKey(const CImportRequestKeyInput& input) -> std::string
{
    Hasher hasher;
    const auto k_Field = [&](std::string_view value)
    {
        hasher.Update(std::to_string(value.size()));
        hasher.Update(":");
        hasher.Update(value);
    };
    k_Field("agni-cimport-req-1");
    k_Field(std::to_string(k_GeneratorVersion));
    k_Field(input.m_TargetTriple);
    k_Field(input.m_HeaderSpec);
    k_Field(input.m_CallerDir);
    k_Field(input.m_OptionsDigest);
    k_Field(input.m_RootsDigest);
    k_Field(input.m_OverlayDigest);
    k_Field(input.m_ToolchainDigest);
    return hasher.GetHexDigest();
}

auto BuildCImportCachePaths(const Fs::path& cacheDir, std::string_view targetProfile,
                            const CImportRequestKeyInput& input) -> CImportCachePaths
{
    const std::string k_ReqHash = ComputeCImportRequestKey(input);
    std::string safeTarget;
    safeTarget.reserve(targetProfile.size());
    for (const char k_C : targetProfile)
    {
        const bool k_Ok = (k_C >= 'a' && k_C <= 'z') || (k_C >= '0' && k_C <= '9') || k_C == '-' || k_C == '_';
        safeTarget.push_back(k_Ok ? k_C : '_');
    }
    if (safeTarget.empty())
    {
        safeTarget = "host";
    }
    const std::string k_Stem = safeTarget + "-" + k_ReqHash;
    return {
        k_ReqHash,
        cacheDir / (k_Stem + ".agni"),
        cacheDir / (k_Stem + ".manifest.toml"),
    };
}

auto ProbeCImportCache(const CImportCachePaths& paths, const CImportRequestKeyInput& input,
                       std::string_view targetProfile, std::string_view expectedModule,
                       const std::vector<Fs::path>& roots) -> std::optional<CImportCacheHit>
{
    std::error_code ec;
    if (!Fs::is_regular_file(paths.m_CxPath, ec) || !Fs::is_regular_file(paths.m_ManifestPath, ec))
    {
        return std::nullopt;
    }
    std::string why;
    const auto k_Manifest = ReadManifest(paths.m_ManifestPath, why);
    if (!k_Manifest)
    {
        return std::nullopt;
    }
    const std::string k_ExpectedKey = ComputeCImportRequestKey(input);
    if (k_Manifest->m_Generator != k_GeneratorVersion || k_Manifest->m_Target != targetProfile ||
        k_Manifest->m_Module != expectedModule || k_Manifest->m_Key != k_ExpectedKey ||
        k_Manifest->m_Options != input.m_OptionsDigest)
    {
        return std::nullopt;
    }
    for (const ManifestInput& entry : k_Manifest->m_Inputs)
    {
        if (entry.m_Root >= roots.size())
        {
            return std::nullopt;
        }
        const Fs::path& root = roots[entry.m_Root];
        const Fs::path k_File = root / Fs::path(entry.m_Path);
        if (!PathWithinRoot(CanonicalConfinedPath(k_File), root))
        {
            return std::nullopt;
        }
        const BoundedRead k_HeaderBytes = ReadBounded(k_File, k_HeaderMaxBytes);
        if (k_HeaderBytes.m_Status != BoundedRead::Status::Ok || TextDigest(k_HeaderBytes.m_Text) != entry.m_Digest)
        {
            return std::nullopt;
        }
    }
    const BoundedRead k_CxBytes = ReadBounded(paths.m_CxPath, k_HeaderMaxBytes);
    if (k_CxBytes.m_Status != BoundedRead::Status::Ok || TextDigest(k_CxBytes.m_Text) != k_Manifest->m_Output)
    {
        return std::nullopt;
    }
    return CImportCacheHit{paths, *k_Manifest, k_CxBytes.m_Text};
}
} // namespace Agni::BindC
