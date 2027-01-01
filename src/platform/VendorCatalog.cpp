#include "platform/VendorCatalog.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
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

auto ReadLe16At(std::string_view bytes, std::size_t off) -> std::uint16_t
{
    const auto k_B0 = static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[off]));
    const auto k_B1 = static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[off + 1]));
    return static_cast<std::uint16_t>(k_B0 | static_cast<std::uint16_t>(k_B1 << 8U));
}

auto ReadLe32At(std::string_view bytes, std::size_t off) -> std::uint32_t
{
    const auto k_B0 = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off]));
    const auto k_B1 = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 1]));
    const auto k_B2 = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 2]));
    const auto k_B3 = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 3]));
    return k_B0 | (k_B1 << 8U) | (k_B2 << 16U) | (k_B3 << 24U);
}

auto AsciiLower(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_C : text)
    {
        const auto k_U = static_cast<unsigned char>(k_C);
        out.push_back((k_U >= 'A' && k_U <= 'Z') ? static_cast<char>(k_U + ('a' - 'A')) : static_cast<char>(k_U));
    }
    return out;
}

auto AsciiIEquals(std::string_view a, std::string_view b) -> bool
{
    return AsciiLower(a) == AsciiLower(b);
}

struct ParsedTargetMeta
{
    std::string m_Profile;
    std::string m_Triple;
    std::string m_Abi;
    bool m_Found = false;
};

// Reads TARGET metadata supporting both positional tokens
// ("<profile> [<triple> [<abi>]]") and optional key=value tokens
// (profile=..., triple=..., abi=..., crt=...).
auto ReadTargetMeta(const Fs::path& path) -> ParsedTargetMeta
{
    ParsedTargetMeta meta;
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return meta;
    }
    meta.m_Found = true;
    std::string line;
    std::size_t positional = 0;
    while (std::getline(in, line))
    {
        std::istringstream iss(line);
        std::string token;
        while (iss >> token)
        {
            const std::size_t k_Eq = token.find('=');
            if (k_Eq != std::string::npos)
            {
                const std::string k_Key = AsciiLower(std::string_view(token).substr(0, k_Eq));
                const std::string k_Val = token.substr(k_Eq + 1);
                if (k_Key == "profile")
                {
                    meta.m_Profile = k_Val;
                }
                else if (k_Key == "triple")
                {
                    meta.m_Triple = k_Val;
                }
                else if (k_Key == "abi" || k_Key == "crt")
                {
                    meta.m_Abi = k_Val;
                }
                continue;
            }
            if (positional == 0)
            {
                meta.m_Profile = token;
            }
            else if (positional == 1)
            {
                meta.m_Triple = token;
            }
            else if (positional == 2)
            {
                meta.m_Abi = token;
            }
            ++positional;
        }
    }
    return meta;
}

auto HasNonEmptyNotice(const Fs::path& noticePath) -> bool
{
    std::error_code ec;
    if (!Fs::is_regular_file(noticePath, ec) || ec)
    {
        return false;
    }
    std::ifstream in(noticePath, std::ios::binary);
    if (!in)
    {
        return false;
    }
    char ch = 0;
    while (in.get(ch))
    {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
        {
            return true;
        }
    }
    return false;
}

// Scans a COFF object (regular or BigObj) payload's `.drectve` section(s) for MSVC
// `/DEFAULTLIB:` / `-DEFAULTLIB:` directives (which betray an MSVC-compiled archive
// copied into a GNU/UCRT directory).
auto FindMsvcDefaultLibDirective(std::string_view payload) -> std::string
{
    if (payload.size() < 20U)
    {
        return {};
    }
    const std::uint16_t k_Machine = ReadLe16At(payload, 0);
    std::uint32_t numSec = ReadLe16At(payload, 2);
    std::size_t secTable = 20U + static_cast<std::size_t>(ReadLe16At(payload, 16));
    if (k_Machine == 0U && numSec == 0xFFFFU)
    {
        const std::uint16_t k_Version = ReadLe16At(payload, 4);
        if (k_Version != 2U || payload.size() < 56U)
        {
            return {};
        }
        numSec = ReadLe32At(payload, 44U);
        secTable = 56U;
    }
    const std::uint64_t k_SecBytes = static_cast<std::uint64_t>(numSec) * 40U;
    if (secTable > payload.size() || k_SecBytes > payload.size() - secTable)
    {
        return {};
    }
    for (std::uint32_t s = 0; s < numSec; ++s)
    {
        const std::size_t k_Sh = secTable + static_cast<std::size_t>(s) * 40U;
        const std::string_view k_Name(payload.data() + k_Sh, 8);
        if (!k_Name.starts_with(".drectve"))
        {
            continue;
        }
        const std::uint32_t k_RawSize = ReadLe32At(payload, k_Sh + 16U);
        const std::uint32_t k_RawPtr = ReadLe32At(payload, k_Sh + 20U);
        if (k_RawPtr > payload.size() || k_RawSize > payload.size() - k_RawPtr)
        {
            continue;
        }
        const std::string k_Lower = AsciiLower(payload.substr(k_RawPtr, k_RawSize));
        for (const std::string_view k_Needle : {"/defaultlib:", "-defaultlib:"})
        {
            const std::size_t k_Pos = k_Lower.find(k_Needle);
            if (k_Pos != std::string::npos)
            {
                const std::size_t k_End = k_Lower.find_first_of(std::string_view(" \t\r\n\0", 5), k_Pos);
                const std::size_t k_Len = k_End == std::string::npos ? (k_Lower.size() - k_Pos) : (k_End - k_Pos);
                return std::string(payload.substr(k_RawPtr + k_Pos, k_Len));
            }
        }
    }
    return {};
}

// Validates an archive in strict SDK mode against targetProfile / expectedAbi so host archives
// copied into another ABI directory (e.g. MSVC archive in windows-x64-gnu or x64 in linux-arm64)
// are rejected even if TARGET metadata was spoofed.
auto ValidateVendorArchiveAbi(const Fs::path& archivePath, std::string_view libName, std::string_view targetProfile,
                              std::string_view expectedAbi, std::string_view providerPrefix) -> std::string
{
    std::error_code ec;
    const auto k_FileSize = Fs::file_size(archivePath, ec);
    if (ec)
    {
        return std::string(providerPrefix) + "cannot stat vendored archive '" + archivePath.string() + "' of '" +
               std::string(libName) + "': " + ec.message();
    }
    constexpr std::uintmax_t k_MaxArchiveBytes = std::uintmax_t{512} << 20U;
    if (k_FileSize > k_MaxArchiveBytes)
    {
        return std::string(providerPrefix) + "vendored archive '" + archivePath.string() + "' exceeds 512 MiB limit";
    }
    std::ifstream in(archivePath, std::ios::binary);
    if (!in)
    {
        return std::string(providerPrefix) + "cannot read vendored archive '" + archivePath.string() + "' of '" +
               std::string(libName) + "'";
    }
    std::string bytes(static_cast<std::size_t>(k_FileSize), '\0');
    if (!bytes.empty())
    {
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (static_cast<std::size_t>(in.gcount()) != bytes.size())
        {
            return std::string(providerPrefix) + "short read on vendored archive '" + archivePath.string() + "'";
        }
    }
    if (bytes.starts_with("!<thin>\n"))
    {
        return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() + "' of '" +
               std::string(libName) + "' is a thin archive (!<thin>), rejected in strict SDK mode";
    }
    if (!bytes.starts_with("!<arch>\n"))
    {
        return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() + "' of '" +
               std::string(libName) + "' is missing !<arch> magic";
    }

    const bool k_IsLinux = targetProfile.starts_with("linux-");
    const bool k_IsWindows = targetProfile.starts_with("windows-");
    const bool k_IsWindowsGnu =
        k_IsWindows && (targetProfile.find("-gnu") != std::string_view::npos || AsciiIEquals(expectedAbi, "gnu") ||
                        AsciiIEquals(expectedAbi, "ucrt") || AsciiIEquals(expectedAbi, "mingw"));
    const std::uint16_t k_ExpectedElfMachine =
        targetProfile.find("arm64") != std::string_view::npos || targetProfile.find("aarch64") != std::string_view::npos
            ? std::uint16_t{183}
            : (targetProfile.find("x64") != std::string_view::npos ||
                       targetProfile.find("x86_64") != std::string_view::npos
                   ? std::uint16_t{62}
                   : std::uint16_t{0});
    const std::uint16_t k_ExpectedCoffMachine =
        targetProfile.find("arm64") != std::string_view::npos || targetProfile.find("aarch64") != std::string_view::npos
            ? std::uint16_t{0xAA64U}
            : (targetProfile.find("x64") != std::string_view::npos ||
                       targetProfile.find("x86_64") != std::string_view::npos
                   ? std::uint16_t{0x8664U}
                   : std::uint16_t{0});

    std::size_t cursor = 8;
    std::size_t memberCount = 0;
    while (cursor < bytes.size())
    {
        if (bytes.size() - cursor < 60U)
        {
            return std::string(providerPrefix) + "truncated archive header in '" + archivePath.filename().string() +
                   "' of '" + std::string(libName) + "'";
        }
        const std::string_view k_Hdr(bytes.data() + cursor, 60U);
        if (k_Hdr[58] != '`' || k_Hdr[59] != '\n')
        {
            return std::string(providerPrefix) + "corrupt archive header in '" + archivePath.filename().string() +
                   "' of '" + std::string(libName) + "'";
        }
        std::string_view memberName = k_Hdr.substr(0, 16);
        while (!memberName.empty() && memberName.back() == ' ')
        {
            memberName.remove_suffix(1);
        }
        std::string_view szText = k_Hdr.substr(48, 10);
        while (!szText.empty() && szText.back() == ' ')
        {
            szText.remove_suffix(1);
        }
        std::uint64_t memberSize = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(szText.data(), szText.data() + szText.size(), memberSize);
        if (k_Ec != std::errc{} || k_Ptr != szText.data() + szText.size())
        {
            return std::string(providerPrefix) + "invalid member size in '" + archivePath.filename().string() +
                   "' of '" + std::string(libName) + "'";
        }
        const std::size_t k_DataStart = cursor + 60U;
        if (memberSize > bytes.size() - k_DataStart)
        {
            return std::string(providerPrefix) + "truncated member payload in '" + archivePath.filename().string() +
                   "' of '" + std::string(libName) + "'";
        }
        const std::string_view k_Payload(bytes.data() + k_DataStart, static_cast<std::size_t>(memberSize));
        if (memberName != "/" && memberName != "//" && memberName != "/SYM64/" && memberName != "/<ECSYMBOLS>/")
        {
            if (k_Payload.starts_with("!<arch>\n") || k_Payload.starts_with("!<thin>\n"))
            {
                return std::string(providerPrefix) + "nested archive inside '" + archivePath.filename().string() +
                       "' of '" + std::string(libName) + "' rejected";
            }
            const bool k_IsBitcode = k_Payload.size() >= 4U && ((static_cast<unsigned char>(k_Payload[0]) == 'B' &&
                                                                 static_cast<unsigned char>(k_Payload[1]) == 'C' &&
                                                                 static_cast<unsigned char>(k_Payload[2]) == 0xC0U &&
                                                                 static_cast<unsigned char>(k_Payload[3]) == 0xDEU) ||
                                                                (static_cast<unsigned char>(k_Payload[0]) == 0xDEU &&
                                                                 static_cast<unsigned char>(k_Payload[1]) == 0xC0U &&
                                                                 static_cast<unsigned char>(k_Payload[2]) == 0x17U &&
                                                                 static_cast<unsigned char>(k_Payload[3]) == 0x0BU));
            const bool k_IsElf = k_Payload.size() >= 20U && k_Payload[0] == '\x7f' && k_Payload[1] == 'E' &&
                                 k_Payload[2] == 'L' && k_Payload[3] == 'F';
            if (!k_IsBitcode)
            {
                if (k_IsElf)
                {
                    if (k_IsWindows)
                    {
                        return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() +
                               "' of '" + std::string(libName) + "' contains ELF object for Windows target '" +
                               std::string(targetProfile) + "'";
                    }
                    if (k_IsLinux && k_ExpectedElfMachine != 0U)
                    {
                        const std::uint16_t k_Machine = ReadLe16At(k_Payload, 18);
                        if (k_Machine != k_ExpectedElfMachine)
                        {
                            return std::string(providerPrefix) + "vendored archive '" +
                                   archivePath.filename().string() + "' of '" + std::string(libName) +
                                   "' has ELF machine " + std::to_string(k_Machine) + ", expected " +
                                   std::to_string(k_ExpectedElfMachine) + " for target '" + std::string(targetProfile) +
                                   "'";
                        }
                    }
                }
                else if (k_Payload.size() >= 20U)
                {
                    const std::uint16_t k_Machine = ReadLe16At(k_Payload, 0);
                    const std::uint16_t k_NumSec = ReadLe16At(k_Payload, 2);
                    const std::uint16_t k_ExtVer =
                        (k_Machine == 0U && k_NumSec == 0xFFFFU) ? ReadLe16At(k_Payload, 4) : std::uint16_t{0};
                    const bool k_ShortImport = (k_Machine == 0U && k_NumSec == 0xFFFFU && k_ExtVer == 0U);
                    const bool k_BigObj =
                        (k_Machine == 0U && k_NumSec == 0xFFFFU && k_ExtVer == 2U && k_Payload.size() >= 56U);
                    const bool k_RegularCoff = k_Machine == 0x8664U || k_Machine == 0xAA64U || k_Machine == 0x014CU;
                    if (!k_RegularCoff && !k_ShortImport && !k_BigObj)
                    {
                        return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() +
                               "' of '" + std::string(libName) + "' contains unrecognized/corrupt member '" +
                               std::string(memberName) + "'";
                    }
                    if (k_IsLinux)
                    {
                        return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() +
                               "' of '" + std::string(libName) + "' contains COFF object for Linux target '" +
                               std::string(targetProfile) + "'";
                    }
                    if (k_IsWindows && k_ExpectedCoffMachine != 0U)
                    {
                        const std::uint16_t k_ObjMachine =
                            (k_ShortImport || k_BigObj) ? ReadLe16At(k_Payload, 6) : k_Machine;
                        if (k_ObjMachine != k_ExpectedCoffMachine)
                        {
                            return std::string(providerPrefix) + "vendored archive '" +
                                   archivePath.filename().string() + "' of '" + std::string(libName) +
                                   "' has COFF machine " + std::to_string(k_ObjMachine) + ", expected " +
                                   std::to_string(k_ExpectedCoffMachine) + " for target '" +
                                   std::string(targetProfile) + "'";
                        }
                    }
                    if (k_IsWindowsGnu && !k_ShortImport)
                    {
                        const std::string k_Drectve = FindMsvcDefaultLibDirective(k_Payload);
                        if (!k_Drectve.empty())
                        {
                            return std::string(providerPrefix) + "vendored archive '" +
                                   archivePath.filename().string() + "' of '" + std::string(libName) +
                                   "' contains MSVC directive '" + k_Drectve +
                                   "' and cannot be used for GNU/UCRT target '" + std::string(targetProfile) + "'";
                        }
                    }
                }
                else
                {
                    return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() +
                           "' of '" + std::string(libName) + "' contains unrecognized/truncated member '" +
                           std::string(memberName) + "'";
                }
            }
            ++memberCount;
        }
        const std::size_t k_Padded = static_cast<std::size_t>(memberSize) + (static_cast<std::size_t>(memberSize) & 1U);
        if (k_Padded > bytes.size() - k_DataStart)
        {
            return std::string(providerPrefix) + "truncated archive padding in '" + archivePath.filename().string() +
                   "' of '" + std::string(libName) + "'";
        }
        cursor = k_DataStart + k_Padded;
    }
    if (memberCount == 0U)
    {
        return std::string(providerPrefix) + "vendored archive '" + archivePath.filename().string() + "' of '" +
               std::string(libName) + "' contains no object members";
    }
    return {};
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

auto ResolveVendorLinkInputs(const std::vector<std::string>& needed, const Fs::path& vendorRoot,
                             std::string_view targetProfile, bool strictMode, std::string_view expectedTriple,
                             std::string_view expectedAbi, std::string_view providerIdentity) -> VendorLink
{
    VendorLink result;
    if (needed.empty())
    {
        return result;
    }
    const std::string k_Prefix =
        strictMode ? ("[provider: " + std::string(providerIdentity.empty() ? "sdk" : providerIdentity) + "] ")
                   : std::string();
    if (strictMode && targetProfile.empty())
    {
        return {{}, {}, k_Prefix + "strict SDK vendor lookup requires a non-empty target profile"};
    }
    Fs::path effectiveRoot = vendorRoot;
    bool requireTargetMetadata = strictMode;
    if (!targetProfile.empty())
    {
        if (!ValidTargetProfileSegment(targetProfile))
        {
            return {{}, {}, k_Prefix + "invalid vendored target profile '" + std::string(targetProfile) + "'"};
        }
        if (targetProfile != HostProfileName())
        {
            // Foreign target: ALWAYS require matching TARGET metadata (even when
            // `<vendorRoot>/<targetProfile>` exists) so untagged/host archives can
            // never be reused by basename.
            requireTargetMetadata = true;
        }
        std::error_code ec;
        if (strictMode && !Fs::is_directory(vendorRoot, ec))
        {
            return {{},
                    {},
                    k_Prefix + "SDK vendor root '" + vendorRoot.string() + "' is missing or unreadable for target '" +
                        std::string(targetProfile) + "' (no host vendor fallback)"};
        }
        ec.clear();
        const Fs::path k_TargetSubdir = vendorRoot / targetProfile;
        if (Fs::is_directory(k_TargetSubdir, ec))
        {
            effectiveRoot = k_TargetSubdir;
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
            result.m_Error = k_Prefix + "invalid vendored library name '" + name + "'";
            return false;
        }
        if (depth > 64)
        {
            result.m_Error = k_Prefix + "vendored library dependencies nest deeper than 64 at '" + name + "'";
            return false;
        }
        if (markOf(name) == Mark::Done)
        {
            return true;
        }
        if (markOf(name) == Mark::Active)
        {
            result.m_Error = k_Prefix + "vendored library dependency cycle through '" + name + "'";
            return false;
        }
        markOf(name) = Mark::Active;
        std::vector<std::string> deps;
        if (!ReadLines(effectiveRoot / name / "DEPS", deps))
        {
            result.m_Error =
                k_Prefix + "vendored library '" + name + "' is not installed under " + effectiveRoot.string() +
                (targetProfile.empty() ? " (no DEPS)" : " for target '" + std::string(targetProfile) + "' (no DEPS)");
            return false;
        }
        if (!targetProfile.empty())
        {
            const ParsedTargetMeta k_Meta = ReadTargetMeta(effectiveRoot / name / "TARGET");
            if (!k_Meta.m_Profile.empty() && k_Meta.m_Profile != targetProfile)
            {
                result.m_Error = k_Prefix + "vendored library '" + name + "' under " + effectiveRoot.string() +
                                 " is staged for target '" + k_Meta.m_Profile + "', not '" +
                                 std::string(targetProfile) + "'";
                return false;
            }
            if (requireTargetMetadata && k_Meta.m_Profile.empty())
            {
                result.m_Error = k_Prefix + "vendored library '" + name + "' under " + effectiveRoot.string() +
                                 " has no TARGET metadata matching '" + std::string(targetProfile) +
                                 "' (refusing to reuse untagged archive by basename)";
                return false;
            }
            if (strictMode && !expectedTriple.empty())
            {
                if (k_Meta.m_Triple.empty())
                {
                    result.m_Error = k_Prefix + "vendored library '" + name + "' TARGET metadata missing triple '" +
                                     std::string(expectedTriple) + "'";
                    return false;
                }
                if (k_Meta.m_Triple != expectedTriple)
                {
                    result.m_Error = k_Prefix + "vendored library '" + name + "' TARGET triple '" + k_Meta.m_Triple +
                                     "' does not match expected '" + std::string(expectedTriple) + "'";
                    return false;
                }
            }
            if (strictMode && !expectedAbi.empty())
            {
                if (k_Meta.m_Abi.empty())
                {
                    result.m_Error = k_Prefix + "vendored library '" + name +
                                     "' TARGET metadata missing ABI/CRT tag '" + std::string(expectedAbi) + "'";
                    return false;
                }
                if (!AsciiIEquals(k_Meta.m_Abi, expectedAbi))
                {
                    result.m_Error = k_Prefix + "vendored library '" + name + "' TARGET ABI/CRT '" + k_Meta.m_Abi +
                                     "' does not match expected '" + std::string(expectedAbi) + "'";
                    return false;
                }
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
        if (strictMode && !HasNonEmptyNotice(effectiveRoot / lib / "NOTICE.txt"))
        {
            std::string err = k_Prefix;
            err += "vendored library '";
            err += lib;
            err += "' is missing non-empty NOTICE.txt";
            return {{}, {}, std::move(err)};
        }
        std::vector<std::string> names;
        if (!ReadLines(effectiveRoot / lib / "ARCHIVES", names) || names.empty())
        {
            std::string err = k_Prefix;
            err += "vendored library '";
            err += lib;
            err += "' lists no ARCHIVES";
            return {{}, {}, std::move(err)};
        }
        for (const auto& name : names)
        {
            const Fs::path k_File = effectiveRoot / lib / name;
            std::error_code error;
            if (name.find_first_of("/\\:") != std::string::npos || name == ".." || !Fs::is_regular_file(k_File, error))
            {
                std::string err = k_Prefix;
                err += "vendored archive '";
                err += name;
                err += "' of '";
                err += lib;
                err += "' is missing";
                return {{}, {}, std::move(err)};
            }
            if (strictMode)
            {
                const std::string k_AbiErr =
                    ValidateVendorArchiveAbi(k_File, lib, targetProfile, expectedAbi, k_Prefix);
                if (!k_AbiErr.empty())
                {
                    return {{}, {}, k_AbiErr};
                }
            }
            result.m_Archives.push_back(k_File);
        }
    }
    return result;
}

auto VendorLinkInputs(const std::vector<std::string>& needed, const Fs::path& vendorRoot) -> VendorLink
{
    return VendorLinkInputs(needed, vendorRoot, {});
}

auto VendorLinkInputs(const std::vector<std::string>& needed, const Fs::path& vendorRoot,
                      std::string_view targetProfile) -> VendorLink
{
    return ResolveVendorLinkInputs(needed, vendorRoot, targetProfile, false, {}, {}, {});
}

auto VendorLinkInputsStrict(const std::vector<std::string>& needed, const Fs::path& sdkVendorRoot,
                            std::string_view targetProfile, std::string_view expectedTriple,
                            std::string_view expectedAbi, std::string_view providerIdentity) -> VendorLink
{
    return ResolveVendorLinkInputs(needed, sdkVendorRoot, targetProfile, true, expectedTriple, expectedAbi,
                                   providerIdentity);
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
