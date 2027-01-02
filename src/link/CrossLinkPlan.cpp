#include "link/CrossLinkPlan.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "link/CoffBytes.hpp"
#include "link/ElfInspection.hpp"
#include "link/FlagMatch.hpp"
#include "link/ParseDecimal.hpp"
#include "link/ResponseFile.hpp"
#include "platform/Files.hpp"

#include <fstream>
#include <ios>
#include <optional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <unistd.h>
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
constexpr const char* k_StrippedEnvVars[] = {
    "CPATH",
    "CPLUS_INCLUDE_PATH",
    "C_INCLUDE_PATH",
    "OBJC_INCLUDE_PATH",
    "LIBRARY_PATH",
    "LD_LIBRARY_PATH",
    "INCLUDE",
    "LIB",
    "LIBPATH",
    "LINK",
    "_LINK_",
    "COMPILER_PATH",
    "GCC_EXEC_PREFIX",
    "PKG_CONFIG_PATH",
    "PKG_CONFIG_LIBDIR",
    "PKG_CONFIG_SYSROOT_DIR",
    "PKG_CONFIG_ALLOW_SYSTEM_CFLAGS",
    "PKG_CONFIG_ALLOW_SYSTEM_LIBS",
    "PKG_CONFIG_DIR",
    "PKG_CONFIG_TOP_BUILD_DIR",
    "PKG_CONFIG_DISABLE_UNINSTALLED",
};

auto AsciiLowerCopy(std::string_view text) -> std::string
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

auto ShouldStripEnvVar(std::string_view name) -> bool
{
    if (LinkInternal::AsciiIStartsWith(name, "PKG_CONFIG_"))
    {
        return true;
    }
    for (const char* stripped : k_StrippedEnvVars)
    {
        if (name.size() == std::string_view(stripped).size() && LinkInternal::AsciiIStartsWith(name, stripped))
        {
            return true;
        }
    }
    return false;
}

auto IsWindowsCoffLinkerFlag(std::string_view arg) -> bool
{
    static constexpr std::string_view k_CoffPrefixes[] = {
        "/DEBUG",          "-DEBUG",          "/PDB:",          "-PDB:",          "/PDBALTPATH:", "-PDBALTPATH:",
        "/PDBSOURCEPATH:", "-PDBSOURCEPATH:", "/NATVIS:",       "-NATVIS:",       "/DEF:",        "-DEF:",
        "/IMPLIB:",        "-IMPLIB:",        "/LIBPATH:",      "-LIBPATH:",      "/OPT:",        "-OPT:",
        "/OUT:",           "-OUT:",           "/MAP:",          "-MAP:",          "/WINSYSROOT:", "-WINSYSROOT:",
        "/LLDIGNOREENV",   "-LLDIGNOREENV",   "/LLDLTOCACHE:",  "-LLDLTOCACHE:",  "/THREADS:",    "-THREADS:",
        "/IGNORE:",        "-IGNORE:",        "/WHOLEARCHIVE:", "-WHOLEARCHIVE:", "/DEFAULTLIB:", "-DEFAULTLIB:",
        "/NODEFAULTLIB:",  "-NODEFAULTLIB:",  "/EXPORT:",       "-EXPORT:",       "/INCLUDE:",    "-INCLUDE:",
        "/SUBSYSTEM:",     "-SUBSYSTEM:",     "/ENTRY:",        "-ENTRY:",        "/MACHINE:",    "-MACHINE:",
    };
    for (const auto k_Prefix : k_CoffPrefixes)
    {
        if (LinkInternal::AsciiIStartsWith(arg, k_Prefix))
        {
            return true;
        }
    }
    static constexpr std::string_view k_WinLibs[] = {
        "kernel32.lib", "libcpmt.lib", "libcmt.lib", "libucrt.lib", "synchronization.lib", "advapi32.lib", "bcrypt.lib",
        "crypt32.lib",  "ws2_32.lib",  "msvcrt.lib", "ucrt.lib",    "vcruntime.lib",
    };
    for (const auto k_Lib : k_WinLibs)
    {
        if (arg.size() == k_Lib.size() && LinkInternal::AsciiIStartsWith(arg, k_Lib))
        {
            return true;
        }
    }
    if (arg.size() > 4 && LinkInternal::AsciiIStartsWith(arg.substr(arg.size() - 4), ".lib"))
    {
        return true;
    }
    return false;
}

auto IsElfOnlyLinkerFlagForCoffGnu(std::string_view arg) -> bool
{
    static constexpr std::string_view k_ElfPrefixes[] = {
        "--dynamic-linker", "-Wl,--dynamic-linker", "--build-id",       "-Wl,--build-id",       "-fPIC", "-fpic",
        "-soname",          "-Wl,-soname",          "--version-script", "-Wl,--version-script", "-pie",  "-Wl,-pie",
    };
    for (const auto k_Prefix : k_ElfPrefixes)
    {
        if (arg.starts_with(k_Prefix))
        {
            return true;
        }
    }
    return false;
}

auto IsPathUnderRoot(const Fs::path& candidate, const Fs::path& root) -> bool
{
    if (candidate.empty() || root.empty())
    {
        return false;
    }
    const std::string k_Cand = candidate.lexically_normal().generic_string();
    std::string rootNorm = root.lexically_normal().generic_string();
    while (rootNorm.size() > 1 && rootNorm.back() == '/')
    {
        rootNorm.pop_back();
    }
    if (k_Cand == rootNorm)
    {
        return true;
    }
    if (!rootNorm.empty() && rootNorm.back() != '/')
    {
        rootNorm.push_back('/');
    }
    return k_Cand.starts_with(rootNorm);
}

auto ReadLe16At(std::string_view bytes, std::size_t offset) -> std::uint16_t
{
    return static_cast<std::uint16_t>(
        static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8U));
}

auto ValidateRpathValue(std::string_view value, bool allowSdkRoots, const CrossLinkSdk& sdk)
    -> std::expected<void, std::string>
{
    std::string_view remaining = value;
    while (!remaining.empty())
    {
        const std::size_t k_Colon = remaining.find(':');
        const std::string_view k_Part = k_Colon == std::string_view::npos ? remaining : remaining.substr(0, k_Colon);
        const bool k_IsOrigin = k_Part == "$ORIGIN" || k_Part.starts_with("$ORIGIN/");
        if (!k_Part.empty() && !k_IsOrigin)
        {
            bool allowed = false;
            if (allowSdkRoots)
            {
                const Fs::path k_PartPath(k_Part);
                allowed = IsPathUnderRoot(k_PartPath, sdk.m_Sysroot);
                for (const auto& libRoot : sdk.m_LibraryRoots)
                {
                    if (allowed)
                    {
                        break;
                    }
                    allowed = IsPathUnderRoot(k_PartPath, libRoot);
                }
            }
            if (!allowed)
            {
                return std::unexpected("forbidden host/builder RPATH in cross link: '" + std::string(k_Part) + "'");
            }
        }
        if (k_Colon == std::string_view::npos)
        {
            break;
        }
        remaining.remove_prefix(k_Colon + 1);
    }
    return {};
}

auto ValidateNoForbiddenRpaths(const std::vector<std::string>& extraArgs, const CrossLinkSdk& sdk)
    -> std::expected<void, std::string>
{
    for (std::size_t i = 0; i < extraArgs.size(); ++i)
    {
        const std::string_view k_Arg = extraArgs[i];
        std::string_view check = k_Arg;
        if (check.starts_with("-Wl,"))
        {
            check.remove_prefix(4);
            // Split comma-separated -Wl, tokens.
            std::string_view rem = check;
            while (!rem.empty())
            {
                const std::size_t k_Comma = rem.find(',');
                const std::string_view k_Tok = k_Comma == std::string_view::npos ? rem : rem.substr(0, k_Comma);
                if (k_Tok == "-rpath" || k_Tok == "--rpath" || k_Tok == "-R")
                {
                    if (k_Comma == std::string_view::npos)
                    {
                        return std::unexpected("forbidden RPATH flag with missing value: '" + std::string(k_Arg) + "'");
                    }
                    const std::string_view k_Rest = rem.substr(k_Comma + 1);
                    const std::size_t k_NextComma = k_Rest.find(',');
                    const std::string_view k_Val =
                        k_NextComma == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_NextComma);
                    if (auto ok = ValidateRpathValue(k_Val, false, sdk); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                    if (k_NextComma == std::string_view::npos)
                    {
                        break;
                    }
                    rem = k_Rest.substr(k_NextComma + 1);
                    continue;
                }
                if (k_Tok == "-rpath-link" || k_Tok == "--rpath-link")
                {
                    if (k_Comma == std::string_view::npos)
                    {
                        return std::unexpected("forbidden rpath-link flag with missing value: '" + std::string(k_Arg) +
                                               "'");
                    }
                    const std::string_view k_Rest = rem.substr(k_Comma + 1);
                    const std::size_t k_NextComma = k_Rest.find(',');
                    const std::string_view k_Val =
                        k_NextComma == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_NextComma);
                    if (auto ok = ValidateRpathValue(k_Val, true, sdk); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                    if (k_NextComma == std::string_view::npos)
                    {
                        break;
                    }
                    rem = k_Rest.substr(k_NextComma + 1);
                    continue;
                }
                if (k_Tok.starts_with("-rpath=") || k_Tok.starts_with("--rpath="))
                {
                    const std::string_view k_Val = k_Tok.substr(k_Tok.find('=') + 1);
                    if (auto ok = ValidateRpathValue(k_Val, false, sdk); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
                else if (k_Tok.starts_with("-R") && k_Tok.size() > 2)
                {
                    std::string_view val = k_Tok.substr(2);
                    if (val.starts_with('='))
                    {
                        val.remove_prefix(1);
                    }
                    if (auto ok = ValidateRpathValue(val, false, sdk); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
                else if (k_Tok.starts_with("-rpath-link=") || k_Tok.starts_with("--rpath-link="))
                {
                    const std::string_view k_Val = k_Tok.substr(k_Tok.find('=') + 1);
                    if (auto ok = ValidateRpathValue(k_Val, true, sdk); !ok)
                    {
                        return std::unexpected(ok.error());
                    }
                }
                if (k_Comma == std::string_view::npos)
                {
                    break;
                }
                rem.remove_prefix(k_Comma + 1);
            }
            continue;
        }
        if (k_Arg == "-rpath" || k_Arg == "--rpath" || k_Arg == "-R")
        {
            if (i + 1 >= extraArgs.size())
            {
                return std::unexpected("forbidden RPATH flag with missing value: '" + std::string(k_Arg) + "'");
            }
            if (auto ok = ValidateRpathValue(extraArgs[++i], false, sdk); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        else if (k_Arg.starts_with("-R") && k_Arg.size() > 2)
        {
            std::string_view val = k_Arg.substr(2);
            if (val.starts_with('='))
            {
                val.remove_prefix(1);
            }
            if (auto ok = ValidateRpathValue(val, false, sdk); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        else if (k_Arg.starts_with("-rpath=") || k_Arg.starts_with("--rpath="))
        {
            if (auto ok = ValidateRpathValue(k_Arg.substr(k_Arg.find('=') + 1), false, sdk); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        else if (k_Arg == "-rpath-link" || k_Arg == "--rpath-link")
        {
            if (i + 1 >= extraArgs.size())
            {
                return std::unexpected("forbidden rpath-link flag with missing value: '" + std::string(k_Arg) + "'");
            }
            if (auto ok = ValidateRpathValue(extraArgs[++i], true, sdk); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        else if (k_Arg.starts_with("-rpath-link=") || k_Arg.starts_with("--rpath-link="))
        {
            if (auto ok = ValidateRpathValue(k_Arg.substr(k_Arg.find('=') + 1), true, sdk); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    return {};
}

inline constexpr std::uint16_t k_CoffMachineAmd64 = 0x8664U;
inline constexpr std::uint16_t k_CoffMachineArm64 = 0xAA64U;
inline constexpr std::uint16_t k_CoffMachineI386 = 0x014CU;

auto CoffArchMachineName(std::uint16_t machine) -> std::string_view
{
    switch (machine)
    {
    case k_CoffMachineAmd64:
        return "COFF_AMD64";
    case k_CoffMachineArm64:
        return "COFF_ARM64";
    case k_CoffMachineI386:
        return "COFF_I386";
    default:
        return "COFF_UNKNOWN";
    }
}

auto HasElfMagicBytes(std::string_view bytes) -> bool
{
    return bytes.size() >= 4 && bytes[0] == '\x7f' && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F';
}

auto HasBitcodeMagicBytes(std::string_view bytes) -> bool
{
    if (bytes.size() < 4)
    {
        return false;
    }
    const auto k_B0 = static_cast<unsigned char>(bytes[0]);
    const auto k_B1 = static_cast<unsigned char>(bytes[1]);
    const auto k_B2 = static_cast<unsigned char>(bytes[2]);
    const auto k_B3 = static_cast<unsigned char>(bytes[3]);
    return (k_B0 == 'B' && k_B1 == 'C' && k_B2 == 0xC0 && k_B3 == 0xDE) ||
           (k_B0 == 0xDE && k_B1 == 0xC0 && k_B2 == 0x17 && k_B3 == 0x0B);
}

auto IsLinkerGroupingMarker(std::string_view arg) -> bool
{
    return arg == "--whole-archive" || arg == "--no-whole-archive" || arg == "--start-lib" || arg == "--end-lib";
}

auto ReadCoffHeaderBytes(const Fs::path& path, std::size_t maxBytes) -> std::expected<std::string, std::string>
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return std::unexpected("cannot open input '" + path.string() + "'");
    }
    std::string buf(maxBytes, '\0');
    in.read(buf.data(), static_cast<std::streamsize>(maxBytes));
    buf.resize(static_cast<std::size_t>(in.gcount()));
    return buf;
}

auto ValidateCoffArchiveMachine(std::string_view bytes, std::uint16_t expectedMachine, std::string_view archiveLabel,
                                std::vector<std::pair<std::string, std::string_view>>* outMembers)
    -> std::expected<std::size_t, std::string>
{
    if (bytes.starts_with("!<thin>\n"))
    {
        return std::unexpected("archive '" + std::string(archiveLabel) +
                               "': thin archive (!<thin>) is not self-contained and is rejected");
    }
    if (!bytes.starts_with("!<arch>\n"))
    {
        return std::unexpected("archive '" + std::string(archiveLabel) + "': missing !<arch>\\n magic");
    }
    std::size_t cursor = 8;
    std::size_t count = 0;
    std::string_view longNames;
    while (cursor < bytes.size())
    {
        if (bytes.size() - cursor < 60)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "': truncated member header");
        }
        const std::string_view k_Hdr = bytes.substr(cursor, 60);
        if (k_Hdr[58] != '`' || k_Hdr[59] != '\n')
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "': corrupt member header");
        }
        std::string_view rawName = k_Hdr.substr(0, 16);
        while (!rawName.empty() && rawName.back() == ' ')
        {
            rawName.remove_suffix(1);
        }
        std::string_view szText = k_Hdr.substr(48, 10);
        while (!szText.empty() && szText.back() == ' ')
        {
            szText.remove_suffix(1);
        }
        const auto k_SizeOpt = LinkInternal::ParseBundleU64(szText, bytes.size());
        if (!k_SizeOpt)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "': invalid member size '" +
                                   std::string(szText) + "'");
        }
        const std::size_t k_Size = static_cast<std::size_t>(*k_SizeOpt);
        const std::size_t k_DataStart = cursor + 60;
        if (k_Size > bytes.size() - k_DataStart)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "': truncated member payload");
        }
        const std::string_view k_Payload = bytes.substr(k_DataStart, k_Size);
        if (rawName == "/" || rawName == "/SYM64/" || rawName == "/<ECSYMBOLS>/")
        {
            // Symbol table member.
        }
        else if (rawName == "//")
        {
            longNames = k_Payload;
        }
        else
        {
            std::string memberName;
            if (rawName.size() > 1 && rawName[0] == '/' && rawName[1] != '/')
            {
                const auto k_Off = LinkInternal::ParseBundleU64(rawName.substr(1), longNames.size());
                if (!k_Off)
                {
                    return std::unexpected("archive '" + std::string(archiveLabel) +
                                           "': invalid extended filename offset");
                }
                const std::size_t k_Start = static_cast<std::size_t>(*k_Off);
                std::size_t end = longNames.find('\n', k_Start);
                if (end == std::string_view::npos)
                {
                    end = longNames.size();
                }
                std::string_view name = longNames.substr(k_Start, end - k_Start);
                if (name.ends_with('/'))
                {
                    name.remove_suffix(1);
                }
                memberName = std::string(name);
            }
            else
            {
                if (rawName.ends_with('/'))
                {
                    rawName.remove_suffix(1);
                }
                memberName = std::string(rawName);
            }
            if (k_Payload.starts_with("!<arch>\n") || k_Payload.starts_with("!<thin>\n"))
            {
                return std::unexpected("archive '" + std::string(archiveLabel) + "' contains nested opaque archive '" +
                                       memberName + "'");
            }
            if (HasElfMagicBytes(k_Payload))
            {
                return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + memberName +
                                       "' is an ELF object, expected " +
                                       std::string(CoffArchMachineName(expectedMachine)));
            }
            if (!HasBitcodeMagicBytes(k_Payload))
            {
                if (k_Payload.size() < 20)
                {
                    return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + memberName +
                                           "' is not a recognized COFF object");
                }
                const std::uint16_t k_Machine = ReadLe16At(k_Payload, 0);
                const std::uint16_t k_NumSec = ReadLe16At(k_Payload, 2);
                if (k_Machine == 0 && k_NumSec == 0xFFFFU)
                {
                    const std::uint16_t k_Version = ReadLe16At(k_Payload, 4);
                    if (k_Version == 0U || (k_Version == 2U && k_Payload.size() >= 56U))
                    {
                        // Version 0 = short import library header; Version 2 = COFF BigObj.
                        // Both store the COFF machine field at offset 6.
                        const std::uint16_t k_ObjMachine = ReadLe16At(k_Payload, 6);
                        if (k_ObjMachine != expectedMachine)
                        {
                            return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + memberName +
                                                   "' has machine " + std::string(CoffArchMachineName(k_ObjMachine)) +
                                                   ", expected " + std::string(CoffArchMachineName(expectedMachine)));
                        }
                    }
                    else
                    {
                        return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + memberName +
                                               "' has unrecognized COFF extended header version " +
                                               std::to_string(k_Version));
                    }
                }
                else if (k_Machine != expectedMachine)
                {
                    return std::unexpected("archive '" + std::string(archiveLabel) + "' member '" + memberName +
                                           "' has COFF machine " + std::string(CoffArchMachineName(k_Machine)) + " (" +
                                           std::to_string(k_Machine) + "), expected " +
                                           std::string(CoffArchMachineName(expectedMachine)) + " (" +
                                           std::to_string(expectedMachine) + ")");
                }
            }
            ++count;
            if (outMembers != nullptr)
            {
                outMembers->emplace_back(std::move(memberName), k_Payload);
            }
        }
        const std::size_t k_Padded = k_Size + (k_Size & 1U);
        if (k_Padded > bytes.size() - k_DataStart)
        {
            return std::unexpected("archive '" + std::string(archiveLabel) + "': truncated member padding");
        }
        cursor = k_DataStart + k_Padded;
    }
    return count;
}

auto ValidateInputCoffObjectsMachine(const std::vector<std::string>& inputs, std::uint16_t expectedMachine)
    -> std::expected<void, std::string>
{
    for (const auto& input : inputs)
    {
        if (IsLinkerGroupingMarker(input) || input.starts_with('-'))
        {
            continue;
        }
        const Fs::path k_Path(input);
        auto hdrRes = ReadCoffHeaderBytes(k_Path, 64);
        if (!hdrRes)
        {
            return std::unexpected(hdrRes.error());
        }
        const std::string_view k_Hdr = *hdrRes;
        if (k_Hdr.starts_with("!<arch>\n") || k_Hdr.starts_with("!<thin>\n"))
        {
            auto full = TryReadWholeFile(k_Path);
            if (!full)
            {
                return std::unexpected("cannot read archive '" + input + "': " + full.error());
            }
            if (auto ok = ValidateCoffArchiveMachine(*full, expectedMachine, input, nullptr); !ok)
            {
                return std::unexpected(ok.error());
            }
            continue;
        }
        if (HasBitcodeMagicBytes(k_Hdr))
        {
            continue;
        }
        if (HasElfMagicBytes(k_Hdr))
        {
            return std::unexpected("object '" + input + "' is an ELF object, expected " +
                                   std::string(CoffArchMachineName(expectedMachine)));
        }
        if (k_Hdr.size() < 20)
        {
            return std::unexpected("input '" + input + "' is not a recognized COFF object or archive");
        }
        std::uint16_t machine = ReadLe16At(k_Hdr, 0);
        const std::uint16_t k_NumSec = ReadLe16At(k_Hdr, 2);
        if (machine == 0 && k_NumSec == 0xFFFFU)
        {
            const std::uint16_t k_Version = ReadLe16At(k_Hdr, 4);
            if (k_Version == 2U && k_Hdr.size() >= 56U)
            {
                // Standalone COFF BigObj: machine field is at offset 6.
                machine = ReadLe16At(k_Hdr, 6);
            }
            else if (k_Version == 0U)
            {
                return std::unexpected("input '" + input + "' is a standalone short import header, not a COFF object");
            }
            else
            {
                return std::unexpected("input '" + input + "' has unrecognized COFF extended header version " +
                                       std::to_string(k_Version));
            }
        }
        if (machine != expectedMachine)
        {
            return std::unexpected("object '" + input + "' has COFF machine " +
                                   std::string(CoffArchMachineName(machine)) + " (" + std::to_string(machine) +
                                   "), expected " + std::string(CoffArchMachineName(expectedMachine)) + " (" +
                                   std::to_string(expectedMachine) + ")");
        }
    }
    return {};
}

auto FlattenCoffArchiveInputs(const std::vector<std::string>& inputs, const Fs::path& extractDir,
                              std::uint16_t expectedMachine) -> std::expected<std::vector<std::string>, std::string>
{
    std::vector<std::string> flattened;
    std::size_t extractedCount = 0;
    bool dirCreated = false;
    for (const auto& input : inputs)
    {
        if (IsLinkerGroupingMarker(input))
        {
            continue;
        }
        const Fs::path k_Path(input);
        auto hdrRes = ReadCoffHeaderBytes(k_Path, 64);
        if (!hdrRes)
        {
            return std::unexpected(hdrRes.error());
        }
        if (!hdrRes->starts_with("!<arch>\n") && !hdrRes->starts_with("!<thin>\n"))
        {
            if (auto ok = ValidateInputCoffObjectsMachine({input}, expectedMachine); !ok)
            {
                return std::unexpected(ok.error());
            }
            flattened.push_back(input);
            continue;
        }
        auto full = TryReadWholeFile(k_Path);
        if (!full)
        {
            return std::unexpected("cannot read archive '" + input + "': " + full.error());
        }
        std::vector<std::pair<std::string, std::string_view>> members;
        if (auto ok = ValidateCoffArchiveMachine(*full, expectedMachine, input, &members); !ok)
        {
            return std::unexpected(ok.error());
        }
        if (extractDir.empty())
        {
            return std::unexpected("cannot flatten archive '" + input + "': no staging extraction directory");
        }
        if (!dirCreated)
        {
            std::error_code ec;
            Fs::create_directories(extractDir, ec);
            if (ec)
            {
                return std::unexpected("cannot create archive flatten directory '" + extractDir.string() +
                                       "': " + ec.message());
            }
            dirCreated = true;
        }
        for (const auto& [k_Name, k_Payload] : members)
        {
            std::string leaf = std::to_string(extractedCount++) + "-";
            for (const char k_C : k_Name)
            {
                const bool k_Safe = (k_C >= 'A' && k_C <= 'Z') || (k_C >= 'a' && k_C <= 'z') ||
                                    (k_C >= '0' && k_C <= '9') || k_C == '.' || k_C == '_' || k_C == '-';
                leaf.push_back(k_Safe ? k_C : '_');
            }
            if (!leaf.ends_with(".o") && !leaf.ends_with(".obj") && !leaf.ends_with(".bc"))
            {
                leaf += HasBitcodeMagicBytes(k_Payload) ? ".bc" : ".o";
            }
            const Fs::path k_Dest = extractDir / leaf;
            if (auto wr = TryWriteWholeFile(k_Dest, k_Payload); !wr)
            {
                std::string err = "cannot write flattened member '";
                err += k_Name;
                err += "' from '";
                err += input;
                err += "': ";
                err += wr.error();
                return std::unexpected(std::move(err));
            }
            flattened.push_back(k_Dest.string());
        }
    }
    return flattened;
}

auto HasLibArg(const std::vector<std::string>& args, std::string_view libName) -> bool
{
    const std::string k_DashL = "-l" + std::string(libName);
    return std::any_of(args.begin(), args.end(),
                       [&](const std::string& arg)
                       {
                           return arg == k_DashL;
                       });
}

auto IsGnuLldBinaryPath(const Fs::path& linkerPath) -> bool
{
    if (linkerPath.empty())
    {
        return false;
    }
    const std::string k_Leaf = AsciiLowerCopy(linkerPath.filename().string());
    if (k_Leaf.find("lld-link") != std::string::npos || k_Leaf.find("ld64.lld") != std::string::npos ||
        k_Leaf.find("wasm-ld") != std::string::npos || k_Leaf == "link.exe")
    {
        return false;
    }
    return k_Leaf.find("ld.lld") != std::string::npos || k_Leaf == "lld" || k_Leaf == "lld.exe" ||
           k_Leaf.starts_with("lld-");
}

auto HasLinkerFlagPrefix(const std::vector<std::string>& args, std::string_view prefix) -> bool
{
    return std::any_of(args.begin(), args.end(),
                       [prefix](const std::string& arg)
                       {
                           return arg.starts_with(prefix);
                       });
}

auto FormatPathForGnuDriver(const Fs::path& path) -> std::string
{
    return path.generic_string();
}

auto SafePathSegment(std::string_view segment) -> std::string
{
    std::string clean;
    clean.reserve(segment.size());
    for (const char k_C : segment)
    {
        if (k_C == '/' || k_C == '\\' || k_C == ':')
        {
            clean.push_back('_');
        }
        else
        {
            clean.push_back(k_C);
        }
    }
    if (clean.empty() || clean == "." || clean == "..")
    {
        return "default";
    }
    return clean;
}

auto CanonicalKeyForConflict(const Fs::path& path, bool caseInsensitive) -> std::string
{
    std::string key = path.lexically_normal().generic_string();
    while (key.size() > 1 && key.back() == '/')
    {
        key.pop_back();
    }
    if (caseInsensitive)
    {
        return AsciiLowerCopy(key);
    }
    return key;
}

} // namespace

auto DefaultDynamicInterpreter(std::string_view arch) -> std::string
{
    if (arch == "aarch64" || arch == "arm64")
    {
        return "/lib/ld-linux-aarch64.so.1";
    }
    if (arch == "x86_64" || arch == "x64" || arch == "amd64")
    {
        return "/lib64/ld-linux-x86-64.so.2";
    }
    return {};
}

auto CollectAmbientCrossEnvNames() -> std::vector<std::string>
{
    std::vector<std::string> names;
#ifdef _WIN32
    LPWCH block = GetEnvironmentStringsW();
    if (block != nullptr)
    {
        const wchar_t* cursor = block;
        while (*cursor != L'\0')
        {
            const std::wstring_view k_Entry(cursor);
            const std::size_t k_Eq = k_Entry.find(L'=');
            if (k_Eq != std::wstring_view::npos && k_Eq > 0)
            {
                const std::wstring_view k_NameW = k_Entry.substr(0, k_Eq);
                std::string name;
                name.reserve(k_NameW.size());
                bool ascii = true;
                for (const wchar_t k_Wc : k_NameW)
                {
                    if (k_Wc >= 0x80)
                    {
                        ascii = false;
                        break;
                    }
                    name.push_back(static_cast<char>(k_Wc));
                }
                if (ascii && ShouldStripEnvVar(name))
                {
                    names.push_back(std::move(name));
                }
            }
            cursor += k_Entry.size() + 1;
        }
        FreeEnvironmentStringsW(block);
    }
#else
    if (environ != nullptr)
    {
        for (char* const* env = environ; *env != nullptr; ++env)
        {
            const std::string_view k_Entry(*env);
            const std::size_t k_Eq = k_Entry.find('=');
            if (k_Eq != std::string_view::npos && k_Eq > 0)
            {
                const std::string_view k_Name = k_Entry.substr(0, k_Eq);
                if (ShouldStripEnvVar(k_Name))
                {
                    names.emplace_back(k_Name);
                }
            }
        }
    }
#endif
    return names;
}

auto SanitizedCrossLinkEnv(const std::vector<std::string>& ambientNames) -> CrossLinkEnvironment
{
    CrossLinkEnvironment env;
    std::set<std::string> seenLower;
    const auto k_Add = [&](std::string_view name)
    {
        const std::string k_Lower = AsciiLowerCopy(name);
        if (seenLower.insert(k_Lower).second)
        {
            env.m_UnsetVars.emplace_back(name);
        }
    };
    for (const char* var : k_StrippedEnvVars)
    {
        k_Add(var);
    }
    for (const auto& name : ambientNames)
    {
        if (ShouldStripEnvVar(name))
        {
            k_Add(name);
        }
    }
    return env;
}

auto IsGnuElfLinkerPath(const Fs::path& linkerPath) -> bool
{
    return IsGnuLldBinaryPath(linkerPath);
}

auto IsGnuCoffLinkerPath(const Fs::path& linkerPath) -> bool
{
    return IsGnuLldBinaryPath(linkerPath);
}

namespace
{
auto PlanCoffGnuCrossLink(const CrossLinkOptions& options) -> std::expected<CrossLinkInvocation, std::string>
{
    if (options.m_Target.m_Os != "windows")
    {
        return std::unexpected("CoffGnu CrossLinkPlan supports Windows GNU/UCRT targets only, got os '" +
                               options.m_Target.m_Os + "'");
    }
    if (options.m_Target.m_Triple.empty())
    {
        return std::unexpected("CoffGnu CrossLinkPlan requires a non-empty target triple");
    }
    if (LinkInternal::AsciiIContains(options.m_Target.m_Triple, "msvc"))
    {
        return std::unexpected("CoffGnu CrossLinkPlan rejects MSVC triple '" + options.m_Target.m_Triple +
                               "'; use GNU/UCRT triple (e.g. x86_64-w64-windows-gnu)");
    }
    if (options.m_Output.empty())
    {
        return std::unexpected("CoffGnu CrossLinkPlan requires a non-empty output path");
    }
    if (options.m_Target.m_Arch != "x86_64" && options.m_Target.m_Arch != "x64" && options.m_Target.m_Arch != "amd64")
    {
        return std::unexpected("unsupported CoffGnu target architecture '" + options.m_Target.m_Arch +
                               "' (only x86_64/x64/amd64 supported)");
    }

    CrossLinkEnvironment env = SanitizedCrossLinkEnv(options.m_AmbientEnvNames);

    for (const auto& input : options.m_Objects)
    {
        if (IsLinkerGroupingMarker(input))
        {
            continue;
        }
        if (IsWindowsCoffLinkerFlag(input))
        {
            return std::unexpected("MSVC-only flag/library '" + input + "' is forbidden in CoffGnu link");
        }
    }

    if (options.m_Kind == CrossProductKind::StaticArchive)
    {
        if (options.m_Tools.m_Archiver.empty())
        {
            return std::unexpected("missing archiver (llvm-ar) for CoffGnu target '" + options.m_Target.m_Triple + "'");
        }
        const std::string k_ArLeaf = AsciiLowerCopy(options.m_Tools.m_Archiver.filename().string());
        if (k_ArLeaf.find("lld-link") != std::string::npos || k_ArLeaf.find("llvm-lib") != std::string::npos ||
            k_ArLeaf == "lib.exe")
        {
            return std::unexpected("MSVC COFF archiver '" + options.m_Tools.m_Archiver.string() +
                                   "' cannot produce deterministic GNU/UCRT static archive (use llvm-ar)");
        }
        std::vector<std::string> members;
        members.reserve(options.m_Objects.size());
        for (const auto& member : options.m_Objects)
        {
            if (!IsLinkerGroupingMarker(member))
            {
                members.push_back(member);
            }
        }
        if (!options.m_ArchiveStagingDir.empty())
        {
            auto flatRes = FlattenCoffArchiveInputs(members, options.m_ArchiveStagingDir, k_CoffMachineAmd64);
            if (!flatRes)
            {
                return std::unexpected(flatRes.error());
            }
            members = std::move(*flatRes);
        }
        else
        {
            for (const auto& member : members)
            {
                const std::string k_Ext = AsciiLowerCopy(Fs::path(member).extension().string());
                if (k_Ext == ".a" || k_Ext == ".lib")
                {
                    return std::unexpected("static archive input '" + member +
                                           "' requires archive staging dir to flatten (nested opaque archives are "
                                           "disallowed)");
                }
            }
            if (options.m_ValidateInputMachines)
            {
                if (auto ok = ValidateInputCoffObjectsMachine(members, k_CoffMachineAmd64); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
        }

        std::vector<std::string> arArgs;
        arArgs.reserve(3 + members.size());
        arArgs.push_back(options.m_Tools.m_Archiver.string());
        arArgs.emplace_back("qcsDL");
        arArgs.push_back(FormatPathForGnuDriver(options.m_Output));
        for (const auto& m : members)
        {
            arArgs.push_back(FormatPathForGnuDriver(Fs::path(m)));
        }
        const bool k_HadRsp = !options.m_ResponseFile.empty();
        auto wrapped = k_HadRsp ? WithResponseFile(std::move(arArgs), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                                : std::expected<std::vector<std::string>, std::string>(std::move(arArgs));
        if (!wrapped)
        {
            return std::unexpected(wrapped.error());
        }
        const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
        return CrossLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile, k_UsedRsp};
    }

    if (options.m_Tools.m_Clang.empty())
    {
        return std::unexpected("missing Clang driver for CoffGnu link to '" + options.m_Target.m_Triple + "'");
    }
    if (!IsGnuCoffLinkerPath(options.m_Tools.m_Lld))
    {
        return std::unexpected("CoffGnu link to '" + options.m_Target.m_Triple + "' requires GNU/MinGW ld.lld, got '" +
                               options.m_Tools.m_Lld.string() + "'");
    }
    if (options.m_Sdk.m_Sysroot.empty())
    {
        return std::unexpected("CoffGnu link to '" + options.m_Target.m_Triple + "' requires an explicit --sysroot");
    }
    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        if (IsWindowsCoffLinkerFlag(extra))
        {
            return std::unexpected("MSVC-only linker flag/library '" + extra + "' is forbidden in CoffGnu link");
        }
        if (IsElfOnlyLinkerFlagForCoffGnu(extra))
        {
            return std::unexpected("ELF-only flag '" + extra + "' is forbidden in CoffGnu link");
        }
    }
    if (auto ok = ValidateNoForbiddenRpaths(options.m_ExtraLinkerArgs, options.m_Sdk); !ok)
    {
        return std::unexpected(ok.error());
    }
    if (options.m_ValidateInputMachines)
    {
        if (auto ok = ValidateInputCoffObjectsMachine(options.m_Objects, k_CoffMachineAmd64); !ok)
        {
            return std::unexpected(ok.error());
        }
    }

    const bool k_IsShared = options.m_Kind == CrossProductKind::SharedLibrary;

    std::vector<std::string> driver;
    driver.reserve(32 + options.m_Sdk.m_LibraryRoots.size() + options.m_Objects.size() +
                   options.m_ExtraLinkerArgs.size() + options.m_UndefinedSymbols.size());
    driver.push_back(options.m_Tools.m_Clang.string());
    driver.emplace_back("--no-default-config");
    driver.push_back("--target=" + options.m_Target.m_Triple);
    driver.push_back("--sysroot=" + FormatPathForGnuDriver(options.m_Sdk.m_Sysroot));
    if (!options.m_ResourceDir.empty())
    {
        driver.push_back("-resource-dir=" + FormatPathForGnuDriver(options.m_ResourceDir));
    }
    driver.emplace_back("-fuse-ld=lld");
    driver.push_back("--ld-path=" + FormatPathForGnuDriver(options.m_Tools.m_Lld));

    for (const auto& libRoot : options.m_Sdk.m_LibraryRoots)
    {
        if (!libRoot.empty())
        {
            driver.push_back("-L" + FormatPathForGnuDriver(libRoot));
        }
    }

    if (k_IsShared)
    {
        driver.emplace_back("-shared");
        if (!options.m_ImportLibOutput.empty())
        {
            const std::string k_Implib = FormatPathForGnuDriver(options.m_ImportLibOutput);
            if (k_Implib.find(',') == std::string::npos)
            {
                driver.push_back("-Wl,--out-implib," + k_Implib);
            }
            else
            {
                driver.emplace_back("-Xlinker");
                driver.emplace_back("--out-implib");
                driver.emplace_back("-Xlinker");
                driver.push_back(k_Implib);
            }
        }
        if (!options.m_DefFile.empty())
        {
            driver.push_back(FormatPathForGnuDriver(options.m_DefFile));
        }
    }

    driver.emplace_back("-o");
    driver.push_back(FormatPathForGnuDriver(options.m_Output));
    driver.emplace_back("-nodefaultlibs");

    if (options.m_GcSections && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--gc-sections"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--gc-sections");
    }

    for (const auto& input : options.m_Objects)
    {
        if (input == "--whole-archive" || input == "--no-whole-archive" || input.starts_with('-'))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back(input);
        }
        else
        {
            driver.push_back(FormatPathForGnuDriver(Fs::path(input)));
        }
    }

    for (const auto& sym : options.m_UndefinedSymbols)
    {
        if (!sym.empty())
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--undefined=" + sym);
        }
    }

    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        driver.emplace_back("-Xlinker");
        driver.push_back(extra);
    }

    static constexpr std::string_view k_GnuUcrtLibs[] = {
        "mingw32", "mingwex", "ucrt", "kernel32", "synchronization", "advapi32", "bcrypt", "ws2_32",
    };
    for (const std::string_view k_Lib : k_GnuUcrtLibs)
    {
        if (!HasLibArg(driver, k_Lib))
        {
            driver.push_back("-l" + std::string(k_Lib));
        }
    }
    const auto k_HasSdkArchive = [&](std::string_view filename) -> bool
    {
        std::error_code ec;
        if (!options.m_Sdk.m_Sysroot.empty() && Fs::is_regular_file(options.m_Sdk.m_Sysroot / "lib" / filename, ec))
        {
            return true;
        }
        for (const auto& libRoot : options.m_Sdk.m_LibraryRoots)
        {
            ec.clear();
            if (!libRoot.empty() && Fs::is_regular_file(libRoot / filename, ec))
            {
                return true;
            }
        }
        return false;
    };
    if (k_HasSdkArchive("libclang_rt.builtins-x86_64.a") && !HasLibArg(driver, "clang_rt.builtins-x86_64"))
    {
        driver.emplace_back("-lclang_rt.builtins-x86_64");
    }
    if (k_HasSdkArchive("libunwind.a") && !HasLibArg(driver, "unwind"))
    {
        driver.emplace_back("-lunwind");
    }

    const bool k_HadRsp = !options.m_ResponseFile.empty();
    auto wrapped = k_HadRsp ? WithResponseFile(std::move(driver), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                            : std::expected<std::vector<std::string>, std::string>(std::move(driver));
    if (!wrapped)
    {
        return std::unexpected(wrapped.error());
    }
    const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
    return CrossLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile, k_UsedRsp};
}
} // namespace

auto PlanCrossLink(const CrossLinkOptions& options) -> std::expected<CrossLinkInvocation, std::string>
{
    switch (options.m_Flavor)
    {
    case CrossLinkFlavor::CoffGnu:
        return PlanCoffGnuCrossLink(options);
    case CrossLinkFlavor::ElfGnu:
        break;
    }

    if (options.m_Target.m_Os != "linux")
    {
        return std::unexpected("ElfGnu CrossLinkPlan supports GNU/Linux ELF targets only, got os '" +
                               options.m_Target.m_Os + "'");
    }
    if (options.m_Target.m_Triple.empty())
    {
        return std::unexpected("CrossLinkPlan requires a non-empty target triple");
    }
    if (options.m_Output.empty())
    {
        return std::unexpected("CrossLinkPlan requires a non-empty output path");
    }
    const std::uint16_t k_ExpectedMachine = ElfMachineForArch(options.m_Target.m_Arch);
    if (k_ExpectedMachine == 0)
    {
        return std::unexpected("unsupported ELF target architecture '" + options.m_Target.m_Arch + "'");
    }

    CrossLinkEnvironment env = SanitizedCrossLinkEnv(options.m_AmbientEnvNames);

    if (options.m_Kind == CrossProductKind::StaticArchive)
    {
        if (options.m_Tools.m_Archiver.empty())
        {
            return std::unexpected("missing cross archiver (llvm-ar) for target '" + options.m_Target.m_Triple + "'");
        }
        const std::string k_ArLeaf = AsciiLowerCopy(options.m_Tools.m_Archiver.filename().string());
        if (k_ArLeaf.find("lld-link") != std::string::npos || k_ArLeaf.find("llvm-lib") != std::string::npos ||
            k_ArLeaf == "lib.exe")
        {
            return std::unexpected("COFF archiver '" + options.m_Tools.m_Archiver.string() +
                                   "' cannot produce GNU/Linux ELF static archive");
        }
        std::vector<std::string> members;
        members.reserve(options.m_Objects.size());
        for (const auto& member : options.m_Objects)
        {
            if (member != "--whole-archive" && member != "--no-whole-archive" && member != "--start-lib" &&
                member != "--end-lib")
            {
                members.push_back(member);
            }
        }
        if (!options.m_ArchiveStagingDir.empty())
        {
            auto flatRes = FlattenArchiveInputs(members, options.m_ArchiveStagingDir, k_ExpectedMachine);
            if (!flatRes)
            {
                return std::unexpected(flatRes.error());
            }
            members = std::move(*flatRes);
        }
        else
        {
            // Never allow nested opaque archives when no staging directory is provided.
            for (const auto& member : members)
            {
                const std::string k_Ext = AsciiLowerCopy(Fs::path(member).extension().string());
                if (k_Ext == ".a" || k_Ext == ".lib")
                {
                    return std::unexpected("static archive input '" + member +
                                           "' requires archive staging dir to flatten (nested opaque archives are "
                                           "disallowed)");
                }
            }
            if (options.m_ValidateInputMachines)
            {
                if (auto ok = ValidateInputObjectsMachine(members, k_ExpectedMachine); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            for (auto& member : members)
            {
                member = FormatPathForGnuDriver(Fs::path(member));
            }
        }

        std::vector<std::string> arArgs;
        arArgs.reserve(3 + members.size());
        arArgs.push_back(options.m_Tools.m_Archiver.string());
        arArgs.emplace_back("rcsD");
        arArgs.push_back(FormatPathForGnuDriver(options.m_Output));
        for (const auto& m : members)
        {
            arArgs.push_back(FormatPathForGnuDriver(Fs::path(m)));
        }

        const bool k_HadRsp = !options.m_ResponseFile.empty();
        auto wrapped = k_HadRsp ? WithResponseFile(std::move(arArgs), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                                : std::expected<std::vector<std::string>, std::string>(std::move(arArgs));
        if (!wrapped)
        {
            return std::unexpected(wrapped.error());
        }
        const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
        return CrossLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile, k_UsedRsp};
    }

    if (options.m_Tools.m_Clang.empty())
    {
        return std::unexpected("missing host Clang driver for cross link to '" + options.m_Target.m_Triple + "'");
    }
    if (!IsGnuElfLinkerPath(options.m_Tools.m_Lld))
    {
        return std::unexpected("cross link to '" + options.m_Target.m_Triple + "' requires GNU ELF ld.lld, got '" +
                               options.m_Tools.m_Lld.string() + "'");
    }
    if (options.m_Sdk.m_Sysroot.empty())
    {
        return std::unexpected("cross link to '" + options.m_Target.m_Triple + "' requires an explicit --sysroot");
    }
    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        if (IsWindowsCoffLinkerFlag(extra))
        {
            return std::unexpected("Windows COFF linker flag/library '" + extra +
                                   "' is forbidden in GNU/Linux ELF cross link");
        }
    }
    if (auto ok = ValidateNoForbiddenRpaths(options.m_ExtraLinkerArgs, options.m_Sdk); !ok)
    {
        return std::unexpected(ok.error());
    }
    if (options.m_ValidateInputMachines)
    {
        if (auto ok = ValidateInputObjectsMachine(options.m_Objects, k_ExpectedMachine); !ok)
        {
            return std::unexpected(ok.error());
        }
    }

    const bool k_IsShared = options.m_Kind == CrossProductKind::SharedLibrary;
    const bool k_IsPieExe =
        options.m_Kind == CrossProductKind::Executable || options.m_Kind == CrossProductKind::TestExecutable;

    std::vector<std::string> driver;
    driver.reserve(28 + options.m_Sdk.m_LibraryRoots.size() + options.m_Objects.size() +
                   options.m_ExtraLinkerArgs.size() + options.m_UndefinedSymbols.size());
    driver.push_back(options.m_Tools.m_Clang.string());
    driver.emplace_back("--no-default-config");
    driver.push_back("--target=" + options.m_Target.m_Triple);
    driver.push_back("--sysroot=" + FormatPathForGnuDriver(options.m_Sdk.m_Sysroot));
    if (!options.m_ResourceDir.empty())
    {
        driver.push_back("-resource-dir=" + FormatPathForGnuDriver(options.m_ResourceDir));
    }
    driver.emplace_back("-fuse-ld=lld");
    driver.push_back("--ld-path=" + FormatPathForGnuDriver(options.m_Tools.m_Lld));

    if (k_IsShared)
    {
        driver.emplace_back("-shared");
        const std::string k_Soname = options.m_Soname.empty() ? options.m_Output.filename().string() : options.m_Soname;
        if (!k_Soname.empty() && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "-soname="))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("-soname=" + k_Soname);
        }
        if (!options.m_VersionScript.empty() && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--version-script="))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--version-script=" + FormatPathForGnuDriver(options.m_VersionScript));
        }
    }
    else if (k_IsPieExe)
    {
        driver.emplace_back("-pie");
        std::string interp = options.m_Sdk.m_DynamicInterpreter;
        if (interp.empty())
        {
            interp = options.m_Target.m_DynamicInterpreter;
        }
        if (interp.empty())
        {
            interp = DefaultDynamicInterpreter(options.m_Target.m_Arch);
        }
        if (!interp.empty() && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--dynamic-linker="))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--dynamic-linker=" + interp);
        }
    }

    for (const auto& libRoot : options.m_Sdk.m_LibraryRoots)
    {
        if (!libRoot.empty())
        {
            driver.push_back("-L" + FormatPathForGnuDriver(libRoot));
        }
    }

    driver.emplace_back("-o");
    driver.push_back(FormatPathForGnuDriver(options.m_Output));

    if (options.m_UseBuildId && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--build-id"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--build-id=sha1");
    }
    if (options.m_GcSections && !HasLinkerFlagPrefix(options.m_ExtraLinkerArgs, "--gc-sections"))
    {
        driver.emplace_back("-Xlinker");
        driver.emplace_back("--gc-sections");
    }

    // Use explicit CRT objects when the SDK provides a flat relocatable sysroot/lib + sysroot/lib/gcc
    // layout (e.g. L3 target SDK) where Clang's GCC-triplet discovery does not locate crtbeginS.o.
    const auto k_FindCrt = [&](std::string_view fileName) -> Fs::path
    {
        std::error_code ec;
        for (const auto& root : options.m_Sdk.m_LibraryRoots)
        {
            const Fs::path k_Candidate = root / fileName;
            if (!root.empty() && Fs::is_regular_file(k_Candidate, ec) && !ec)
            {
                return k_Candidate;
            }
            ec.clear();
        }
        Fs::path fallback = options.m_Sdk.m_Sysroot / "lib" / fileName;
        if (Fs::is_regular_file(fallback, ec) && !ec)
        {
            return fallback;
        }
        return {};
    };
    const Fs::path k_Scrt1 = k_IsPieExe ? k_FindCrt("Scrt1.o") : Fs::path{};
    const Fs::path k_Crti = k_FindCrt("crti.o");
    const Fs::path k_CrtbeginS = k_FindCrt("crtbeginS.o");
    const Fs::path k_CrtendS = k_FindCrt("crtendS.o");
    const Fs::path k_Crtn = k_FindCrt("crtn.o");
    const bool k_ExplicitCrt = !k_Crti.empty() && !k_CrtbeginS.empty() && !k_CrtendS.empty() && !k_Crtn.empty() &&
                               (!k_IsPieExe || !k_Scrt1.empty());
    if (k_ExplicitCrt)
    {
        driver.emplace_back("-nostartfiles");
        driver.emplace_back("-nodefaultlibs");
        if (k_IsPieExe)
        {
            driver.push_back(FormatPathForGnuDriver(k_Scrt1));
        }
        driver.push_back(FormatPathForGnuDriver(k_Crti));
        driver.push_back(FormatPathForGnuDriver(k_CrtbeginS));
    }

    // Preserve exact LinkInputs / LinkRuntime dependency ordering inside Clang's CRT wrapper.
    for (const auto& input : options.m_Objects)
    {
        if (input == "--whole-archive" || input == "--no-whole-archive" || input.starts_with('-'))
        {
            driver.emplace_back("-Xlinker");
            driver.push_back(input);
        }
        else
        {
            driver.push_back(FormatPathForGnuDriver(Fs::path(input)));
        }
    }

    for (const auto& sym : options.m_UndefinedSymbols)
    {
        if (!sym.empty())
        {
            driver.emplace_back("-Xlinker");
            driver.push_back("--undefined=" + sym);
        }
    }

    // Pass linker flags verbatim via -Xlinker so embedded commas never split.
    for (const auto& extra : options.m_ExtraLinkerArgs)
    {
        driver.emplace_back("-Xlinker");
        driver.push_back(extra);
    }

    if (k_ExplicitCrt)
    {
        driver.emplace_back("-lc");
        driver.emplace_back("-lgcc");
        if (!k_FindCrt("libgcc_s.so").empty())
        {
            driver.emplace_back("-Xlinker");
            driver.emplace_back("--as-needed");
            driver.emplace_back("-lgcc_s");
            driver.emplace_back("-Xlinker");
            driver.emplace_back("--no-as-needed");
        }
        driver.push_back(FormatPathForGnuDriver(k_CrtendS));
        driver.push_back(FormatPathForGnuDriver(k_Crtn));
    }

    const bool k_HadRsp = !options.m_ResponseFile.empty();
    auto wrapped = k_HadRsp ? WithResponseFile(std::move(driver), options.m_ResponseFile, ResponseFileFlavor::Gnu)
                            : std::expected<std::vector<std::string>, std::string>(std::move(driver));
    if (!wrapped)
    {
        return std::unexpected(wrapped.error());
    }
    const bool k_UsedRsp = wrapped->size() == 2 && (*wrapped)[1].starts_with('@');
    return CrossLinkInvocation{std::move(*wrapped), std::move(env), options.m_ResponseFile, k_UsedRsp};
}

auto DefaultOutputFilename(std::string_view moduleName, std::string_view targetOs, std::string_view libraryKind)
    -> std::string
{
    const bool k_TargetWindows = targetOs == "windows";
    if (!libraryKind.empty())
    {
        const bool k_Shared = libraryKind == "shared" || libraryKind == "reloadable";
        return (k_TargetWindows ? std::string() : std::string("lib")) + std::string(moduleName) +
               (k_TargetWindows ? (k_Shared ? ".dll" : ".lib") : (k_Shared ? ".so" : ".a"));
    }
    return std::string(moduleName) + (k_TargetWindows ? ".exe" : "");
}

auto ResolveDefaultOutputPath(const OutputNamingRequest& request) -> Fs::path
{
    const Fs::path k_BuildDir = request.m_StateRoot / "build";
    if (request.m_IsForeignTarget)
    {
        const std::string k_Target = SafePathSegment(request.m_TargetName);
        const std::string k_Profile =
            request.m_Profile.empty() ? std::string("dev") : SafePathSegment(request.m_Profile);
        const Fs::path k_TargetDir = k_BuildDir / k_Target / k_Profile;
        if (request.m_EmitObj)
        {
            return k_TargetDir / (request.m_ModuleName + "-obj");
        }
        return k_TargetDir / DefaultOutputFilename(request.m_ModuleName, request.m_TargetOs, request.m_LibraryKind);
    }

    // Native default paths remain untouched.
    if (request.m_EmitObj)
    {
        return k_BuildDir / (request.m_ModuleName + "-" + request.m_TargetName + "-obj");
    }
    return k_BuildDir / DefaultOutputFilename(request.m_ModuleName, request.m_TargetOs, request.m_LibraryKind);
}

auto DetectOutputDestinationConflicts(const std::vector<ExplicitOutputClaim>& claims)
    -> std::expected<void, std::string>
{
    for (std::size_t i = 0; i < claims.size(); ++i)
    {
        if (claims[i].m_Destination.empty())
        {
            continue;
        }
        for (std::size_t j = i + 1; j < claims.size(); ++j)
        {
            if (claims[j].m_Destination.empty())
            {
                continue;
            }
            const bool k_CaseInsensitive = claims[i].m_CaseInsensitive || claims[j].m_CaseInsensitive;
            const std::string k_A = CanonicalKeyForConflict(claims[i].m_Destination, k_CaseInsensitive);
            const std::string k_B = CanonicalKeyForConflict(claims[j].m_Destination, k_CaseInsensitive);
            if (k_A == k_B)
            {
                return std::unexpected("output destination conflict on '" + claims[i].m_Destination.string() +
                                       "' between " + claims[i].m_OwnerLabel + " and " + claims[j].m_OwnerLabel);
            }
        }
    }
    return {};
}

} // namespace Agni
