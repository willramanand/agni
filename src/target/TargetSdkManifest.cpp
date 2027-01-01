#include "target/TargetSdkManifest.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "protocol/Json.hpp"

namespace Agni
{
namespace
{

[[nodiscard]]
auto MakeManifestError(TargetErrorReason reason, std::string message, std::string_view target = {},
                       std::string detail = {}) -> std::unexpected<TargetError>
{
    return std::unexpected(TargetError{reason, std::move(message), std::string(target), std::move(detail)});
}

[[nodiscard]]
auto ToLowerAscii(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        if (k_Ch >= 'A' && k_Ch <= 'Z')
        {
            out.push_back(static_cast<char>(k_Ch - 'A' + 'a'));
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    return out;
}

[[nodiscard]]
auto IsWindowsReservedDeviceName(std::string_view segment) -> bool
{
    static constexpr std::array<std::string_view, 22> k_Reserved = {
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    const size_t k_Dot = segment.find('.');
    const std::string_view k_Stem = k_Dot == std::string_view::npos ? segment : segment.substr(0, k_Dot);
    const std::string k_Lower = ToLowerAscii(k_Stem);
    return std::find(k_Reserved.begin(), k_Reserved.end(), k_Lower) != k_Reserved.end();
}

[[nodiscard]]
auto HasIllegalWindowsChar(std::string_view segment) noexcept -> bool
{
    for (const char k_Ch : segment)
    {
        const auto k_Byte = static_cast<unsigned char>(k_Ch);
        if (k_Byte < 0x20U || k_Ch == '<' || k_Ch == '>' || k_Ch == ':' || k_Ch == '"' || k_Ch == '|' || k_Ch == '?' ||
            k_Ch == '*')
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]]
auto ValidateSegment(std::string_view segment, std::string_view fullPath) -> std::expected<void, TargetError>
{
    if (segment.empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path contains empty segment: '" + std::string(fullPath) + "'", {},
                                 std::string(fullPath));
    }
    if (segment == "." || segment == "..")
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path contains traversal segment: '" + std::string(fullPath) + "'", {},
                                 std::string(fullPath));
    }
    if (HasIllegalWindowsChar(segment))
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path contains illegal filename character: '" + std::string(fullPath) + "'", {},
                                 std::string(fullPath));
    }
    if (segment.back() == ' ' || segment.back() == '.')
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path segment ends with space or dot (invalid on Windows): '" +
                                     std::string(fullPath) + "'",
                                 {}, std::string(fullPath));
    }
    if (IsWindowsReservedDeviceName(segment))
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path contains Windows reserved device name: '" + std::string(fullPath) + "'", {},
                                 std::string(fullPath));
    }
    return {};
}

[[nodiscard]]
auto CheckNoDuplicateKeys(const Protocol::Json& node, std::string_view path) -> std::expected<void, TargetError>
{
    if (node.IsObject())
    {
        std::set<std::string, std::less<>> seen;
        for (const auto& [k_Key, k_Val] : node.Members())
        {
            if (!seen.insert(k_Key).second)
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         "duplicate JSON key '" + k_Key + "' at '" + std::string(path) + "'", {},
                                         k_Key);
            }
            const std::string k_ChildPath = std::string(path) + "." + k_Key;
            const auto k_Ok = CheckNoDuplicateKeys(k_Val, k_ChildPath);
            if (!k_Ok)
            {
                return k_Ok;
            }
        }
    }
    else if (node.IsArray())
    {
        const auto& items = node.Items();
        for (size_t i = 0; i < items.size(); ++i)
        {
            const std::string k_ChildPath = std::string(path) + "[" + std::to_string(i) + "]";
            const auto k_Ok = CheckNoDuplicateKeys(items[i], k_ChildPath);
            if (!k_Ok)
            {
                return k_Ok;
            }
        }
    }
    return {};
}

[[nodiscard]]
auto RequireNonEmptyString(const Protocol::Json& obj, std::string_view key, std::string_view context)
    -> std::expected<std::string, TargetError>
{
    const auto* val = obj.StringAt(key);
    if (val == nullptr || val->empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 std::string(context) + " missing required non-empty string field '" +
                                     std::string(key) + "'",
                                 {}, std::string(key));
    }
    return *val;
}

[[nodiscard]]
auto RequireRelativePathField(const Protocol::Json& obj, std::string_view key, std::string_view context)
    -> std::expected<std::string, TargetError>
{
    const auto k_Raw = RequireNonEmptyString(obj, key, context);
    if (!k_Raw)
    {
        return std::unexpected(k_Raw.error());
    }
    return ValidateSdkRelativePath(*k_Raw);
}

[[nodiscard]]
auto RequirePathArrayField(const Protocol::Json& obj, std::string_view key, std::string_view context)
    -> std::expected<std::vector<std::string>, TargetError>
{
    const auto* arr = obj.Get(key);
    if (arr == nullptr || !arr->IsArray() || arr->Items().empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 std::string(context) + " missing required non-empty path array '" + std::string(key) +
                                     "'",
                                 {}, std::string(key));
    }
    std::vector<std::string> out;
    out.reserve(arr->Items().size());
    for (const auto& item : arr->Items())
    {
        if (!item.IsString())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     std::string(context) + " array '" + std::string(key) +
                                         "' must contain string paths",
                                     {}, std::string(key));
        }
        const auto k_Valid = ValidateSdkRelativePath(item.Text());
        if (!k_Valid)
        {
            return std::unexpected(k_Valid.error());
        }
        out.push_back(*k_Valid);
    }
    const auto k_Collisions = CheckPathCaseCollisions(out);
    if (!k_Collisions)
    {
        return std::unexpected(k_Collisions.error());
    }
    return out;
}

[[nodiscard]]
auto LibcMatchesEnvironment(std::string_view libc, std::string_view env) noexcept -> bool
{
    if (env == "gnu")
    {
        return libc == "gnu" || libc == "glibc";
    }
    if (env == "ucrt")
    {
        return libc == "ucrt";
    }
    return libc == env;
}

[[nodiscard]]
auto IsValidElfInterpreterPath(std::string_view interp) noexcept -> bool
{
    if (interp.empty() || interp.front() != '/' || interp.back() == '/')
    {
        return false;
    }
    if (interp.find('\\') != std::string_view::npos || interp.find("//") != std::string_view::npos)
    {
        return false;
    }
    for (const char k_Ch : interp)
    {
        const auto k_Byte = static_cast<unsigned char>(k_Ch);
        if (k_Byte < 0x20U || k_Byte == 0x7FU)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]]
auto IsKnownLinkRecipe(std::string_view recipe) noexcept -> bool
{
    return recipe == "elf-gnu" || recipe == "coff-gnu";
}

[[nodiscard]]
auto IsElfObjectFormat(std::string_view format) noexcept -> bool
{
    return format == "elf64-x86-64" || format == "elf64-aarch64" || format == "elf64-riscv64";
}

[[nodiscard]]
auto IsCoffObjectFormat(std::string_view format) noexcept -> bool
{
    return format == "coff-x86-64" || format == "pe-x64" || format == "coff-aarch64" || format == "pe-arm64";
}

[[nodiscard]]
auto LinkRecipeForFlavor(LinkFlavor flavor) noexcept -> std::string_view
{
    switch (flavor)
    {
    case LinkFlavor::ElfGnu:
        return "elf-gnu";
    case LinkFlavor::CoffGnu:
        return "coff-gnu";
    case LinkFlavor::None:
    case LinkFlavor::CoffMsvc:
    case LinkFlavor::MachO:
        return {};
    }
    return {};
}

[[nodiscard]]
auto ObjectFormatMatchesTarget(std::string_view format, const TargetDescription& target) noexcept -> bool
{
    const std::string_view k_Triple = target.m_LlvmTriple != nullptr ? target.m_LlvmTriple : "";
    const std::string_view k_Arch = target.m_Arch != nullptr ? target.m_Arch : "";
    switch (ObjectFormatForTriple(k_Triple))
    {
    case ObjectFormat::Coff:
        if (k_Arch == "x86_64")
        {
            return format == "coff-x86-64" || format == "pe-x64";
        }
        if (k_Arch == "aarch64")
        {
            return format == "coff-aarch64" || format == "pe-arm64";
        }
        return false;
    case ObjectFormat::Elf:
        if (k_Arch == "x86_64")
        {
            return format == "elf64-x86-64";
        }
        if (k_Arch == "aarch64")
        {
            return format == "elf64-aarch64";
        }
        if (k_Arch == "riscv64")
        {
            return format == "elf64-riscv64";
        }
        return false;
    case ObjectFormat::MachO:
        return false;
    }
    return false;
}

[[nodiscard]]
auto OptionalPathArrayField(const Protocol::Json& obj, std::string_view key, std::string_view context)
    -> std::expected<std::vector<std::string>, TargetError>
{
    const auto* arr = obj.Get(key);
    if (arr == nullptr)
    {
        return std::vector<std::string>{};
    }
    if (!arr->IsArray())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 std::string(context) + " field '" + std::string(key) + "' must be an array", {},
                                 std::string(key));
    }
    std::vector<std::string> out;
    out.reserve(arr->Items().size());
    for (const auto& item : arr->Items())
    {
        if (!item.IsString())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     std::string(context) + " array '" + std::string(key) +
                                         "' must contain string paths",
                                     {}, std::string(key));
        }
        const auto k_Valid = ValidateSdkRelativePath(item.Text());
        if (!k_Valid)
        {
            return std::unexpected(k_Valid.error());
        }
        out.push_back(*k_Valid);
    }
    const auto k_Collisions = CheckPathCaseCollisions(out);
    if (!k_Collisions)
    {
        return std::unexpected(k_Collisions.error());
    }
    return out;
}

[[nodiscard]]
auto ParentPrefix(std::string_view path) noexcept -> std::string_view
{
    const size_t k_Slash = path.rfind('/');
    return k_Slash == std::string_view::npos ? std::string_view{} : path.substr(0, k_Slash);
}

[[nodiscard]]
auto IsSupportedExtension(std::string_view /*extension*/) noexcept -> bool
{
    // Schema v1 defines no mandatory extensions; any unknown mandatory extension fails closed.
    return false;
}

} // namespace

auto IsValidSha256Hex(std::string_view hex) noexcept -> bool
{
    if (hex.size() != 64U)
    {
        return false;
    }
    return std::all_of(hex.begin(), hex.end(),
                       [](char ch)
                       {
                           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                       });
}

auto FoldPathForWindowsCollision(std::string_view path) -> std::string
{
    return ToLowerAscii(path);
}

auto ValidateSdkRelativePath(std::string_view rawPath) -> std::expected<std::string, TargetError>
{
    if (rawPath.empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "SDK path must not be empty");
    }
    if (rawPath.front() == '/' || rawPath.front() == '\\')
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path must be relative, got absolute path: '" + std::string(rawPath) + "'", {},
                                 std::string(rawPath));
    }
    if (rawPath.size() >= 2 && ((rawPath[0] >= 'a' && rawPath[0] <= 'z') || (rawPath[0] >= 'A' && rawPath[0] <= 'Z')) &&
        rawPath[1] == ':')
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path must not contain a drive letter: '" + std::string(rawPath) + "'", {},
                                 std::string(rawPath));
    }
    if (rawPath.find('\\') != std::string_view::npos)
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path must use POSIX '/' separators: '" + std::string(rawPath) + "'", {},
                                 std::string(rawPath));
    }
    if (rawPath.back() == '/')
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "SDK path must not end with '/': '" + std::string(rawPath) + "'", {},
                                 std::string(rawPath));
    }

    size_t start = 0;
    while (start <= rawPath.size())
    {
        const size_t k_Slash = rawPath.find('/', start);
        const size_t k_End = k_Slash == std::string_view::npos ? rawPath.size() : k_Slash;
        const std::string_view k_Seg = rawPath.substr(start, k_End - start);
        const auto k_Ok = ValidateSegment(k_Seg, rawPath);
        if (!k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }
    return std::string(rawPath);
}

auto ValidateSymlinkTargetInsideRoot(std::string_view linkPath, std::string_view linkTarget)
    -> std::expected<std::string, TargetError>
{
    const auto k_ValidatedLink = ValidateSdkRelativePath(linkPath);
    if (!k_ValidatedLink)
    {
        return std::unexpected(k_ValidatedLink.error());
    }
    if (linkTarget.empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "symlink target must not be empty for '" + std::string(linkPath) + "'", {},
                                 std::string(linkPath));
    }
    if (linkTarget.front() == '/' || linkTarget.front() == '\\')
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "symlink target must not be absolute for '" + std::string(linkPath) + "': '" +
                                     std::string(linkTarget) + "'",
                                 {}, std::string(linkTarget));
    }
    if (linkTarget.size() >= 2 &&
        ((linkTarget[0] >= 'a' && linkTarget[0] <= 'z') || (linkTarget[0] >= 'A' && linkTarget[0] <= 'Z')) &&
        linkTarget[1] == ':')
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "symlink target must not contain drive letter for '" + std::string(linkPath) + "'", {},
                                 std::string(linkTarget));
    }
    if (linkTarget.find('\\') != std::string_view::npos)
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "symlink target must use POSIX '/' separators for '" + std::string(linkPath) + "'", {},
                                 std::string(linkTarget));
    }

    // Seed stack with parent directory of `linkPath`.
    std::vector<std::string> resolved;
    const std::string_view k_Parent = ParentPrefix(*k_ValidatedLink);
    if (!k_Parent.empty())
    {
        size_t start = 0;
        while (start <= k_Parent.size())
        {
            const size_t k_Slash = k_Parent.find('/', start);
            const size_t k_End = k_Slash == std::string_view::npos ? k_Parent.size() : k_Slash;
            resolved.emplace_back(k_Parent.substr(start, k_End - start));
            if (k_Slash == std::string_view::npos)
            {
                break;
            }
            start = k_Slash + 1;
        }
    }

    size_t start = 0;
    while (start <= linkTarget.size())
    {
        const size_t k_Slash = linkTarget.find('/', start);
        const size_t k_End = k_Slash == std::string_view::npos ? linkTarget.size() : k_Slash;
        const std::string_view k_Seg = linkTarget.substr(start, k_End - start);
        if (k_Seg.empty())
        {
            if (k_Slash == std::string_view::npos)
            {
                break;
            }
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "symlink target contains empty segment for '" + std::string(linkPath) + "'", {},
                                     std::string(linkTarget));
        }
        if (k_Seg == ".")
        {
            // No-op segment.
        }
        else if (k_Seg == "..")
        {
            if (resolved.empty())
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         "symlink escapes SDK root: '" + std::string(linkPath) + "' -> '" +
                                             std::string(linkTarget) + "'",
                                         {}, std::string(linkTarget));
            }
            resolved.pop_back();
        }
        else
        {
            const auto k_Ok = ValidateSegment(k_Seg, linkTarget);
            if (!k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
            resolved.emplace_back(k_Seg);
        }
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }

    if (resolved.empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "symlink resolves to SDK root itself: '" + std::string(linkPath) + "'", {},
                                 std::string(linkTarget));
    }

    std::string out;
    for (size_t i = 0; i < resolved.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back('/');
        }
        out += resolved[i];
    }
    return out;
}

auto CheckPathCaseCollisions(std::span<const std::string> paths) -> std::expected<void, TargetError>
{
    std::set<std::string, std::less<>> foldedFiles;
    std::map<std::string, std::string, std::less<>> seenDirs;
    for (const auto& path : paths)
    {
        const std::string k_Folded = FoldPathForWindowsCollision(path);
        if (!foldedFiles.insert(k_Folded).second)
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "SDK path case-folding collision (unsafe on Windows): '" + path + "'", {}, path);
        }
        std::string_view dirPrefix = ParentPrefix(path);
        while (!dirPrefix.empty())
        {
            const std::string k_DirFolded = FoldPathForWindowsCollision(dirPrefix);
            const auto [k_It, k_Inserted] = seenDirs.emplace(k_DirFolded, std::string(dirPrefix));
            if (!k_Inserted && k_It->second != dirPrefix)
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         "SDK directory case-folding collision (unsafe on Windows): '" + k_It->second +
                                             "' vs '" + std::string(dirPrefix) + "'",
                                         {}, std::string(dirPrefix));
            }
            dirPrefix = ParentPrefix(dirPrefix);
        }
    }
    return {};
}

auto ParseTargetSdkManifest(std::string_view jsonText) -> std::expected<TargetSdkManifest, TargetError>
{
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value)
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "invalid target-sdk.json: " + k_Parsed.m_Error);
    }
    const Protocol::Json& root = *k_Parsed.m_Value;
    if (!root.IsObject())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "target-sdk.json root must be a JSON object");
    }
    const auto k_DupCheck = CheckNoDuplicateKeys(root, "$");
    if (!k_DupCheck)
    {
        return std::unexpected(k_DupCheck.error());
    }

    TargetSdkManifest manifest;
    const auto k_Schema = root.IntegerAt("schema");
    if (!k_Schema || (*k_Schema != k_TargetSdkSchemaVersion && *k_Schema != k_TargetSdkSchemaVersionV2))
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "target-sdk.json requires schema integer value 1 or 2");
    }
    manifest.m_Schema = *k_Schema;
    const bool k_IsV2 = manifest.m_Schema == k_TargetSdkSchemaVersionV2;

    if (const auto* id = root.Get("id"))
    {
        if (!id->IsString() || id->Text().empty())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "target-sdk.json optional field 'id' must be a non-empty string", {}, "id");
        }
        manifest.m_Id = id->Text();
    }

    // Mandatory extensions must all be recognized; fail closed on unknown entries.
    if (const auto* mandExt = root.Get("mandatoryExtensions"))
    {
        if (!mandExt->IsArray())
        {
            return MakeManifestError(TargetErrorReason::UnsupportedMode,
                                     "target-sdk.json mandatoryExtensions must be an array");
        }
        for (const auto& item : mandExt->Items())
        {
            if (!item.IsString())
            {
                return MakeManifestError(TargetErrorReason::UnsupportedMode,
                                         "target-sdk.json mandatoryExtensions entries must be strings");
            }
            if (!IsSupportedExtension(item.Text()))
            {
                return MakeManifestError(TargetErrorReason::UnsupportedMode,
                                         "unsupported mandatory SDK extension '" + item.Text() + "'", {}, item.Text());
            }
            manifest.m_MandatoryExtensions.push_back(item.Text());
        }
    }
    if (const auto* optExt = root.Get("optionalExtensions"))
    {
        if (!optExt->IsArray())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "target-sdk.json optionalExtensions must be an array");
        }
        for (const auto& item : optExt->Items())
        {
            if (item.IsString())
            {
                manifest.m_OptionalExtensions.push_back(item.Text());
            }
        }
    }

    const auto k_Profile = RequireNonEmptyString(root, "profile", "target-sdk.json");
    if (!k_Profile)
    {
        return std::unexpected(k_Profile.error());
    }
    manifest.m_Profile = *k_Profile;

    const auto k_Triple = RequireNonEmptyString(root, "triple", "target-sdk.json");
    if (!k_Triple)
    {
        return std::unexpected(k_Triple.error());
    }
    manifest.m_Triple = *k_Triple;

    const auto k_Abi = RequireNonEmptyString(root, "abi", "target-sdk.json");
    if (!k_Abi)
    {
        return std::unexpected(k_Abi.error());
    }
    manifest.m_Abi = *k_Abi;

    const auto k_Libc = RequireNonEmptyString(root, "libc", "target-sdk.json");
    if (!k_Libc)
    {
        return std::unexpected(k_Libc.error());
    }
    manifest.m_Libc = *k_Libc;

    const auto k_Cpu = RequireNonEmptyString(root, "cpu", "target-sdk.json");
    if (!k_Cpu)
    {
        return std::unexpected(k_Cpu.error());
    }
    manifest.m_Cpu = *k_Cpu;

    if (k_IsV2)
    {
        const auto k_Env = RequireNonEmptyString(root, "environment", "target-sdk.json");
        if (!k_Env)
        {
            return std::unexpected(k_Env.error());
        }
        manifest.m_Environment = *k_Env;

        const auto k_ObjFmt = RequireNonEmptyString(root, "objectFormat", "target-sdk.json");
        if (!k_ObjFmt)
        {
            return std::unexpected(k_ObjFmt.error());
        }
        if (!IsElfObjectFormat(*k_ObjFmt) && !IsCoffObjectFormat(*k_ObjFmt))
        {
            return MakeManifestError(TargetErrorReason::UnsupportedMode,
                                     "target-sdk.json has unsupported objectFormat '" + *k_ObjFmt + "'",
                                     manifest.m_Profile, *k_ObjFmt);
        }
        manifest.m_ObjectFormat = *k_ObjFmt;

        const auto k_Recipe = RequireNonEmptyString(root, "linkRecipe", "target-sdk.json");
        if (!k_Recipe)
        {
            return std::unexpected(k_Recipe.error());
        }
        if (!IsKnownLinkRecipe(*k_Recipe))
        {
            return MakeManifestError(TargetErrorReason::UnsupportedMode,
                                     "target-sdk.json has unsupported linkRecipe '" + *k_Recipe + "'",
                                     manifest.m_Profile, *k_Recipe);
        }
        if (*k_Recipe == "elf-gnu" && !IsElfObjectFormat(manifest.m_ObjectFormat))
        {
            return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                     "linkRecipe 'elf-gnu' requires an ELF objectFormat, got '" +
                                         manifest.m_ObjectFormat + "'",
                                     manifest.m_Profile, manifest.m_ObjectFormat);
        }
        if (*k_Recipe == "coff-gnu" && !IsCoffObjectFormat(manifest.m_ObjectFormat))
        {
            return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                     "linkRecipe 'coff-gnu' requires a COFF/PE objectFormat, got '" +
                                         manifest.m_ObjectFormat + "'",
                                     manifest.m_Profile, manifest.m_ObjectFormat);
        }
        manifest.m_LinkRecipe = *k_Recipe;

        if (const auto* vendor = root.Get("vendorCatalog"))
        {
            if (!vendor->IsObject())
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         "target-sdk.json vendorCatalog must be an object", manifest.m_Profile,
                                         "vendorCatalog");
            }
            const auto k_Mode = RequireNonEmptyString(*vendor, "mode", "vendorCatalog");
            if (!k_Mode)
            {
                return std::unexpected(k_Mode.error());
            }
            if (*k_Mode != "sdk-only" && *k_Mode != "bundled" && *k_Mode != "none")
            {
                return MakeManifestError(TargetErrorReason::UnsupportedMode,
                                         "vendorCatalog has unsupported mode '" + *k_Mode + "'", manifest.m_Profile,
                                         *k_Mode);
            }
            manifest.m_VendorCatalogMode = *k_Mode;
            if (*k_Mode != "none")
            {
                const auto k_VendorPath = RequireRelativePathField(*vendor, "path", "vendorCatalog");
                if (!k_VendorPath)
                {
                    return std::unexpected(k_VendorPath.error());
                }
                manifest.m_VendorCatalogPath = *k_VendorPath;
            }
            else if (const auto* pathNode = vendor->Get("path"))
            {
                if (!pathNode->IsString())
                {
                    return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                             "vendorCatalog.path must be a string", manifest.m_Profile, "path");
                }
                if (!pathNode->Text().empty())
                {
                    const auto k_VendorPath = ValidateSdkRelativePath(pathNode->Text());
                    if (!k_VendorPath)
                    {
                        return std::unexpected(k_VendorPath.error());
                    }
                    manifest.m_VendorCatalogPath = *k_VendorPath;
                }
            }
        }

        const auto k_CrtStartup = OptionalPathArrayField(root, "crtStartup", "target-sdk.json");
        if (!k_CrtStartup)
        {
            return std::unexpected(k_CrtStartup.error());
        }
        manifest.m_CrtStartup = *k_CrtStartup;

        const auto k_ImportLibs = OptionalPathArrayField(root, "importLibs", "target-sdk.json");
        if (!k_ImportLibs)
        {
            return std::unexpected(k_ImportLibs.error());
        }
        manifest.m_ImportLibs = *k_ImportLibs;
    }

    const auto k_Sysroot = RequireRelativePathField(root, "sysroot", "target-sdk.json");
    if (!k_Sysroot)
    {
        return std::unexpected(k_Sysroot.error());
    }
    manifest.m_Sysroot = *k_Sysroot;

    const auto* interp = root.Get("interpreter");
    if (k_IsV2 && manifest.m_LinkRecipe == "coff-gnu")
    {
        if (interp != nullptr)
        {
            if (!interp->IsString())
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         "target-sdk.json field 'interpreter' must be a string", manifest.m_Profile,
                                         "interpreter");
            }
            manifest.m_Interpreter = interp->Text();
        }
    }
    else
    {
        if (interp == nullptr || !interp->IsString())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "target-sdk.json missing required string field 'interpreter'", manifest.m_Profile,
                                     "interpreter");
        }
        manifest.m_Interpreter = interp->Text();
        if (k_IsV2 && manifest.m_LinkRecipe == "elf-gnu" && !IsValidElfInterpreterPath(manifest.m_Interpreter))
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "target-sdk.json schema 2 'elf-gnu' requires a valid absolute ELF 'interpreter'",
                                     manifest.m_Profile, manifest.m_Interpreter);
        }
    }

    const auto k_IncludeRoots = RequirePathArrayField(root, "includeRoots", "target-sdk.json");
    if (!k_IncludeRoots)
    {
        return std::unexpected(k_IncludeRoots.error());
    }
    manifest.m_IncludeRoots = *k_IncludeRoots;

    const auto k_LibraryRoots = RequirePathArrayField(root, "libraryRoots", "target-sdk.json");
    if (!k_LibraryRoots)
    {
        return std::unexpected(k_LibraryRoots.error());
    }
    manifest.m_LibraryRoots = *k_LibraryRoots;

    const auto k_RuntimeAbi = root.IntegerAt("runtimeAbi");
    if (!k_RuntimeAbi || *k_RuntimeAbi != k_TargetSdkRuntimeAbiVersion)
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "target-sdk.json requires integer field 'runtimeAbi' equal to 1", manifest.m_Profile,
                                 "runtimeAbi");
    }
    manifest.m_RuntimeAbi = std::to_string(*k_RuntimeAbi);

    const auto* variants = root.Get("runtimeVariants");
    if (variants == nullptr || !variants->IsObject() || variants->Members().empty())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "target-sdk.json missing required non-empty object 'runtimeVariants'",
                                 manifest.m_Profile, "runtimeVariants");
    }
    std::vector<std::string> artifactPaths;
    for (const auto& [k_Name, k_Entry] : variants->Members())
    {
        const auto k_Kind = ParseRuntimeVariant(k_Name);
        if (!k_Kind)
        {
            return MakeManifestError(TargetErrorReason::RuntimeVariantMissing,
                                     "unknown runtime variant '" + k_Name + "' in target-sdk.json", manifest.m_Profile,
                                     k_Name);
        }
        if (!k_Entry.IsObject())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "runtimeVariants." + k_Name + " must be an object", manifest.m_Profile, k_Name);
        }
        const auto k_VarPath = RequireRelativePathField(k_Entry, "path", "runtimeVariants." + k_Name);
        if (!k_VarPath)
        {
            return std::unexpected(k_VarPath.error());
        }
        const auto k_VarSha = RequireNonEmptyString(k_Entry, "sha256", "runtimeVariants." + k_Name);
        if (!k_VarSha)
        {
            return std::unexpected(k_VarSha.error());
        }
        if (!IsValidSha256Hex(*k_VarSha))
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "runtimeVariants." + k_Name + " has invalid sha256 digest", manifest.m_Profile,
                                     *k_VarSha);
        }
        const auto* picNode = k_Entry.Get("pic");
        if (picNode == nullptr || !picNode->IsBoolean())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "runtimeVariants." + k_Name + " requires boolean field 'pic'", manifest.m_Profile,
                                     k_Name);
        }
        artifactPaths.push_back(*k_VarPath);
        manifest.m_RuntimeVariants.push_back(
            TargetSdkRuntimeVariant{*k_Kind, k_Name, *k_VarPath, *k_VarSha, picNode->AsBoolean()});
    }

    const auto* builtins = root.Get("builtins");
    if (builtins == nullptr || !builtins->IsObject())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "target-sdk.json missing required object 'builtins'", manifest.m_Profile, "builtins");
    }
    const auto k_BuiltinsPath = RequireRelativePathField(*builtins, "path", "builtins");
    if (!k_BuiltinsPath)
    {
        return std::unexpected(k_BuiltinsPath.error());
    }
    const auto k_BuiltinsSha = RequireNonEmptyString(*builtins, "sha256", "builtins");
    if (!k_BuiltinsSha)
    {
        return std::unexpected(k_BuiltinsSha.error());
    }
    if (!IsValidSha256Hex(*k_BuiltinsSha))
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "builtins has invalid sha256 digest",
                                 manifest.m_Profile, *k_BuiltinsSha);
    }
    const auto* builtinsPic = builtins->Get("pic");
    if (builtinsPic == nullptr || !builtinsPic->IsBoolean())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "builtins requires boolean field 'pic'",
                                 manifest.m_Profile, "builtins");
    }
    manifest.m_Builtins = TargetSdkBuiltins{*k_BuiltinsPath, *k_BuiltinsSha, builtinsPic->AsBoolean()};
    artifactPaths.push_back(*k_BuiltinsPath);

    const auto k_InventoryPath = RequireRelativePathField(root, "inventory", "target-sdk.json");
    if (!k_InventoryPath)
    {
        return std::unexpected(k_InventoryPath.error());
    }
    manifest.m_InventoryPath = *k_InventoryPath;
    artifactPaths.push_back(*k_InventoryPath);

    const auto k_ArtifactCollisions = CheckPathCaseCollisions(artifactPaths);
    if (!k_ArtifactCollisions)
    {
        return std::unexpected(k_ArtifactCollisions.error());
    }

    if (const auto* invSha = root.Get("inventorySha256"))
    {
        if (!invSha->IsString() || !IsValidSha256Hex(invSha->Text()))
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "target-sdk.json inventorySha256 must be a 64-char lowercase hex digest",
                                     manifest.m_Profile, "inventorySha256");
        }
        manifest.m_InventorySha256 = invSha->Text();
    }
    if (const auto* version = root.StringAt("sdkVersion"))
    {
        manifest.m_SdkVersion = *version;
    }

    return manifest;
}

auto ParseTargetSdkInventory(std::string_view jsonText) -> std::expected<TargetSdkInventory, TargetError>
{
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value)
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "invalid files.json: " + k_Parsed.m_Error);
    }
    const Protocol::Json& root = *k_Parsed.m_Value;
    if (!root.IsObject())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "files.json root must be a JSON object");
    }
    const auto k_DupCheck = CheckNoDuplicateKeys(root, "$");
    if (!k_DupCheck)
    {
        return std::unexpected(k_DupCheck.error());
    }

    TargetSdkInventory inventory;
    const auto k_Schema = root.IntegerAt("schema");
    if (!k_Schema || *k_Schema != k_TargetSdkSchemaVersion)
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "files.json requires schema integer value 1");
    }
    inventory.m_Schema = *k_Schema;

    const auto* files = root.Get("files");
    if (files == nullptr || !files->IsArray())
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete, "files.json requires array field 'files'");
    }

    std::vector<std::string> allPaths;
    allPaths.reserve(files->Items().size());
    std::set<std::string, std::less<>> fileSet;
    std::set<std::string, std::less<>> dirSet;

    for (size_t i = 0; i < files->Items().size(); ++i)
    {
        const auto& item = files->Items()[i];
        const std::string k_Ctx = "files[" + std::to_string(i) + "]";
        if (!item.IsObject())
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete, k_Ctx + " must be an object");
        }
        const auto k_Path = RequireRelativePathField(item, "path", k_Ctx);
        if (!k_Path)
        {
            return std::unexpected(k_Path.error());
        }
        const auto k_Kind = RequireNonEmptyString(item, "kind", k_Ctx);
        if (!k_Kind)
        {
            return std::unexpected(k_Kind.error());
        }

        TargetSdkInventoryEntry entry;
        entry.m_Path = *k_Path;
        entry.m_Kind = *k_Kind;

        if (*k_Kind == "file")
        {
            const auto k_Size = item.IntegerAt("size");
            if (!k_Size || *k_Size < 0)
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         k_Ctx + " requires non-negative integer field 'size'", {}, *k_Path);
            }
            const auto k_Sha = RequireNonEmptyString(item, "sha256", k_Ctx);
            if (!k_Sha)
            {
                return std::unexpected(k_Sha.error());
            }
            if (!IsValidSha256Hex(*k_Sha))
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete, k_Ctx + " has invalid sha256 digest", {},
                                         *k_Path);
            }
            if (const auto* link = item.StringAt("linkTarget"); link != nullptr && !link->empty())
            {
                return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                         k_Ctx + " regular file must not specify linkTarget", {}, *k_Path);
            }
            entry.m_SizeBytes = static_cast<uint64_t>(*k_Size);
            entry.m_Sha256 = *k_Sha;
        }
        else if (*k_Kind == "symlink")
        {
            const auto k_Target = RequireNonEmptyString(item, "linkTarget", k_Ctx);
            if (!k_Target)
            {
                return std::unexpected(k_Target.error());
            }
            const auto k_Resolved = ValidateSymlinkTargetInsideRoot(*k_Path, *k_Target);
            if (!k_Resolved)
            {
                return std::unexpected(k_Resolved.error());
            }
            entry.m_LinkTarget = *k_Target;
        }
        else
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     k_Ctx + " has unknown entry kind '" + *k_Kind + "'", {}, *k_Path);
        }

        const std::string k_Folded = FoldPathForWindowsCollision(*k_Path);
        fileSet.insert(k_Folded);
        std::string_view prefix = ParentPrefix(k_Folded);
        while (!prefix.empty())
        {
            dirSet.emplace(prefix);
            prefix = ParentPrefix(prefix);
        }

        allPaths.push_back(*k_Path);
        inventory.m_Entries.push_back(std::move(entry));
    }

    const auto k_Collisions = CheckPathCaseCollisions(allPaths);
    if (!k_Collisions)
    {
        return std::unexpected(k_Collisions.error());
    }
    for (const auto& entryPath : fileSet)
    {
        if (dirSet.contains(entryPath))
        {
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     "files.json entry conflicts with parent directory: '" + entryPath + "'", {},
                                     entryPath);
        }
    }

    return inventory;
}

auto FindManifestRuntimeVariant(const TargetSdkManifest& manifest, RuntimeVariantKind variant) noexcept
    -> const TargetSdkRuntimeVariant*
{
    for (const auto& entry : manifest.m_RuntimeVariants)
    {
        if (entry.m_Kind == variant)
        {
            return &entry;
        }
    }
    return nullptr;
}

auto ValidateManifestForTarget(const TargetSdkManifest& manifest, const TargetDescription& target,
                               std::optional<RuntimeVariantKind> requiredVariant, std::string_view expectedRuntimeAbi,
                               const TargetSdkInventory* inventory) -> std::expected<void, TargetError>
{
    const std::string_view k_TargetName = target.m_Name != nullptr ? target.m_Name : "";
    const std::string_view k_TargetTriple = target.m_LlvmTriple != nullptr ? target.m_LlvmTriple : "";
    const std::string_view k_TargetAbi = target.m_Abi != nullptr ? target.m_Abi : "";
    const std::string_view k_TargetEnv = target.m_Environment != nullptr ? target.m_Environment : "";
    const std::string_view k_TargetOs = target.m_Os != nullptr ? target.m_Os : "";

    if (manifest.m_Profile != k_TargetName)
    {
        return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                 "SDK profile '" + manifest.m_Profile + "' does not match target '" +
                                     std::string(k_TargetName) + "'",
                                 k_TargetName, manifest.m_Profile);
    }
    if (manifest.m_Triple != k_TargetTriple)
    {
        return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                 "SDK triple '" + manifest.m_Triple + "' does not match target triple '" +
                                     std::string(k_TargetTriple) + "'",
                                 k_TargetName, manifest.m_Triple);
    }
    if (manifest.m_Abi != k_TargetAbi)
    {
        return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                 "SDK ABI '" + manifest.m_Abi + "' does not match target ABI '" +
                                     std::string(k_TargetAbi) + "'",
                                 k_TargetName, manifest.m_Abi);
    }
    if (!LibcMatchesEnvironment(manifest.m_Libc, k_TargetEnv))
    {
        return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                 "SDK libc '" + manifest.m_Libc + "' is incompatible with target environment '" +
                                     std::string(k_TargetEnv) + "'",
                                 k_TargetName, manifest.m_Libc);
    }
    const std::string_view k_ExpectedCpu = DefaultTargetCpu(target);
    if (manifest.m_Cpu != k_ExpectedCpu)
    {
        return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                 "SDK CPU '" + manifest.m_Cpu + "' does not match target baseline CPU '" +
                                     std::string(k_ExpectedCpu) + "'",
                                 k_TargetName, manifest.m_Cpu);
    }
    if (manifest.m_Schema == k_TargetSdkSchemaVersionV2)
    {
        if (manifest.m_Environment != k_TargetEnv)
        {
            return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                     "SDK environment '" + manifest.m_Environment +
                                         "' does not match target environment '" + std::string(k_TargetEnv) + "'",
                                     k_TargetName, manifest.m_Environment);
        }
        const std::string_view k_ExpectedRecipe = LinkRecipeForFlavor(TargetLinkFlavor(target));
        if (k_ExpectedRecipe.empty() || manifest.m_LinkRecipe != k_ExpectedRecipe)
        {
            return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                     "SDK linkRecipe '" + manifest.m_LinkRecipe +
                                         "' does not match target link recipe '" +
                                         std::string(k_ExpectedRecipe.empty() ? "none" : k_ExpectedRecipe) + "'",
                                     k_TargetName, manifest.m_LinkRecipe);
        }
        if (!ObjectFormatMatchesTarget(manifest.m_ObjectFormat, target))
        {
            return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                     "SDK objectFormat '" + manifest.m_ObjectFormat + "' does not match target '" +
                                         std::string(k_TargetName) + "'",
                                     k_TargetName, manifest.m_ObjectFormat);
        }
    }
    if (!expectedRuntimeAbi.empty() && manifest.m_RuntimeAbi != expectedRuntimeAbi)
    {
        return MakeManifestError(TargetErrorReason::SdkTargetMismatch,
                                 "SDK runtimeAbi '" + manifest.m_RuntimeAbi + "' does not match expected '" +
                                     std::string(expectedRuntimeAbi) + "'",
                                 k_TargetName, manifest.m_RuntimeAbi);
    }
    if (k_TargetOs == "linux" && k_TargetEnv == "gnu" && !IsValidElfInterpreterPath(manifest.m_Interpreter))
    {
        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                 "Linux glibc target SDK requires a valid absolute dynamic linker 'interpreter'",
                                 k_TargetName, "interpreter");
    }

    if (requiredVariant.has_value() && FindManifestRuntimeVariant(manifest, *requiredVariant) == nullptr)
    {
        return MakeManifestError(TargetErrorReason::RuntimeVariantMissing,
                                 "SDK for '" + std::string(k_TargetName) + "' does not provide runtime variant '" +
                                     std::string(RuntimeVariantName(*requiredVariant)) + "'",
                                 k_TargetName, std::string(RuntimeVariantName(*requiredVariant)));
    }

    if (inventory != nullptr)
    {
        const auto k_CheckFile = [&](const std::string& path, const std::string& expectedSha,
                                     std::string_view role) -> std::expected<void, TargetError>
        {
            for (const auto& entry : inventory->m_Entries)
            {
                if (entry.m_Path == path)
                {
                    if (entry.m_Kind != "file")
                    {
                        return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                                 std::string(role) + " '" + path + "' must be a regular file",
                                                 k_TargetName, path);
                    }
                    if (entry.m_Sha256 != expectedSha)
                    {
                        return MakeManifestError(TargetErrorReason::SdkChanged,
                                                 std::string(role) + " '" + path + "' digest disagrees with inventory",
                                                 k_TargetName, path);
                    }
                    return {};
                }
            }
            return MakeManifestError(TargetErrorReason::SysrootIncomplete,
                                     std::string(role) + " '" + path + "' missing from files.json inventory",
                                     k_TargetName, path);
        };
        for (const auto& var : manifest.m_RuntimeVariants)
        {
            const auto k_Ok = k_CheckFile(var.m_Path, var.m_Sha256, "runtime variant " + var.m_Name);
            if (!k_Ok)
            {
                return k_Ok;
            }
        }
        const auto k_BuiltinsOk = k_CheckFile(manifest.m_Builtins.m_Path, manifest.m_Builtins.m_Sha256, "builtins");
        if (!k_BuiltinsOk)
        {
            return k_BuiltinsOk;
        }
    }

    return {};
}

} // namespace Agni
