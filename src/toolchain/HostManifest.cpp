#include "toolchain/HostManifest.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "platform/Files.hpp"
#include "protocol/Json.hpp"
#include "target/TargetSdkManifest.hpp"

namespace Agni::Toolchain
{
namespace
{

constexpr size_t k_MaxHostManifestBytes = size_t{4} * 1024 * 1024;
constexpr size_t k_MaxHostInventoryBytes = size_t{64} * 1024 * 1024;
constexpr size_t k_MaxHostFileBytes = size_t{2} * 1024 * 1024 * 1024;

[[nodiscard]]
auto MakeError(ToolchainErrorReason reason, std::string message, std::string_view source = {},
               std::string_view role = {}, std::string_view detail = {}) -> std::unexpected<ToolchainError>
{
    return std::unexpected(
        ToolchainError{reason, std::move(message), std::string(source), std::string(role), std::string(detail)});
}

// FIPS 180-4 SHA-256 constants and helpers.
constexpr std::array<uint32_t, 64> k_Sha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

[[nodiscard]]
constexpr auto Rotr32(uint32_t value, unsigned shift) noexcept -> uint32_t
{
    return (value >> shift) | (value << (32U - shift));
}

void Sha256Transform(std::array<uint32_t, 8>& state, const uint8_t block[64]) noexcept
{
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16; ++i)
    {
        const size_t k_Off = i * 4;
        w[i] = (static_cast<uint32_t>(block[k_Off]) << 24U) | (static_cast<uint32_t>(block[k_Off + 1]) << 16U) |
               (static_cast<uint32_t>(block[k_Off + 2]) << 8U) | static_cast<uint32_t>(block[k_Off + 3]);
    }
    for (size_t i = 16; i < 64; ++i)
    {
        const uint32_t k_S0 = Rotr32(w[i - 15], 7U) ^ Rotr32(w[i - 15], 18U) ^ (w[i - 15] >> 3U);
        const uint32_t k_S1 = Rotr32(w[i - 2], 17U) ^ Rotr32(w[i - 2], 19U) ^ (w[i - 2] >> 10U);
        w[i] = w[i - 16] + k_S0 + w[i - 7] + k_S1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (size_t i = 0; i < 64; ++i)
    {
        const uint32_t k_S1 = Rotr32(e, 6U) ^ Rotr32(e, 11U) ^ Rotr32(e, 25U);
        const uint32_t k_Ch = (e & f) ^ ((~e) & g);
        const uint32_t k_Temp1 = h + k_S1 + k_Ch + k_Sha256K[i] + w[i];
        const uint32_t k_S0 = Rotr32(a, 2U) ^ Rotr32(a, 13U) ^ Rotr32(a, 22U);
        const uint32_t k_Maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t k_Temp2 = k_S0 + k_Maj;

        h = g;
        g = f;
        f = e;
        e = d + k_Temp1;
        d = c;
        c = b;
        b = a;
        a = k_Temp1 + k_Temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

[[nodiscard]]
auto CheckNoDuplicateKeys(const Protocol::Json& node, ToolchainErrorReason reason, std::string_view context)
    -> std::expected<void, ToolchainError>
{
    if (node.IsObject())
    {
        std::set<std::string, std::less<>> seen;
        for (const auto& [k_Key, k_Value] : node.Members())
        {
            if (!seen.insert(k_Key).second)
            {
                return MakeError(reason,
                                 "duplicate JSON key '" + k_Key + "' in " + std::string(context),
                                 context, {}, k_Key);
            }
            const auto k_Child = CheckNoDuplicateKeys(k_Value, reason, context);
            if (!k_Child)
            {
                return k_Child;
            }
        }
    }
    else if (node.IsArray())
    {
        for (const auto& k_Item : node.Items())
        {
            const auto k_Child = CheckNoDuplicateKeys(k_Item, reason, context);
            if (!k_Child)
            {
                return k_Child;
            }
        }
    }
    return {};
}

[[nodiscard]]
auto RequireString(const Protocol::Json& obj, std::string_view key, ToolchainErrorReason reason,
                   std::string_view context) -> std::expected<std::string, ToolchainError>
{
    const auto* k_Val = obj.Get(key);
    if (!k_Val || !k_Val->IsString() || k_Val->Text().empty())
    {
        return MakeError(reason,
                         std::string(context) + ": missing or invalid non-empty string field '" + std::string(key) +
                             "'",
                         context, {}, key);
    }
    return k_Val->Text();
}

[[nodiscard]]
auto RequirePathField(const Protocol::Json& obj, std::string_view key, std::string_view context)
    -> std::expected<std::string, ToolchainError>
{
    const auto k_Raw = RequireString(obj, key, ToolchainErrorReason::ManifestInvalid, context);
    if (!k_Raw)
    {
        return std::unexpected(k_Raw.error());
    }
    return ValidateHostRelativePath(*k_Raw);
}

[[nodiscard]]
auto RequireSha256Field(const Protocol::Json& obj, std::string_view key, ToolchainErrorReason reason,
                        std::string_view context) -> std::expected<std::string, ToolchainError>
{
    const auto k_Raw = RequireString(obj, key, reason, context);
    if (!k_Raw)
    {
        return std::unexpected(k_Raw.error());
    }
    if (!IsValidSha256Hex(*k_Raw))
    {
        return MakeError(reason,
                         std::string(context) + ": invalid sha256 digest in '" + std::string(key) + "'", context, {},
                         *k_Raw);
    }
    return *k_Raw;
}

[[nodiscard]]
auto IsValidModeString(std::string_view mode) noexcept -> bool
{
    return mode == "bundled" || mode == "system" || mode == "development";
}

[[nodiscard]]
auto CheckUniquePositiveIntArray(const Protocol::Json& obj, std::string_view key, std::string_view context)
    -> std::expected<std::vector<int64_t>, ToolchainError>
{
    const auto* k_Arr = obj.Get(key);
    if (!k_Arr || !k_Arr->IsArray() || k_Arr->Items().empty())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid,
                         std::string(context) + ": '" + std::string(key) + "' must be a non-empty array of integers",
                         context, {}, key);
    }
    std::vector<int64_t> values;
    values.reserve(k_Arr->Items().size());
    std::set<int64_t> seen;
    for (const auto& k_Item : k_Arr->Items())
    {
        const auto k_Int = k_Item.IsNumber() ? k_Item.Integer() : std::nullopt;
        if (!k_Int || *k_Int <= 0)
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             std::string(context) + ": '" + std::string(key) + "' entries must be positive integers",
                             context, {}, key);
        }
        if (!seen.insert(*k_Int).second)
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             std::string(context) + ": duplicate value in '" + std::string(key) + "'", context, {},
                             key);
        }
        values.push_back(*k_Int);
    }
    return values;
}

[[nodiscard]]
auto ParseStringArray(const Protocol::Json& obj, std::string_view key, bool required, std::string_view context)
    -> std::expected<std::vector<std::string>, ToolchainError>
{
    const auto* k_Arr = obj.Get(key);
    if (!k_Arr)
    {
        if (required)
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             std::string(context) + ": missing array field '" + std::string(key) + "'", context, {},
                             key);
        }
        return std::vector<std::string>{};
    }
    if (!k_Arr->IsArray())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid,
                         std::string(context) + ": field '" + std::string(key) + "' must be an array", context, {},
                         key);
    }
    std::vector<std::string> out;
    out.reserve(k_Arr->Items().size());
    std::set<std::string, std::less<>> seen;
    for (const auto& k_Item : k_Arr->Items())
    {
        if (!k_Item.IsString() || k_Item.Text().empty())
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             std::string(context) + ": '" + std::string(key) + "' entries must be non-empty strings",
                             context, {}, key);
        }
        if (!seen.insert(k_Item.Text()).second)
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             std::string(context) + ": duplicate entry '" + k_Item.Text() + "' in '" +
                                 std::string(key) + "'",
                             context, {}, k_Item.Text());
        }
        out.push_back(k_Item.Text());
    }
    return out;
}

[[nodiscard]]
auto CheckFileDirConflicts(const std::vector<HostInventoryEntry>& files, std::string_view context)
    -> std::expected<void, ToolchainError>
{
    std::set<std::string, std::less<>> dirPrefixes;
    for (const auto& k_Entry : files)
    {
        size_t pos = 0;
        while ((pos = k_Entry.m_Path.find('/', pos)) != std::string::npos)
        {
            dirPrefixes.insert(FoldPathForWindowsCollision(std::string_view(k_Entry.m_Path).substr(0, pos)));
            ++pos;
        }
    }
    for (const auto& k_Entry : files)
    {
        const std::string k_Folded = FoldPathForWindowsCollision(k_Entry.m_Path);
        if (dirPrefixes.contains(k_Folded))
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid,
                             std::string(context) + ": file/directory collision at '" + k_Entry.m_Path + "'", context,
                             {}, k_Entry.m_Path);
        }
    }
    return {};
}

[[nodiscard]]
auto IsUnderExcludedDir(std::string_view relPath, const std::vector<std::string>& excludedDirs) -> bool
{
    for (const auto& k_Dir : excludedDirs)
    {
        if (k_Dir.empty())
        {
            continue;
        }
        if (relPath == k_Dir || (relPath.size() > k_Dir.size() && relPath.starts_with(k_Dir) &&
                                 relPath[k_Dir.size()] == '/'))
        {
            return true;
        }
    }
    return false;
}

[[nodiscard]]
auto ParentRelativeDir(std::string_view relPath) -> std::string
{
    const size_t k_Slash = relPath.rfind('/');
    return k_Slash == std::string_view::npos ? std::string{} : std::string(relPath.substr(0, k_Slash));
}

} // namespace

auto ToolchainErrorReasonCode(ToolchainErrorReason reason) noexcept -> std::string_view
{
    switch (reason)
    {
    case ToolchainErrorReason::ManifestInvalid:
        return "manifest_invalid";
    case ToolchainErrorReason::ManifestMissing:
        return "manifest_missing";
    case ToolchainErrorReason::InventoryInvalid:
        return "inventory_invalid";
    case ToolchainErrorReason::InventoryMismatch:
        return "inventory_mismatch";
    case ToolchainErrorReason::UnsupportedSchema:
        return "unsupported_schema";
    case ToolchainErrorReason::UnsupportedFeature:
        return "unsupported_feature";
    case ToolchainErrorReason::PathInvalid:
        return "path_invalid";
    case ToolchainErrorReason::CaseCollision:
        return "case_collision";
    case ToolchainErrorReason::BrokenInstallation:
        return "broken_installation";
    case ToolchainErrorReason::InvalidMode:
        return "invalid_mode";
    case ToolchainErrorReason::InvalidOverride:
        return "invalid_override";
    case ToolchainErrorReason::ToolMissing:
        return "tool_missing";
    case ToolchainErrorReason::SdkMissing:
        return "sdk_missing";
    case ToolchainErrorReason::SdkMismatch:
        return "sdk_mismatch";
    case ToolchainErrorReason::SdkInvalid:
        return "sdk_invalid";
    case ToolchainErrorReason::TargetUnknown:
        return "target_unknown";
    case ToolchainErrorReason::TargetUnsupported:
        return "target_unsupported";
    case ToolchainErrorReason::RunnerMissing:
        return "runner_missing";
    case ToolchainErrorReason::IoError:
        return "io_error";
    }
    return "manifest_invalid";
}

auto ComputeSha256Hex(std::string_view bytes) -> std::string
{
    std::array<uint32_t, 8> state = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                     0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(bytes.data());
    size_t remaining = bytes.size();
    while (remaining >= 64U)
    {
        Sha256Transform(state, ptr);
        ptr += 64U;
        remaining -= 64U;
    }

    std::array<uint8_t, 128> tail{};
    for (size_t i = 0; i < remaining; ++i)
    {
        tail[i] = ptr[i];
    }
    tail[remaining] = 0x80U;

    const size_t k_PadLen = (remaining < 56U) ? 64U : 128U;
    const uint64_t k_BitLen = static_cast<uint64_t>(bytes.size()) * 8ULL;
    for (size_t i = 0; i < 8; ++i)
    {
        tail[k_PadLen - 1U - i] = static_cast<uint8_t>((k_BitLen >> (i * 8U)) & 0xFFU);
    }

    Sha256Transform(state, tail.data());
    if (k_PadLen == 128U)
    {
        Sha256Transform(state, tail.data() + 64U);
    }

    static constexpr char k_Hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64U);
    for (const uint32_t k_Word : state)
    {
        for (int shift = 28; shift >= 0; shift -= 4)
        {
            out.push_back(k_Hex[(k_Word >> static_cast<unsigned>(shift)) & 0x0FU]);
        }
    }
    return out;
}

auto ComputeFileSha256Hex(const std::filesystem::path& path) -> std::expected<std::string, ToolchainError>
{
    const auto k_Read = ReadBounded(path, k_MaxHostFileBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeError(ToolchainErrorReason::IoError,
                         "failed to read regular file for hashing: '" + Utf8PathToString(path) + "'",
                         Utf8PathToString(path));
    }
    return ComputeSha256Hex(k_Read.m_Text);
}

auto Utf8PathToString(const std::filesystem::path& path) -> std::string
{
    const std::u8string k_U8 = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(k_U8.data()), k_U8.size());
}

auto StringToUtf8Path(std::string_view utf8) -> std::filesystem::path
{
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

auto ValidateHostRelativePath(std::string_view rawPath) -> std::expected<std::string, ToolchainError>
{
    const auto k_Ok = ValidateSdkRelativePath(rawPath);
    if (!k_Ok)
    {
        return MakeError(ToolchainErrorReason::PathInvalid, k_Ok.error().m_Message, "path", {}, rawPath);
    }
    return *k_Ok;
}

auto IsSupportedHostFeature(std::string_view feature) noexcept -> bool
{
    static constexpr std::array<std::string_view, 15> k_Features = {
        "native", "llvm",       "fast",     "c-import", "c-source", "bind-c", "static-lib", "shared-lib",
        "debug",  "symbolizer", "coverage", "profile",  "asan",     "tsan",   "lto"};
    return std::find(k_Features.begin(), k_Features.end(), feature) != k_Features.end();
}

auto ParseHostManifest(std::string_view jsonText) -> std::expected<HostManifest, ToolchainError>
{
    constexpr std::string_view k_Ctx = "toolchain.json";
    if (jsonText.size() > k_MaxHostManifestBytes)
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json exceeds maximum allowed size", k_Ctx);
    }
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value)
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "invalid JSON in toolchain.json: " + k_Parsed.m_Error,
                         k_Ctx);
    }
    const Protocol::Json& root = *k_Parsed.m_Value;
    if (!root.IsObject())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json root must be an object", k_Ctx);
    }
    if (const auto k_Dup = CheckNoDuplicateKeys(root, ToolchainErrorReason::ManifestInvalid, k_Ctx); !k_Dup)
    {
        return std::unexpected(k_Dup.error());
    }

    const auto k_Schema = root.IntegerAt("schema");
    if (!k_Schema)
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json missing integer 'schema'", k_Ctx);
    }
    if (*k_Schema != k_HostManifestSchemaVersion)
    {
        return MakeError(ToolchainErrorReason::UnsupportedSchema,
                         "unsupported toolchain.json schema version: " + std::to_string(*k_Schema), k_Ctx, {},
                         std::to_string(*k_Schema));
    }

    HostManifest manifest;
    manifest.m_Schema = *k_Schema;

    auto id = RequireString(root, "id", ToolchainErrorReason::ManifestInvalid, k_Ctx);
    if (!id)
    {
        return std::unexpected(id.error());
    }
    manifest.m_Id = std::move(*id);

    auto buildId = RequireString(root, "compilerBuildId", ToolchainErrorReason::ManifestInvalid, k_Ctx);
    if (!buildId)
    {
        return std::unexpected(buildId.error());
    }
    manifest.m_CompilerBuildId = std::move(*buildId);

    const auto* k_HostObj = root.Get("host");
    if (!k_HostObj || !k_HostObj->IsObject())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json missing object 'host'", k_Ctx);
    }
    auto hostOs = RequireString(*k_HostObj, "os", ToolchainErrorReason::ManifestInvalid, "toolchain.json.host");
    if (!hostOs)
    {
        return std::unexpected(hostOs.error());
    }
    auto hostArch = RequireString(*k_HostObj, "arch", ToolchainErrorReason::ManifestInvalid, "toolchain.json.host");
    if (!hostArch)
    {
        return std::unexpected(hostArch.error());
    }
    manifest.m_Host.m_Os = std::move(*hostOs);
    manifest.m_Host.m_Arch = std::move(*hostArch);

    auto mode = RequireString(root, "mode", ToolchainErrorReason::ManifestInvalid, k_Ctx);
    if (!mode)
    {
        return std::unexpected(mode.error());
    }
    if (!IsValidModeString(*mode))
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json invalid mode: '" + *mode + "'", k_Ctx,
                         {}, *mode);
    }
    manifest.m_Mode = std::move(*mode);

    auto defaultProfile = RequireString(root, "defaultProfile", ToolchainErrorReason::ManifestInvalid, k_Ctx);
    if (!defaultProfile)
    {
        return std::unexpected(defaultProfile.error());
    }
    manifest.m_DefaultProfile = std::move(*defaultProfile);

    const auto* k_LlvmObj = root.Get("llvm");
    if (!k_LlvmObj || !k_LlvmObj->IsObject())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json missing object 'llvm'", k_Ctx);
    }
    auto llvmVer = RequireString(*k_LlvmObj, "version", ToolchainErrorReason::ManifestInvalid, "toolchain.json.llvm");
    if (!llvmVer)
    {
        return std::unexpected(llvmVer.error());
    }
    auto resourceDir = RequirePathField(*k_LlvmObj, "resourceDir", "toolchain.json.llvm");
    if (!resourceDir)
    {
        return std::unexpected(resourceDir.error());
    }
    manifest.m_Llvm.m_Version = std::move(*llvmVer);
    manifest.m_Llvm.m_ResourceDir = std::move(*resourceDir);

    const auto* k_ToolsObj = root.Get("tools");
    if (!k_ToolsObj || !k_ToolsObj->IsObject())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json missing object 'tools'", k_Ctx);
    }
    for (const auto& [k_Key, k_Val] : k_ToolsObj->Members())
    {
        if (!k_Val.IsString() || k_Val.Text().empty())
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             "toolchain.json.tools: '" + k_Key + "' must be a non-empty string", k_Ctx, k_Key);
        }
        auto rel = ValidateHostRelativePath(k_Val.Text());
        if (!rel)
        {
            return std::unexpected(rel.error());
        }
        if (k_Key == "llvm")
        {
            manifest.m_Tools.m_Llvm = std::move(*rel);
        }
        else if (k_Key == "clang")
        {
            manifest.m_Tools.m_Clang = std::move(*rel);
        }
        else if (k_Key == "lldElf")
        {
            manifest.m_Tools.m_LldElf = std::move(*rel);
        }
        else if (k_Key == "lldCoff")
        {
            manifest.m_Tools.m_LldCoff = std::move(*rel);
        }
        else if (k_Key == "lldMinGW")
        {
            manifest.m_Tools.m_LldMinGW = std::move(*rel);
        }
        else if (k_Key == "ar")
        {
            manifest.m_Tools.m_Ar = std::move(*rel);
        }
        else if (k_Key == "libclang")
        {
            manifest.m_Tools.m_Libclang = std::move(*rel);
        }
        else if (k_Key == "symbolizer")
        {
            manifest.m_Tools.m_Symbolizer = std::move(*rel);
        }
        else if (k_Key == "profdata")
        {
            manifest.m_Tools.m_Profdata = std::move(*rel);
        }
        else if (k_Key == "cov")
        {
            manifest.m_Tools.m_Cov = std::move(*rel);
        }
        else
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             "toolchain.json.tools: unknown tool key '" + k_Key + "'", k_Ctx, k_Key);
        }
    }

    const auto* k_InvObj = root.Get("inventory");
    if (!k_InvObj || !k_InvObj->IsObject())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json missing object 'inventory'", k_Ctx);
    }
    auto invPath = RequirePathField(*k_InvObj, "path", "toolchain.json.inventory");
    if (!invPath)
    {
        return std::unexpected(invPath.error());
    }
    auto invSha =
        RequireSha256Field(*k_InvObj, "sha256", ToolchainErrorReason::ManifestInvalid, "toolchain.json.inventory");
    if (!invSha)
    {
        return std::unexpected(invSha.error());
    }
    manifest.m_Inventory.m_Path = std::move(*invPath);
    manifest.m_Inventory.m_Sha256 = std::move(*invSha);

    auto sdkSchemas = CheckUniquePositiveIntArray(root, "sdkSchemas", k_Ctx);
    if (!sdkSchemas)
    {
        return std::unexpected(sdkSchemas.error());
    }
    manifest.m_SdkSchemas = std::move(*sdkSchemas);

    auto runtimeAbis = CheckUniquePositiveIntArray(root, "runtimeAbis", k_Ctx);
    if (!runtimeAbis)
    {
        return std::unexpected(runtimeAbis.error());
    }
    manifest.m_RuntimeAbis = std::move(*runtimeAbis);

    auto features = ParseStringArray(root, "features", true, k_Ctx);
    if (!features)
    {
        return std::unexpected(features.error());
    }
    manifest.m_Features = std::move(*features);

    auto mandatory = ParseStringArray(root, "mandatoryFeatures", false, k_Ctx);
    if (!mandatory)
    {
        return std::unexpected(mandatory.error());
    }
    for (const auto& k_Feat : *mandatory)
    {
        if (!IsSupportedHostFeature(k_Feat))
        {
            return MakeError(ToolchainErrorReason::UnsupportedFeature,
                             "toolchain.json declares unknown mandatory feature: '" + k_Feat + "'", k_Ctx, {}, k_Feat);
        }
        if (std::find(manifest.m_Features.begin(), manifest.m_Features.end(), k_Feat) == manifest.m_Features.end())
        {
            return MakeError(ToolchainErrorReason::UnsupportedFeature,
                             "toolchain.json mandatory feature missing from 'features': '" + k_Feat + "'", k_Ctx, {},
                             k_Feat);
        }
    }
    manifest.m_MandatoryFeatures = std::move(*mandatory);

    const auto* k_TargetsArr = root.Get("targets");
    if (!k_TargetsArr || !k_TargetsArr->IsArray())
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid, "toolchain.json missing array 'targets'", k_Ctx);
    }
    std::vector<std::string> boundPaths;
    boundPaths.push_back(manifest.m_Inventory.m_Path);
    std::set<std::string, std::less<>> seenProfiles;
    bool foundDefaultProfile = false;
    for (const auto& k_Item : k_TargetsArr->Items())
    {
        if (!k_Item.IsObject())
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             "toolchain.json 'targets' entries must be objects", k_Ctx);
        }
        auto profile = RequireString(k_Item, "profile", ToolchainErrorReason::ManifestInvalid, "toolchain.json.targets");
        if (!profile)
        {
            return std::unexpected(profile.error());
        }
        if (!seenProfiles.insert(*profile).second)
        {
            return MakeError(ToolchainErrorReason::ManifestInvalid,
                             "toolchain.json duplicate target profile: '" + *profile + "'", k_Ctx, {}, *profile);
        }
        auto targetManifest = RequirePathField(k_Item, "manifest", "toolchain.json.targets");
        if (!targetManifest)
        {
            return std::unexpected(targetManifest.error());
        }
        auto targetSha = RequireSha256Field(k_Item, "sha256", ToolchainErrorReason::ManifestInvalid,
                                            "toolchain.json.targets");
        if (!targetSha)
        {
            return std::unexpected(targetSha.error());
        }
        if (*profile == manifest.m_DefaultProfile)
        {
            foundDefaultProfile = true;
        }
        boundPaths.push_back(*targetManifest);
        manifest.m_Targets.push_back(HostTargetRef{std::move(*profile), std::move(*targetManifest),
                                                   std::move(*targetSha)});
    }
    if (!manifest.m_Targets.empty() && !foundDefaultProfile)
    {
        return MakeError(ToolchainErrorReason::ManifestInvalid,
                         "toolchain.json defaultProfile '" + manifest.m_DefaultProfile +
                             "' is not listed in 'targets'",
                         k_Ctx, {}, manifest.m_DefaultProfile);
    }
    if (const auto k_Col = CheckPathCaseCollisions(boundPaths); !k_Col)
    {
        return MakeError(ToolchainErrorReason::CaseCollision, k_Col.error().m_Message, k_Ctx, {}, k_Col.error().m_Detail);
    }
    return manifest;
}

auto ParseHostInventory(std::string_view jsonText, std::string_view inventoryPath)
    -> std::expected<HostInventory, ToolchainError>
{
    const std::string_view k_Ctx = inventoryPath.empty() ? std::string_view{"host-files.json"} : inventoryPath;
    if (jsonText.size() > k_MaxHostInventoryBytes)
    {
        return MakeError(ToolchainErrorReason::InventoryInvalid, "host inventory exceeds maximum allowed size", k_Ctx);
    }
    const auto k_Parsed = Protocol::TryParseJson(jsonText);
    if (!k_Parsed.m_Value)
    {
        return MakeError(ToolchainErrorReason::InventoryInvalid,
                         "invalid JSON in " + std::string(k_Ctx) + ": " + k_Parsed.m_Error, k_Ctx);
    }
    const Protocol::Json& root = *k_Parsed.m_Value;
    if (!root.IsObject())
    {
        return MakeError(ToolchainErrorReason::InventoryInvalid, "host inventory root must be an object", k_Ctx);
    }
    if (const auto k_Dup = CheckNoDuplicateKeys(root, ToolchainErrorReason::InventoryInvalid, k_Ctx); !k_Dup)
    {
        return std::unexpected(k_Dup.error());
    }
    const auto k_Schema = root.IntegerAt("schema");
    if (!k_Schema)
    {
        return MakeError(ToolchainErrorReason::InventoryInvalid, "host inventory missing integer 'schema'", k_Ctx);
    }
    if (*k_Schema != k_HostInventorySchemaVersion)
    {
        return MakeError(ToolchainErrorReason::UnsupportedSchema,
                         "unsupported host inventory schema version: " + std::to_string(*k_Schema), k_Ctx, {},
                         std::to_string(*k_Schema));
    }
    const auto* k_Files = root.Get("files");
    if (!k_Files || !k_Files->IsArray())
    {
        return MakeError(ToolchainErrorReason::InventoryInvalid, "host inventory missing array 'files'", k_Ctx);
    }

    HostInventory inv;
    inv.m_Schema = *k_Schema;
    inv.m_Files.reserve(k_Files->Items().size());
    std::vector<std::string> rawPaths;
    rawPaths.reserve(k_Files->Items().size());

    const std::string k_FoldedSelf = FoldPathForWindowsCollision(k_Ctx);
    std::string prevPath;
    for (const auto& k_Item : k_Files->Items())
    {
        if (!k_Item.IsObject())
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid, "host inventory entry must be an object", k_Ctx);
        }
        auto rawPath = RequireString(k_Item, "path", ToolchainErrorReason::InventoryInvalid, k_Ctx);
        if (!rawPath)
        {
            return std::unexpected(rawPath.error());
        }
        auto path = ValidateHostRelativePath(*rawPath);
        if (!path)
        {
            return std::unexpected(path.error());
        }
        const std::string k_Folded = FoldPathForWindowsCollision(*path);
        if (k_Folded == "toolchain.json" || k_Folded == "host-files.json" || k_Folded == k_FoldedSelf)
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid,
                             "host inventory must not list self-referential metadata file: '" + *path + "'", k_Ctx, {},
                             *path);
        }
        if (!prevPath.empty() && *path <= prevPath)
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid,
                             "host inventory entries must be strictly sorted and unique: '" + *path + "' after '" +
                                 prevPath + "'",
                             k_Ctx, {}, *path);
        }
        prevPath = *path;

        const auto k_Size = k_Item.IntegerAt("size");
        if (!k_Size || *k_Size < 0)
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid,
                             "host inventory entry '" + *path + "' has invalid non-negative integer 'size'", k_Ctx, {},
                             *path);
        }
        auto sha = RequireSha256Field(k_Item, "sha256", ToolchainErrorReason::InventoryInvalid, k_Ctx);
        if (!sha)
        {
            return std::unexpected(sha.error());
        }
        auto role = RequireString(k_Item, "role", ToolchainErrorReason::InventoryInvalid, k_Ctx);
        if (!role)
        {
            return std::unexpected(role.error());
        }
        const auto* k_Exec = k_Item.Get("executable");
        if (!k_Exec || !k_Exec->IsBoolean())
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid,
                             "host inventory entry '" + *path + "' missing boolean 'executable'", k_Ctx, {}, *path);
        }
        auto component = RequireString(k_Item, "component", ToolchainErrorReason::InventoryInvalid, k_Ctx);
        if (!component)
        {
            return std::unexpected(component.error());
        }
        std::optional<std::string> machine;
        if (const auto* k_Machine = k_Item.Get("machine"); k_Machine != nullptr && !k_Machine->IsNull())
        {
            if (!k_Machine->IsString() || k_Machine->Text().empty())
            {
                return MakeError(ToolchainErrorReason::InventoryInvalid,
                                 "host inventory entry '" + *path + "' has invalid 'machine' field", k_Ctx, {}, *path);
            }
            machine = k_Machine->Text();
        }
        rawPaths.push_back(*path);
        inv.m_Files.push_back(HostInventoryEntry{std::move(*path), static_cast<uint64_t>(*k_Size), std::move(*sha),
                                                 std::move(*role), k_Exec->AsBoolean(), std::move(*component),
                                                 std::move(machine)});
    }

    if (const auto k_Col = CheckPathCaseCollisions(rawPaths); !k_Col)
    {
        return MakeError(ToolchainErrorReason::CaseCollision, k_Col.error().m_Message, k_Ctx, {},
                         k_Col.error().m_Detail);
    }
    if (const auto k_Conflict = CheckFileDirConflicts(inv.m_Files, k_Ctx); !k_Conflict)
    {
        return std::unexpected(k_Conflict.error());
    }
    return inv;
}

auto VerifyHostInventory(const std::filesystem::path& root, const HostManifest& manifest,
                         const HostInventory& inventory, std::string_view rawInventoryBytes)
    -> std::expected<void, ToolchainError>
{
    std::error_code ec;
    const std::filesystem::path k_CanonRoot = std::filesystem::canonical(root, ec);
    if (ec || k_CanonRoot.empty())
    {
        return MakeError(ToolchainErrorReason::BrokenInstallation,
                         "toolchain root is missing or inaccessible: '" + Utf8PathToString(root) + "'",
                         Utf8PathToString(root));
    }

    // Verify metadata files exist, stay confined to root, and are not hardlinked/symlinked.
    const std::filesystem::path k_RootManifestPath = k_CanonRoot / "toolchain.json";
    const auto k_RootManifestRead = ReadBoundedConfined(k_RootManifestPath, k_MaxHostManifestBytes, k_CanonRoot);
    if (k_RootManifestRead.m_Status != BoundedRead::Status::Ok)
    {
        return MakeError(ToolchainErrorReason::InventoryMismatch,
                         "toolchain.json missing, hardlinked, symlinked, or unreadable at root",
                         "toolchain.json");
    }
    const std::filesystem::path k_InvFilePath = k_CanonRoot / StringToUtf8Path(manifest.m_Inventory.m_Path);
    if (!rawInventoryBytes.empty())
    {
        const auto k_InvMetaRead = ReadBoundedConfined(k_InvFilePath, k_MaxHostInventoryBytes, k_CanonRoot);
        if (k_InvMetaRead.m_Status != BoundedRead::Status::Ok)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory metadata file missing, hardlinked, symlinked, or unreadable: '" +
                                 manifest.m_Inventory.m_Path + "'",
                             manifest.m_Inventory.m_Path);
        }
        const std::string k_ActualInvSha = ComputeSha256Hex(rawInventoryBytes);
        if (k_ActualInvSha != manifest.m_Inventory.m_Sha256)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory sha256 mismatch: expected " + manifest.m_Inventory.m_Sha256 + ", got " +
                                 k_ActualInvSha,
                             manifest.m_Inventory.m_Path, {}, k_ActualInvSha);
        }
    }
    else
    {
        const auto k_InvMetaRead = ReadBoundedConfined(k_InvFilePath, k_MaxHostInventoryBytes, k_CanonRoot);
        if (k_InvMetaRead.m_Status != BoundedRead::Status::Ok)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory metadata file missing, hardlinked, symlinked, or unreadable: '" +
                                 manifest.m_Inventory.m_Path + "'",
                             manifest.m_Inventory.m_Path);
        }
        const std::string k_ActualInvSha = ComputeSha256Hex(k_InvMetaRead.m_Text);
        if (k_ActualInvSha != manifest.m_Inventory.m_Sha256)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory sha256 mismatch: expected " + manifest.m_Inventory.m_Sha256 + ", got " +
                                 k_ActualInvSha,
                             manifest.m_Inventory.m_Path, {}, k_ActualInvSha);
        }
    }

    // Separately bound target SDK trees are owned by their own target-sdk.json + files.json.
    std::vector<std::string> excludedDirs;
    excludedDirs.reserve(manifest.m_Targets.size());
    for (const auto& k_Target : manifest.m_Targets)
    {
        const std::string k_Dir = ParentRelativeDir(k_Target.m_Manifest);
        if (!k_Dir.empty())
        {
            excludedDirs.push_back(FoldPathForWindowsCollision(k_Dir));
        }
    }

    std::set<std::string, std::less<>> expectedFolded;
    for (const auto& k_Entry : inventory.m_Files)
    {
        const std::string k_Folded = FoldPathForWindowsCollision(k_Entry.m_Path);
        if (IsUnderExcludedDir(k_Folded, excludedDirs))
        {
            return MakeError(ToolchainErrorReason::InventoryInvalid,
                             "host inventory must not duplicate bound target SDK file: '" + k_Entry.m_Path + "'",
                             manifest.m_Inventory.m_Path, {}, k_Entry.m_Path);
        }
        expectedFolded.insert(k_Folded);

        const std::filesystem::path k_FilePath = k_CanonRoot / StringToUtf8Path(k_Entry.m_Path);
        const std::filesystem::file_status k_SymStatus = std::filesystem::symlink_status(k_FilePath, ec);
        if (ec || !std::filesystem::exists(k_SymStatus))
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "missing host inventory file: '" + k_Entry.m_Path + "'", manifest.m_Inventory.m_Path,
                             k_Entry.m_Role, k_Entry.m_Path);
        }
        if (std::filesystem::is_symlink(k_SymStatus) || !std::filesystem::is_regular_file(k_SymStatus))
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory path is not a regular file (symlink or special entry refused): '" +
                                 k_Entry.m_Path + "'",
                             manifest.m_Inventory.m_Path, k_Entry.m_Role, k_Entry.m_Path);
        }
        const auto k_Read = ReadBoundedConfined(k_FilePath, k_MaxHostFileBytes, k_CanonRoot);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory file failed confined read (link/escape/unreadable): '" + k_Entry.m_Path +
                                 "'",
                             manifest.m_Inventory.m_Path, k_Entry.m_Role, k_Entry.m_Path);
        }
        if (static_cast<uint64_t>(k_Read.m_Text.size()) != k_Entry.m_SizeBytes)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory file size mismatch for '" + k_Entry.m_Path + "': expected " +
                                 std::to_string(k_Entry.m_SizeBytes) + ", got " +
                                 std::to_string(k_Read.m_Text.size()),
                             manifest.m_Inventory.m_Path, k_Entry.m_Role, k_Entry.m_Path);
        }
        const std::string k_ActualSha = ComputeSha256Hex(k_Read.m_Text);
        if (k_ActualSha != k_Entry.m_Sha256)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "host inventory file sha256 mismatch for '" + k_Entry.m_Path + "': expected " +
                                 k_Entry.m_Sha256 + ", got " + k_ActualSha,
                             manifest.m_Inventory.m_Path, k_Entry.m_Role, k_Entry.m_Path);
        }
    }

    const std::string k_FoldedInvPath = FoldPathForWindowsCollision(manifest.m_Inventory.m_Path);
    std::filesystem::recursive_directory_iterator it(k_CanonRoot, ec);
    const std::filesystem::recursive_directory_iterator k_End;
    if (ec)
    {
        return MakeError(ToolchainErrorReason::IoError, "failed to walk toolchain root directory",
                         Utf8PathToString(k_CanonRoot));
    }
    for (; it != k_End; it.increment(ec))
    {
        if (ec)
        {
            return MakeError(ToolchainErrorReason::IoError, "failed while iterating toolchain root directory",
                             Utf8PathToString(k_CanonRoot));
        }
        const std::filesystem::path k_Abs = it->path();
        const std::string k_Rel = Utf8PathToString(k_Abs.lexically_relative(k_CanonRoot));
        const std::string k_FoldedRel = FoldPathForWindowsCollision(k_Rel);
        if (IsUnderExcludedDir(k_FoldedRel, excludedDirs))
        {
            if (it->is_directory(ec))
            {
                it.disable_recursion_pending();
            }
            continue;
        }
        const std::filesystem::file_status k_SymStatus = std::filesystem::symlink_status(k_Abs, ec);
        if (ec)
        {
            return MakeError(ToolchainErrorReason::IoError, "failed to stat entry under toolchain root: '" + k_Rel + "'",
                             k_Rel);
        }
        if (std::filesystem::is_symlink(k_SymStatus))
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "symlink forbidden in managed toolchain root: '" + k_Rel + "'",
                             manifest.m_Inventory.m_Path, {}, k_Rel);
        }
        if (std::filesystem::is_directory(k_SymStatus))
        {
            continue;
        }
        if (!std::filesystem::is_regular_file(k_SymStatus))
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "special file forbidden in managed toolchain root: '" + k_Rel + "'",
                             manifest.m_Inventory.m_Path, {}, k_Rel);
        }
        if (k_FoldedRel == "toolchain.json" || k_FoldedRel == k_FoldedInvPath)
        {
            continue;
        }
        if (!expectedFolded.contains(k_FoldedRel))
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "unexpected extra file in managed toolchain root: '" + k_Rel + "'",
                             manifest.m_Inventory.m_Path, {}, k_Rel);
        }
    }

    // Verify digests of separately bound target SDK manifest files.
    for (const auto& k_Target : manifest.m_Targets)
    {
        const std::filesystem::path k_TargetManifestPath = k_CanonRoot / StringToUtf8Path(k_Target.m_Manifest);
        const auto k_Read = ReadBoundedConfined(k_TargetManifestPath, k_MaxHostManifestBytes, k_CanonRoot);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "missing or invalid bound target manifest for '" + k_Target.m_Profile + "': '" +
                                 k_Target.m_Manifest + "'",
                             k_Target.m_Manifest, {}, k_Target.m_Profile);
        }
        const std::string k_ActualSha = ComputeSha256Hex(k_Read.m_Text);
        if (k_ActualSha != k_Target.m_Sha256)
        {
            return MakeError(ToolchainErrorReason::InventoryMismatch,
                             "bound target manifest sha256 mismatch for '" + k_Target.m_Profile + "': expected " +
                                 k_Target.m_Sha256 + ", got " + k_ActualSha,
                             k_Target.m_Manifest, {}, k_Target.m_Profile);
        }
    }
    return {};
}

auto LoadAndVerifyHostInventory(const std::filesystem::path& root, const HostManifest& manifest)
    -> std::expected<HostInventory, ToolchainError>
{
    std::error_code ec;
    const std::filesystem::path k_CanonRoot = std::filesystem::canonical(root, ec);
    if (ec || k_CanonRoot.empty())
    {
        return MakeError(ToolchainErrorReason::BrokenInstallation,
                         "toolchain root is missing or inaccessible: '" + Utf8PathToString(root) + "'",
                         Utf8PathToString(root));
    }
    const std::filesystem::path k_InvPath = k_CanonRoot / StringToUtf8Path(manifest.m_Inventory.m_Path);
    const auto k_Read = ReadBoundedConfined(k_InvPath, k_MaxHostInventoryBytes, k_CanonRoot);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return MakeError(ToolchainErrorReason::InventoryMismatch,
                         "failed to read host inventory file: '" + manifest.m_Inventory.m_Path + "'",
                         manifest.m_Inventory.m_Path);
    }
    auto parsed = ParseHostInventory(k_Read.m_Text, manifest.m_Inventory.m_Path);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    if (const auto k_Verified = VerifyHostInventory(k_CanonRoot, manifest, *parsed, k_Read.m_Text); !k_Verified)
    {
        return std::unexpected(k_Verified.error());
    }
    return parsed;
}

} // namespace Agni::Toolchain
