#include "Upgrade.hpp"

#include "config.hpp"
#include "DiagnosticRender.hpp"
#include "GitSource.hpp"
#include "package/Error.hpp"
#include "package/registry/HttpClient.hpp"
#include "package/registry/NativeHttp.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "platform/VendorCatalog.hpp"
#include "protocol/Json.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{

constexpr std::string_view k_DefaultUpgradeRepo = "willramanand/agni";
constexpr std::string_view k_DefaultGithubApiUrl = "https://api.github.com";
constexpr size_t k_MaxUpgradeUrlBytes = 2048;
constexpr size_t k_MaxApiResponseBytes = size_t{4} * 1024 * 1024;
constexpr size_t k_MaxChecksumFileBytes = size_t{1} * 1024 * 1024;
constexpr size_t k_MaxArchiveDownloadBytes = size_t{768} * 1024 * 1024;
constexpr size_t k_MaxArchiveEntries = 65536;
constexpr size_t k_MaxPortableManifestBytes = size_t{16} * 1024 * 1024;
constexpr uint64_t k_MaxPortableExpandedBytes = uint64_t{2} * 1024 * 1024 * 1024;
constexpr uint64_t k_MaxPortableFileBytes = uint64_t{512} * 1024 * 1024;
constexpr size_t k_MaxPortableEntries = 65536;
constexpr size_t k_MaxPortablePathDepth = 32;
constexpr uint64_t k_PortableSpaceHeadroomBytes = uint64_t{64} * 1024 * 1024;
constexpr unsigned k_UpgradeHttpTimeoutMs = 300 * 1000;
constexpr int k_MaxUpgradeHttpAttempts = 3;
constexpr int64_t k_MaxUpgradeRetryAfterSecs = 60;
constexpr int64_t k_BaseUpgradeBackoffMs = 200;
constexpr int64_t k_MaxUpgradeMetaMaxAgeSecs = 3600;

auto MakeError(const std::string& code, const std::string& message) -> std::unexpected<Error>
{
    return std::unexpected(Error(code, message));
}

auto AsciiLower(std::string_view s) -> std::string
{
    std::string out(s);
    for (char& c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

auto TrimCopy(std::string_view sv) -> std::string
{
    size_t b = 0;
    while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n'))
    {
        ++b;
    }
    size_t e = sv.size();
    while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n'))
    {
        --e;
    }
    return std::string(sv.substr(b, e - b));
}

auto Shown(std::string_view text) -> std::string
{
    std::string out(text.substr(0, 256));
    std::replace_if(
        out.begin(), out.end(),
        [](char c)
        {
            const auto k_B = static_cast<unsigned char>(c);
            return c != '\n' && (k_B < 0x20 || k_B >= 0x7f);
        },
        '?');
    return out;
}

auto IsHex64(std::string_view text) -> bool
{
    return text.size() == 64 && std::all_of(text.begin(), text.end(),
                                            [](char c)
                                            {
                                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                                       (c >= 'A' && c <= 'F');
                                            });
}

auto NextNonce() -> uint64_t
{
    std::random_device rd;
    return (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
}

auto AbsEnvPath(const char* name) -> std::optional<Fs::path>
{
    const auto k_V = TryEnvironmentValue(name);
    if (!k_V || !*k_V || (*k_V)->empty())
    {
        return std::nullopt;
    }
    Fs::path p(**k_V);
    return p.is_absolute() ? std::optional<Fs::path>(p) : std::nullopt;
}

auto AbsAgniEnvPath(const char* suffix) -> std::optional<Fs::path>
{
    const auto k_V = TryAgniEnv(suffix);
    if (!k_V || !*k_V || (*k_V)->empty())
    {
        return std::nullopt;
    }
    Fs::path p(**k_V);
    return p.is_absolute() ? std::optional<Fs::path>(p) : std::nullopt;
}

auto IsLoopbackHttp(std::string_view rest) -> bool
{
    const auto k_Slash = rest.find('/');
    const std::string_view k_Authority = k_Slash == std::string_view::npos ? rest : rest.substr(0, k_Slash);
    if (k_Authority.empty())
    {
        return false;
    }
    if (k_Authority.front() == '[')
    {
        const auto k_Close = k_Authority.find(']');
        if (k_Close == std::string_view::npos)
        {
            return false;
        }
        const std::string k_Host = AsciiLower(k_Authority.substr(0, k_Close + 1));
        const std::string_view k_Tail = k_Authority.substr(k_Close + 1);
        if (k_Host != "[::1]")
        {
            return false;
        }
        if (k_Tail.empty())
        {
            return true;
        }
        if (k_Tail.front() != ':' || k_Tail.size() == 1)
        {
            return false;
        }
        return std::all_of(k_Tail.begin() + 1, k_Tail.end(),
                           [](char c)
                           {
                               return c >= '0' && c <= '9';
                           });
    }
    const auto k_Colon = k_Authority.rfind(':');
    const std::string k_Host =
        AsciiLower(k_Colon == std::string_view::npos ? k_Authority : k_Authority.substr(0, k_Colon));
    if (k_Host != "127.0.0.1" && k_Host != "localhost")
    {
        return false;
    }
    if (k_Colon == std::string_view::npos)
    {
        return true;
    }
    const std::string_view k_Port = k_Authority.substr(k_Colon + 1);
    return !k_Port.empty() && std::all_of(k_Port.begin(), k_Port.end(),
                                          [](char c)
                                          {
                                              return c >= '0' && c <= '9';
                                          });
}

auto ValidUpgradeUrl(std::string_view url, bool allowLoopbackHttp) -> bool
{
    if (url.empty() || url.size() > k_MaxUpgradeUrlBytes)
    {
        return false;
    }
    for (char const k_C : url)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B <= 0x20 || k_B >= 0x7f || k_C == '\\' || k_C == '@' || k_C == '#' ||
            ((k_C == '[' || k_C == ']') && !url.starts_with("http://[")))
        {
            return false;
        }
    }
    if (url.starts_with("https://"))
    {
        const auto k_Rest = url.substr(8);
        const auto k_Slash = k_Rest.find('/');
        const auto k_Host = k_Slash == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_Slash);
        return !k_Host.empty() && k_Host.front() != '.' && k_Host.front() != ':';
    }
    if (allowLoopbackHttp && url.starts_with("http://"))
    {
        return IsLoopbackHttp(url.substr(7));
    }
    return false;
}

auto StripTrailingSlashes(std::string_view url) -> std::string
{
    std::string out(url);
    while (out.size() > 8 && out.back() == '/')
    {
        out.pop_back();
    }
    return out;
}

auto ValidRepoSlug(std::string_view repo) -> bool
{
    if (repo.empty() || repo.size() > 256)
    {
        return false;
    }
    const auto k_Slash = repo.find('/');
    if (k_Slash == std::string_view::npos || repo.find('/', k_Slash + 1) != std::string_view::npos)
    {
        return false;
    }
    const auto k_Owner = repo.substr(0, k_Slash);
    const auto k_Name = repo.substr(k_Slash + 1);
    auto const k_ValidPart = [](std::string_view part)
    {
        if (part.empty() || part == "." || part == "..")
        {
            return false;
        }
        for (char const k_C : part)
        {
            if ((k_C < 'a' || k_C > 'z') && (k_C < 'A' || k_C > 'Z') && (k_C < '0' || k_C > '9') && k_C != '-' &&
                k_C != '_' && k_C != '.')
            {
                return false;
            }
        }
        return true;
    };
    return k_ValidPart(k_Owner) && k_ValidPart(k_Name);
}

auto StripLeadingV(std::string_view ver) -> std::string
{
    if (!ver.empty() && (ver.front() == 'v' || ver.front() == 'V'))
    {
        ver.remove_prefix(1);
    }
    return std::string(ver);
}

auto NormalizeCurrentVersion(std::string_view raw) -> std::string
{
    std::string v = StripLeadingV(raw);
    constexpr std::string_view k_Suffix = "-prototype";
    if (v.ends_with(k_Suffix))
    {
        v.resize(v.size() - k_Suffix.size());
    }
    return v;
}

auto PlatformSlug() -> std::string_view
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
#if defined(__aarch64__)
    return "linux-arm64";
#else
    return "linux-x64";
#endif
#else
    return "unknown";
#endif
}

auto PlatformArchiveExt() -> std::string_view
{
#ifdef _WIN32
    return ".zip";
#else
    return ".tar.gz";
#endif
}

auto PortablePlatformSlug() -> std::string_view
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-arm64-ucrt";
#else
    return "windows-x64-ucrt";
#endif
#elif defined(__linux__)
#if defined(__aarch64__)
    return "linux-arm64-gnu";
#else
    return "linux-x64-gnu";
#endif
#else
    return "unknown";
#endif
}

auto PortableEnclosingDirName(std::string_view version) -> std::string
{
    return "agni-" + std::string(version) + "-portable-" + std::string(PortablePlatformSlug());
}

auto HasDuplicateJsonKeys(const Agni::Protocol::Json& value) -> bool
{
    if (value.IsObject())
    {
        std::set<std::string> seen;
        for (const auto& [k_Key, k_Child] : value.Members())
        {
            if (!seen.insert(k_Key).second)
            {
                return true;
            }
            if (HasDuplicateJsonKeys(k_Child))
            {
                return true;
            }
        }
        return false;
    }
    if (value.IsArray())
    {
        for (const auto& item : value.Items())
        {
            if (HasDuplicateJsonKeys(item))
            {
                return true;
            }
        }
    }
    return false;
}

auto IsWindowsReservedStem(std::string_view seg) -> bool
{
    const auto k_Dot = seg.find('.');
    const std::string k_Stem = AsciiLower(k_Dot == std::string_view::npos ? seg : seg.substr(0, k_Dot));
    if (k_Stem == "con" || k_Stem == "prn" || k_Stem == "aux" || k_Stem == "nul")
    {
        return true;
    }
    if (k_Stem.size() == 4 && (k_Stem.starts_with("com") || k_Stem.starts_with("lpt")) && k_Stem[3] >= '1' &&
        k_Stem[3] <= '9')
    {
        return true;
    }
    return false;
}

auto ValidatePortableRelPath(std::string_view raw) -> std::expected<std::string, Error>
{
    std::string_view s = raw;
    if (!s.empty() && s.back() == '\r')
    {
        s.remove_suffix(1);
    }
    if (s.empty())
    {
        return MakeError("PKG0007", "empty portable archive path");
    }
    while (s.ends_with('/'))
    {
        s.remove_suffix(1);
    }
    if (s.empty() || s == ".")
    {
        return std::string{};
    }
    if (s.front() == '/' || s.front() == '\\' || s.find('\\') != std::string_view::npos ||
        s.find(':') != std::string_view::npos || s.find('\0') != std::string_view::npos)
    {
        return MakeError("PKG0007", "portable archive path contains forbidden root or characters: " + Shown(raw));
    }
    size_t depth = 0;
    for (size_t start = 0; start <= s.size();)
    {
        size_t end = s.find('/', start);
        if (end == std::string_view::npos)
        {
            end = s.size();
        }
        const std::string_view k_Seg = s.substr(start, end - start);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == "..")
        {
            return MakeError("PKG0007", "portable archive path contains invalid segment: " + Shown(raw));
        }
        if (k_Seg.back() == '.' || k_Seg.back() == ' ')
        {
            return MakeError("PKG0007", "portable archive path segment ends with dot or space: " + Shown(raw));
        }
        if (IsWindowsReservedStem(k_Seg))
        {
            return MakeError("PKG0007", "portable archive path contains reserved device name: " + Shown(raw));
        }
        if (++depth > k_MaxPortablePathDepth)
        {
            return MakeError("PKG0007", "portable archive path exceeds maximum depth: " + Shown(raw));
        }
        if (end == s.size())
        {
            break;
        }
        start = end + 1;
    }
    return std::string(s);
}

auto ParseVerboseTarSize(std::string_view line) -> std::optional<uint64_t>
{
    if (line.empty() || line.front() != '-')
    {
        return std::nullopt;
    }
    std::vector<std::string_view> tokens;
    size_t i = 0;
    while (i < line.size() && tokens.size() < 8)
    {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
        {
            ++i;
        }
        if (i >= line.size())
        {
            break;
        }
        const size_t k_Start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r')
        {
            ++i;
        }
        tokens.push_back(line.substr(k_Start, i - k_Start));
    }
    auto const k_ParseUint = [](std::string_view tok) -> std::optional<uint64_t>
    {
        if (tok.empty())
        {
            return std::nullopt;
        }
        uint64_t val = 0;
        const auto k_Fc = std::from_chars(tok.data(), tok.data() + tok.size(), val);
        if (k_Fc.ec != std::errc() || k_Fc.ptr != tok.data() + tok.size())
        {
            return std::nullopt;
        }
        return val;
    };
    // GNU tar: mode owner/group size YYYY-MM-DD HH:MM name
    if (tokens.size() >= 4 && tokens[1].find('/') != std::string_view::npos)
    {
        return k_ParseUint(tokens[2]);
    }
    // bsdtar (Windows): mode links owner group size Mon DD HH:MM name
    if (tokens.size() >= 6)
    {
        if (auto sz = k_ParseUint(tokens[4]))
        {
            return sz;
        }
    }
    // Fallback: mode owner group size ...
    if (tokens.size() >= 5)
    {
        return k_ParseUint(tokens[3]);
    }
    return std::nullopt;
}

auto FindTarProgram() -> std::expected<std::string, Error>;
auto ReadFileBounded(const Fs::path& path, size_t maxBytes) -> std::expected<std::string, Error>;
auto RequireAsset(const Fs::path& path) -> std::expected<void, Error>;

auto ExtractPortableArchiveChecked(const Fs::path& archivePath, const Fs::path& extractDir,
                                   std::string_view expectedRoot) -> std::expected<Fs::path, Error>
{
    const auto k_TarExe = FindTarProgram();
    if (!k_TarExe)
    {
        return std::unexpected(k_TarExe.error());
    }
#ifdef _WIN32
    const char* listFlag = "-tf";
    const char* verboseFlag = "-tvf";
    const char* extractFlag = "-xf";
#else
    const char* listFlag = "-tzf";
    const char* verboseFlag = "-tvzf";
    const char* extractFlag = "-xzf";
#endif

    // 1. Validate entry paths, single enclosing root folder, duplicates, and case collisions.
    const auto k_ListRes = TryCaptureProcess({*k_TarExe, listFlag, archivePath.string()}, size_t{16} * 1024 * 1024,
                                             false, k_UpgradeHttpTimeoutMs);
    if (!k_ListRes)
    {
        return MakeError("PKG0007", "cannot inspect portable release archive: " + Shown(k_ListRes.error()));
    }
    if (k_ListRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "cannot inspect portable release archive: " + Shown(k_ListRes->m_Err));
    }
    const std::string k_Prefix = std::string(expectedRoot) + "/";
    size_t entryCount = 0;
    std::set<std::string> seenExact;
    std::set<std::string> seenLower;
    {
        std::istringstream iss(k_ListRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.empty() || line == "\r")
            {
                continue;
            }
            if (++entryCount > k_MaxPortableEntries)
            {
                return MakeError("PKG0007", "portable release archive exceeds maximum entry count");
            }
            const auto k_Norm = ValidatePortableRelPath(line);
            if (!k_Norm)
            {
                return std::unexpected(k_Norm.error());
            }
            if (k_Norm->empty())
            {
                continue;
            }
            if (*k_Norm != expectedRoot && !k_Norm->starts_with(k_Prefix))
            {
                return MakeError("PKG0007", "portable archive entry outside enclosing folder '" +
                                                std::string(expectedRoot) + "': " + Shown(*k_Norm));
            }
            if (!seenExact.insert(*k_Norm).second)
            {
                return MakeError("PKG0007", "portable archive contains duplicate entry: " + Shown(*k_Norm));
            }
            const std::string k_Low = AsciiLower(*k_Norm);
            if (!seenLower.insert(k_Low).second)
            {
                return MakeError("PKG0007", "portable archive contains case-folding collision: " + Shown(*k_Norm));
            }
        }
    }

    // 2. Reject symlinks / hardlinks / special files and enforce expanded size bounds BEFORE extraction.
    const auto k_VlistRes = TryCaptureProcess({*k_TarExe, verboseFlag, archivePath.string()}, size_t{24} * 1024 * 1024,
                                              false, k_UpgradeHttpTimeoutMs);
    if (!k_VlistRes)
    {
        return MakeError("PKG0007", "cannot inspect portable release archive metadata: " + Shown(k_VlistRes.error()));
    }
    if (k_VlistRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "cannot inspect portable release archive metadata: " + Shown(k_VlistRes->m_Err));
    }
    uint64_t declaredExpanded = 0;
    {
        std::istringstream iss(k_VlistRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.empty() || line == "\r")
            {
                continue;
            }
            if (line.front() != '-' && line.front() != 'd')
            {
                return MakeError("PKG0007", "portable release archive contains forbidden non-regular entry");
            }
            if (line.front() == '-')
            {
                const auto k_Sz = ParseVerboseTarSize(line);
                if (!k_Sz)
                {
                    return MakeError("PKG0007", "cannot parse file size in portable archive listing");
                }
                if (*k_Sz > k_MaxPortableFileBytes)
                {
                    return MakeError("PKG0007", "portable archive file exceeds per-file size limit");
                }
                if (*k_Sz > k_MaxPortableExpandedBytes - declaredExpanded)
                {
                    return MakeError("PKG0007", "portable archive exceeds maximum expanded size limit");
                }
                declaredExpanded += *k_Sz;
            }
        }
    }

    // 3. Extract into isolated sibling staging directory.
    std::error_code ec;
    Fs::create_directories(extractDir, ec);
    if (ec)
    {
        return MakeError("PKG0002", "cannot create portable extraction directory " + extractDir.string());
    }
    const auto k_ExtRes = TryCaptureProcess({*k_TarExe, extractFlag, archivePath.string(), "-C", extractDir.string()},
                                            size_t{1024} * 1024, false, k_UpgradeHttpTimeoutMs);
    if (!k_ExtRes)
    {
        return MakeError("PKG0007", "failed to extract portable release archive: " + Shown(k_ExtRes.error()));
    }
    if (k_ExtRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "failed to extract portable release archive: " + Shown(k_ExtRes->m_Err));
    }

    // 4. Re-verify extracted bytes, zero symlinks/hardlinks/reparse points, and single enclosing root folder.
    uint64_t actualExpanded = 0;
    size_t actualCount = 0;
    for (Fs::recursive_directory_iterator it(extractDir, ec), end; !ec && it != end; it.increment(ec))
    {
        if (++actualCount > k_MaxPortableEntries)
        {
            return MakeError("PKG0007", "extracted portable archive exceeds maximum entry count");
        }
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || k_St.type() == Fs::file_type::symlink)
        {
            return MakeError("PKG0007", "extracted portable archive contains forbidden symbolic link");
        }
#ifdef _WIN32
        const auto k_Attrs = GetFileAttributesW(it->path().c_str());
        if (k_Attrs == INVALID_FILE_ATTRIBUTES || (k_Attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            return MakeError("PKG0007", "extracted portable archive contains forbidden reparse point");
        }
#endif
        if (k_St.type() == Fs::file_type::regular)
        {
            const auto k_Links = Fs::hard_link_count(it->path(), ec);
            if (ec || k_Links > 1)
            {
                return MakeError("PKG0007", "extracted portable archive contains forbidden hardlink");
            }
            const uint64_t k_Sz = Fs::file_size(it->path(), ec);
            if (ec || k_Sz > k_MaxPortableFileBytes || k_Sz > k_MaxPortableExpandedBytes - actualExpanded)
            {
                return MakeError("PKG0007", "extracted portable archive exceeds size limits");
            }
            actualExpanded += k_Sz;
        }
        else if (k_St.type() != Fs::file_type::directory)
        {
            return MakeError("PKG0007", "extracted portable archive contains non-regular entry");
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "failed to scan extracted portable archive tree");
    }

    Fs::path payload = extractDir / std::string(expectedRoot);
    if (!Fs::is_directory(payload, ec) || ec)
    {
        return MakeError("PKG0007", "portable archive missing expected enclosing root directory '" +
                                        std::string(expectedRoot) + "'");
    }
    return payload;
}

auto ParseStrictJsonFile(const Fs::path& path, size_t maxBytes) -> std::expected<Agni::Protocol::Json, Error>
{
    const auto k_Text = ReadFileBounded(path, maxBytes);
    if (!k_Text)
    {
        return std::unexpected(k_Text.error());
    }
    auto parsed = Agni::Protocol::TryParseJson(*k_Text);
    if (!parsed.m_Value || !parsed.m_Value->IsObject())
    {
        return MakeError("PKG0007", "invalid JSON object in " + path.string());
    }
    if (HasDuplicateJsonKeys(*parsed.m_Value))
    {
        return MakeError("PKG0007", "duplicate JSON key in " + path.string());
    }
    return std::move(*parsed.m_Value);
}

auto FileSha256HexBounded(const Fs::path& path, size_t maxBytes) -> std::expected<std::string, Error>
{
    const auto k_Bytes = ReadFileBounded(path, maxBytes);
    if (!k_Bytes)
    {
        return std::unexpected(k_Bytes.error());
    }
    return Agni::Sha256Hex(*k_Bytes);
}

auto CheckPortablePayload(const Fs::path& payload, const Fs::path& tool) -> std::expected<void, Error>
{
    for (const char* req : {"toolchain.json", "host-files.json", "README.md", "LICENSE"})
    {
        if (const auto k_Ok = RequireAsset(payload / req); !k_Ok)
        {
            return k_Ok;
        }
    }
    const Fs::path k_Bin = payload / "bin";
    if (const auto k_Ok = RequireAsset(k_Bin / tool); !k_Ok)
    {
        return k_Ok;
    }
    std::error_code ec;
    for (Fs::directory_iterator it(k_Bin, ec), end; !ec && it != end; it.increment(ec))
    {
        if (it->path().filename() != tool)
        {
            return MakeError("PKG0007", "unexpected portable bin entry: " + it->path().filename().string());
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "cannot inspect portable bin directory: " + ec.message());
    }
    if (!Fs::is_directory(payload / "lib/agni/llvm/bin", ec) || !Fs::is_directory(payload / "lib/agni/llvm/lib", ec))
    {
        return MakeError("PKG0007", "portable archive missing bundled lib/agni/llvm/{bin,lib}");
    }
    for (const char* req :
         {"share/agni/stdlib/std/math.agni", "share/agni/agents/bundle.json", "share/agni/agents/std-index.json",
          "share/agni/agents/std-coverage.json", "share/agni/debug/agni.natvis", "share/agni/debug/agni_gdb.py",
          "share/agni/debug/agni_lldb.py", "share/licenses/agni/LICENSE-LLVM.txt"})
    {
        if (const auto k_Ok = RequireAsset(payload / req); !k_Ok)
        {
            return k_Ok;
        }
    }

    // Validate toolchain.json (schema 1) and bind to host-files.json + target SDK manifests.
    const auto k_Tc = ParseStrictJsonFile(payload / "toolchain.json", k_MaxPortableManifestBytes);
    if (!k_Tc)
    {
        return std::unexpected(k_Tc.error());
    }
    if (k_Tc->IntegerAt("schema") != 1)
    {
        return MakeError("PKG0007", "unsupported toolchain.json schema in portable archive");
    }
    const auto* mode = k_Tc->StringAt("mode");
    if (!mode || *mode != "bundled")
    {
        return MakeError("PKG0007", "portable toolchain.json mode must be 'bundled'");
    }
    const auto* invObj = k_Tc->Get("inventory");
    if (!invObj || !invObj->IsObject())
    {
        return MakeError("PKG0007", "portable toolchain.json missing inventory object");
    }
    const auto* invPath = invObj->StringAt("path");
    const auto* invSha = invObj->StringAt("sha256");
    if (!invPath || *invPath != "host-files.json" || !invSha || !IsHex64(*invSha))
    {
        return MakeError("PKG0007", "portable toolchain.json has invalid inventory reference");
    }
    const auto k_ActualInvSha = FileSha256HexBounded(payload / "host-files.json", k_MaxPortableManifestBytes);
    if (!k_ActualInvSha)
    {
        return std::unexpected(k_ActualInvSha.error());
    }
    if (AsciiLower(*invSha) != *k_ActualInvSha)
    {
        return MakeError("PKG0007", "portable toolchain.json inventory.sha256 mismatch for host-files.json");
    }

    const auto* toolsObj = k_Tc->Get("tools");
    if (!toolsObj || !toolsObj->IsObject() || toolsObj->Members().empty())
    {
        return MakeError("PKG0007", "portable toolchain.json missing tools map");
    }
    for (const auto& [k_Role, k_Val] : toolsObj->Members())
    {
        if (!k_Val.IsString())
        {
            return MakeError("PKG0007", "portable toolchain.json tools." + k_Role + " must be a string");
        }
        const auto k_RelOk = ValidatePortableRelPath(k_Val.Text());
        if (!k_RelOk || k_RelOk->empty())
        {
            return MakeError("PKG0007", "portable toolchain.json invalid tool path for " + k_Role);
        }
        if (const auto k_Ok = RequireAsset(payload / *k_RelOk); !k_Ok)
        {
            return k_Ok;
        }
    }

    if (const auto* mandatory = k_Tc->Get("mandatoryFeatures"))
    {
        if (!mandatory->IsArray())
        {
            return MakeError("PKG0007", "portable toolchain.json mandatoryFeatures must be an array");
        }
        for (const auto& feat : mandatory->Items())
        {
            if (!feat.IsString())
            {
                return MakeError("PKG0007", "portable toolchain.json mandatoryFeatures entry must be a string");
            }
            const std::string& name = feat.Text();
            if (name != "native" && name != "c-import" && name != "c-source")
            {
                return MakeError("PKG0007", "unsupported mandatory feature in toolchain.json: " + Shown(name));
            }
        }
    }

    const auto* targetsArr = k_Tc->Get("targets");
    if (!targetsArr || !targetsArr->IsArray() || targetsArr->Items().empty())
    {
        return MakeError("PKG0007", "portable toolchain.json missing targets array");
    }
    for (const auto& item : targetsArr->Items())
    {
        if (!item.IsObject())
        {
            return MakeError("PKG0007", "portable toolchain.json target entry must be an object");
        }
        const auto* profile = item.StringAt("profile");
        const auto* manifestRel = item.StringAt("manifest");
        const auto* manifestSha = item.StringAt("sha256");
        if (!profile || profile->empty() || profile->find('/') != std::string::npos ||
            profile->find('\\') != std::string::npos || !ValidatePortableRelPath(*profile) || !manifestRel ||
            !manifestSha || !IsHex64(*manifestSha))
        {
            return MakeError("PKG0007", "portable toolchain.json contains invalid target entry");
        }
        const std::string k_SdkPrefix = "share/agni/targets/" + *profile + "/";
        const std::string k_ExpectedManifest = k_SdkPrefix + "target-sdk.json";
        if (*manifestRel != k_ExpectedManifest)
        {
            return MakeError("PKG0007", "portable toolchain.json target manifest path mismatch for " + *profile);
        }
        const auto k_ActualSdkSha = FileSha256HexBounded(payload / *manifestRel, k_MaxPortableManifestBytes);
        if (!k_ActualSdkSha)
        {
            return std::unexpected(k_ActualSdkSha.error());
        }
        if (AsciiLower(*manifestSha) != *k_ActualSdkSha)
        {
            return MakeError("PKG0007", "portable target-sdk.json sha256 mismatch for " + *profile);
        }
        const std::string k_SdkInvRel = k_SdkPrefix + "files.json";
        if (const auto k_Ok = RequireAsset(payload / k_SdkInvRel); !k_Ok)
        {
            return k_Ok;
        }
        const auto k_SdkInv = ParseStrictJsonFile(payload / k_SdkInvRel, k_MaxPortableManifestBytes);
        if (!k_SdkInv)
        {
            return std::unexpected(k_SdkInv.error());
        }
        const auto k_SdkSchema = k_SdkInv->IntegerAt("schema");
        if (!k_SdkSchema || (*k_SdkSchema != 1 && *k_SdkSchema != 2))
        {
            return MakeError("PKG0007", "unsupported files.json schema for target " + *profile);
        }
        const auto* sdkFiles = k_SdkInv->Get("files");
        if (!sdkFiles || !sdkFiles->IsArray())
        {
            return MakeError("PKG0007", "portable SDK files.json missing files array for " + *profile);
        }
        std::set<std::string> declaredSdk;
        for (const auto& sf : sdkFiles->Items())
        {
            if (!sf.IsObject())
            {
                return MakeError("PKG0007", "portable SDK files.json entry must be an object");
            }
            const auto* srel = sf.StringAt("path");
            const auto k_Ssize = sf.IntegerAt("size");
            const auto* ssha = sf.StringAt("sha256");
            if (!srel || !k_Ssize || *k_Ssize < 0 || !ssha || !IsHex64(*ssha))
            {
                return MakeError("PKG0007", "portable SDK files.json entry missing valid path/size/sha256");
            }
            const auto k_Snorm = ValidatePortableRelPath(*srel);
            if (!k_Snorm || k_Snorm->empty())
            {
                return MakeError("PKG0007", "portable SDK files.json invalid path: " + Shown(*srel));
            }
            const Fs::path k_Spath = payload / (k_SdkPrefix + *k_Snorm);
            if (!Fs::is_regular_file(Fs::symlink_status(k_Spath, ec)) || ec)
            {
                return MakeError("PKG0007", "portable SDK file missing on disk: " + *k_Snorm);
            }
            const auto k_ActualSize = Fs::file_size(k_Spath, ec);
            if (ec || k_ActualSize != static_cast<uintmax_t>(*k_Ssize))
            {
                return MakeError("PKG0007", "portable SDK file size mismatch: " + *k_Snorm);
            }
            const auto k_FileSha = FileSha256HexBounded(k_Spath, k_MaxPortableFileBytes);
            if (!k_FileSha || *k_FileSha != AsciiLower(*ssha))
            {
                return MakeError("PKG0007", "portable SDK file sha256 mismatch: " + *k_Snorm);
            }
            if (!declaredSdk.insert(*k_Snorm).second)
            {
                return MakeError("PKG0007", "duplicate path in portable SDK files.json: " + *k_Snorm);
            }
        }
        const Fs::path k_SdkDir = payload / k_SdkPrefix;
        for (Fs::recursive_directory_iterator it(k_SdkDir, ec), end; !ec && it != end; it.increment(ec))
        {
            const auto k_St = Fs::symlink_status(it->path(), ec);
            if (ec || k_St.type() == Fs::file_type::symlink)
            {
                return MakeError("PKG0007", "portable SDK contains forbidden symbolic link");
            }
            if (k_St.type() != Fs::file_type::regular)
            {
                continue;
            }
            const std::string k_Srel = it->path().lexically_relative(k_SdkDir).generic_string();
            if (k_Srel == "target-sdk.json" || k_Srel == "files.json")
            {
                continue;
            }
            if (!declaredSdk.contains(k_Srel))
            {
                return MakeError("PKG0007", "portable SDK contains unlisted file: " + k_Srel);
            }
        }
        if (ec)
        {
            return MakeError("PKG0007", "failed to scan portable SDK directory for " + *profile);
        }
    }

    // Validate host-files.json (schema 1) exact 1:1 coverage for all non-SDK host files.
    const auto k_Hf = ParseStrictJsonFile(payload / "host-files.json", k_MaxPortableManifestBytes);
    if (!k_Hf)
    {
        return std::unexpected(k_Hf.error());
    }
    if (k_Hf->IntegerAt("schema") != 1)
    {
        return MakeError("PKG0007", "unsupported host-files.json schema in portable archive");
    }
    const auto* filesArr = k_Hf->Get("files");
    if (!filesArr || !filesArr->IsArray())
    {
        return MakeError("PKG0007", "portable host-files.json missing files array");
    }
    std::set<std::string> declaredHost;
    std::string prevPath;
    for (const auto& entry : filesArr->Items())
    {
        if (!entry.IsObject())
        {
            return MakeError("PKG0007", "portable host-files.json entry must be an object");
        }
        const auto* rel = entry.StringAt("path");
        const auto k_Size = entry.IntegerAt("size");
        const auto* sha = entry.StringAt("sha256");
        if (!rel || !k_Size || *k_Size < 0 || !sha || !IsHex64(*sha))
        {
            return MakeError("PKG0007", "portable host-files.json entry missing valid path/size/sha256");
        }
        const auto k_Norm = ValidatePortableRelPath(*rel);
        if (!k_Norm || k_Norm->empty() || *k_Norm == "toolchain.json" || *k_Norm == "host-files.json" ||
            k_Norm->starts_with("share/agni/targets/"))
        {
            return MakeError("PKG0007", "portable host-files.json invalid or excluded path: " + Shown(*rel));
        }
        if (!prevPath.empty() && *k_Norm <= prevPath)
        {
            return MakeError("PKG0007", "portable host-files.json entries must be sorted and unique");
        }
        prevPath = *k_Norm;
        const Fs::path k_FilePath = payload / *k_Norm;
        if (!Fs::is_regular_file(Fs::symlink_status(k_FilePath, ec)) || ec)
        {
            return MakeError("PKG0007", "portable host-files.json lists missing file: " + *k_Norm);
        }
        const auto k_ActualSize = Fs::file_size(k_FilePath, ec);
        if (ec || k_ActualSize != static_cast<uintmax_t>(*k_Size))
        {
            return MakeError("PKG0007", "portable host-files.json size mismatch for " + *k_Norm);
        }
        const auto k_ActualSha = FileSha256HexBounded(k_FilePath, k_MaxPortableFileBytes);
        if (!k_ActualSha || *k_ActualSha != AsciiLower(*sha))
        {
            return MakeError("PKG0007", "portable host-files.json sha256 mismatch for " + *k_Norm);
        }
        declaredHost.insert(*k_Norm);
    }

    // Reject unlisted host files.
    for (Fs::recursive_directory_iterator it(payload, ec), end; !ec && it != end; it.increment(ec))
    {
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || k_St.type() == Fs::file_type::symlink)
        {
            return MakeError("PKG0007", "portable payload contains forbidden symbolic link");
        }
        if (k_St.type() != Fs::file_type::regular)
        {
            continue;
        }
        const std::string k_Rel = it->path().lexically_relative(payload).generic_string();
        if (k_Rel == "toolchain.json" || k_Rel == "host-files.json" || k_Rel.starts_with("share/agni/targets/"))
        {
            continue;
        }
        if (!declaredHost.contains(k_Rel))
        {
            return MakeError("PKG0007", "portable payload contains unlisted host file: " + k_Rel);
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "failed to verify portable payload inventory");
    }
    return {};
}

auto PortableActivationInstructions(const std::string& stagedExe, const std::string& currentRoot) -> std::string
{
    if (!stagedExe.empty())
    {
        return "Staged complete portable toolchain side-by-side. Activate by invoking '" + stagedExe +
               "' (or pointing PATH/editor settings at its bin directory). Previous installation at '" + currentRoot +
               "' was left untouched for rollback.";
    }
    return "Portable installations never upgrade in place. Download and verify the portable archive, extract it into "
           "a new sibling directory, or rerun with --stage-dir <new-sibling-dir> to stage side-by-side. Previous "
           "installation at '" +
           currentRoot + "' remains untouched.";
}

auto UpgradeScratchParent() -> Fs::path
{
    if (const auto k_Root = TryGitCacheRoot())
    {
        return k_Root->parent_path() / "upgrade-tmp";
    }
    std::error_code ec;
    auto const k_SysTmp = Fs::temp_directory_path(ec);
    if (!ec && !k_SysTmp.empty())
    {
        return k_SysTmp / "agni-upgrade-tmp";
    }
    auto const k_Cwd = Fs::current_path(ec);
    return (ec ? Fs::path(".") : k_Cwd) / ".agni-upgrade-tmp";
}

struct TempDirGuard
{
    Fs::path m_Dir;
    explicit TempDirGuard(Fs::path path) : m_Dir(std::move(path))
    {
    }
    static auto Create(const Fs::path& parent, std::string_view tag) -> std::expected<TempDirGuard, Error>
    {
        std::error_code ec;
        Fs::create_directories(parent, ec);
        for (int attempt = 0; attempt < 32; ++attempt)
        {
            Fs::path cand = parent / (std::string(tag) + "-" + std::to_string(NextNonce()));
            if (Fs::create_directory(cand, ec) && !ec)
            {
                return TempDirGuard(std::move(cand));
            }
        }
        return MakeError("PKG0002", "cannot allocate temporary directory under " + parent.string());
    }
    TempDirGuard(TempDirGuard&& other) noexcept : m_Dir(std::exchange(other.m_Dir, {}))
    {
    }
    auto operator=(TempDirGuard&& other) noexcept -> TempDirGuard&
    {
        if (this != &other)
        {
            if (!m_Dir.empty())
            {
                std::error_code ec;
                Fs::remove_all(m_Dir, ec);
            }
            m_Dir = std::exchange(other.m_Dir, {});
        }
        return *this;
    }
    ~TempDirGuard()
    {
        if (!m_Dir.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Dir, ec);
        }
    }
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
};

auto FindProgram(const char* agniEnvSuffix, const char* exeName, const char* winSys32Name, const char* missingMsg)
    -> std::expected<std::string, Error>
{
    if (const auto k_Chosen = AbsAgniEnvPath(agniEnvSuffix))
    {
        return k_Chosen->string();
    }
#ifdef _WIN32
    constexpr char k_Sep = ';';
#else
    constexpr char k_Sep = ':';
#endif
    const auto k_PathEnv = TryEnvironmentValue("PATH").value_or(std::nullopt).value_or(std::string{});
    for (size_t start = 0; start <= k_PathEnv.size();)
    {
        auto end = k_PathEnv.find(k_Sep, start);
        if (end == std::string::npos)
        {
            end = k_PathEnv.size();
        }
        const auto k_Dir = k_PathEnv.substr(start, end - start);
        start = end + 1;
        if (k_Dir.empty())
        {
            continue;
        }
        std::error_code ec;
        const auto k_Cand = Fs::path(k_Dir) / exeName;
        if (k_Cand.is_absolute() && Fs::is_regular_file(k_Cand, ec))
        {
            return k_Cand.string();
        }
    }
#ifdef _WIN32
    if (winSys32Name != nullptr)
    {
        if (const auto k_Sys = AbsEnvPath("SystemRoot"))
        {
            std::error_code ec;
            const auto k_SysExe = *k_Sys / "System32" / winSys32Name;
            if (Fs::is_regular_file(k_SysExe, ec))
            {
                return k_SysExe.string();
            }
        }
    }
#else
    (void)winSys32Name;
#endif
    return MakeError("PKG0002", missingMsg);
}

auto FindCurlProgram() -> std::expected<std::string, Error>
{
    if (const auto k_Legacy = AbsEnvPath("CRUX_CURL"); !AbsAgniEnvPath("CURL") && k_Legacy)
    {
        return k_Legacy->string();
    }
#ifdef _WIN32
    return FindProgram("CURL", "curl.exe", "curl.exe", "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#else
    return FindProgram("CURL", "curl", nullptr, "upgrade requires `curl` on PATH (or an absolute AGNI_CURL)");
#endif
}

auto FindTarProgram() -> std::expected<std::string, Error>
{
#ifdef _WIN32
    return FindProgram("TAR", "tar.exe", "tar.exe", "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#else
    return FindProgram("TAR", "tar", nullptr, "upgrade requires `tar` on PATH (or an absolute AGNI_TAR)");
#endif
}

auto EscapeCurlCfg(std::string_view value) -> std::expected<std::string, Error>
{
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (char const k_C : value)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B < 0x20 || k_B == 0x7f)
        {
            return MakeError("PKG0001", "upgrade URL/header contains illegal control characters");
        }
        if (k_C == '\\' || k_C == '"')
        {
            out.push_back('\\');
        }
        out.push_back(k_C);
    }
    out.push_back('"');
    return out;
}

struct DownloadResponse
{
    int m_Status = 0;
    Fs::path m_FilePath;
    std::map<std::string, std::string> m_Headers;
};

auto CurrentEpochSeconds() -> int64_t
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(k_Now).count();
}

auto IsRetryableHttpStatus(int status) -> bool
{
    return status == 429 || status == 502 || status == 503 || status == 504;
}

auto ComputeUpgradeBackoffMs(int retryIndex) -> int64_t
{
    const int64_t k_Jitter = static_cast<int64_t>(NextNonce() % 101U);
    const unsigned k_Shift = static_cast<unsigned>(std::clamp(retryIndex - 1, 0, 4));
    return static_cast<int64_t>(static_cast<uint64_t>(k_BaseUpgradeBackoffMs) << k_Shift) + k_Jitter;
}

auto IsGithubApiUrl(std::string_view url) -> bool
{
    if (!url.starts_with("https://"))
    {
        return false;
    }
    const std::string_view k_Rest = url.substr(8);
    const auto k_Slash = k_Rest.find('/');
    const std::string_view k_Host = k_Slash == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_Slash);
    return AsciiLower(k_Host) == "api.github.com";
}

auto UpgradeHeaderValueCI(const std::map<std::string, std::string>& headers, std::string_view lowerName)
    -> std::optional<std::string_view>
{
    if (const auto k_It = headers.find(std::string(lowerName)); k_It != headers.end())
    {
        return k_It->second;
    }
    for (const auto& [k_K, k_V] : headers)
    {
        if (AsciiLower(k_K) == lowerName)
        {
            return k_V;
        }
    }
    return std::nullopt;
}

auto ParseHeaderDumpFile(const Fs::path& hdrPath) -> std::map<std::string, std::string>
{
    std::map<std::string, std::string> out;
    std::ifstream hf(hdrPath, std::ios::binary);
    std::string line;
    while (std::getline(hf, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.starts_with("HTTP/"))
        {
            out.clear();
            continue;
        }
        const auto k_Colon = line.find(':');
        if (k_Colon != std::string::npos)
        {
            std::string key = AsciiLower(TrimCopy(std::string_view(line).substr(0, k_Colon)));
            std::string val = TrimCopy(std::string_view(line).substr(k_Colon + 1));
            if (key == "cache-control")
            {
                const auto k_It = out.find(key);
                if (k_It != out.end() && !k_It->second.empty())
                {
                    k_It->second += ", ";
                    k_It->second += val;
                    continue;
                }
            }
            out[std::move(key)] = std::move(val);
        }
    }
    return out;
}

auto HttpGetToFileCurl(const std::string& url, const Fs::path& outPath, const Fs::path& hdrPath,
                       const std::vector<std::pair<std::string, std::string>>& headers, size_t maxBytes,
                       bool allowLoopbackHttp) -> std::expected<DownloadResponse, Error>
{
    const auto k_CurlExe = FindCurlProgram();
    if (!k_CurlExe)
    {
        return std::unexpected(k_CurlExe.error());
    }

    const auto k_EscUrl = EscapeCurlCfg(url);
    const auto k_EscHdr = EscapeCurlCfg(hdrPath.string());
    const auto k_EscOut = EscapeCurlCfg(outPath.string());
    if (!k_EscUrl)
    {
        return std::unexpected(k_EscUrl.error());
    }
    if (!k_EscHdr)
    {
        return std::unexpected(k_EscHdr.error());
    }
    if (!k_EscOut)
    {
        return std::unexpected(k_EscOut.error());
    }

    std::string cfg;
    cfg += "url = " + *k_EscUrl + "\n";
    cfg += "request = \"GET\"\n";
    cfg += "silent\nshow-error\nlocation\ncompressed\n";
    cfg += "connect-timeout = 15\n";
    cfg += "max-time = 300\n";
    cfg += "max-redirs = 10\n";
    if (allowLoopbackHttp)
    {
        cfg += "proto = \"=http,https\"\n";
        cfg += "proto-redir = \"=http,https\"\n";
    }
    else
    {
        cfg += "proto = \"=https\"\n";
        cfg += "proto-redir = \"=https\"\n";
    }
    cfg += "max-filesize = " + std::to_string(maxBytes) + "\n";
    cfg += "dump-header = " + *k_EscHdr + "\n";
    cfg += "output = " + *k_EscOut + "\n";
    cfg += "write-out = \"%{http_code}\"\n";
    for (const auto& [k_K, k_V] : headers)
    {
        std::string hdrLine = k_K;
        hdrLine += ": ";
        hdrLine += k_V;
        const auto k_EscLine = EscapeCurlCfg(hdrLine);
        if (!k_EscLine)
        {
            return std::unexpected(k_EscLine.error());
        }
        cfg += "header = ";
        cfg += *k_EscLine;
        cfg += '\n';
    }

    static const std::vector<std::string> k_StripEnv = {"AGNI_REGISTRY_TOKEN"};
    const auto k_Res = TryCaptureProcess({*k_CurlExe, "--config", "-"}, size_t{64} * 1024, false,
                                         k_UpgradeHttpTimeoutMs, &cfg, &k_StripEnv);
    if (!k_Res)
    {
        return MakeError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res.error()));
    }
    if (k_Res->m_ExitCode != 0)
    {
        return MakeError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res->m_Err));
    }

    DownloadResponse resp;
    resp.m_FilePath = outPath;
    const std::string k_CodeStr = TrimCopy(k_Res->m_Out);
    if (!k_CodeStr.empty())
    {
        int parsed = 0;
        const auto k_Fc = std::from_chars(k_CodeStr.data(), k_CodeStr.data() + k_CodeStr.size(), parsed);
        resp.m_Status = (k_Fc.ec == std::errc() && k_Fc.ptr == k_CodeStr.data() + k_CodeStr.size()) ? parsed : 0;
    }
    resp.m_Headers = ParseHeaderDumpFile(hdrPath);
    std::error_code ec;
    if (Fs::is_regular_file(outPath, ec))
    {
        const auto k_Sz = Fs::file_size(outPath, ec);
        if (ec || k_Sz > maxBytes)
        {
            return MakeError("PKG0007", "downloaded response exceeds size limit for " + Shown(url));
        }
    }
    return resp;
}

auto HttpGetToFile(const std::string& url, const Fs::path& outPath, const Fs::path& hdrPath,
                   const std::vector<std::pair<std::string, std::string>>& headers, size_t maxBytes,
                   bool allowLoopbackHttp) -> std::expected<DownloadResponse, Error>
{
    if (!ValidUpgradeUrl(url, allowLoopbackHttp))
    {
        return MakeError("PKG0001", "invalid or insecure upgrade URL: " + Shown(url));
    }
    const bool k_UseSubprocess =
        RegistryInternal::HasExplicitCurlOverride() || !RegistryInternal::NativeHttpAvailable();

    for (int attempt = 0; attempt < k_MaxUpgradeHttpAttempts; ++attempt)
    {
        std::expected<DownloadResponse, Error> res;
        bool transient = false;
        if (!k_UseSubprocess)
        {
            RegistryInternal::NativeHttpRequest nreq;
            nreq.m_Method = "GET";
            nreq.m_Url = url;
            nreq.m_Headers = headers;
            nreq.m_MaxDownloadBytes = maxBytes;
            nreq.m_ConnectTimeoutMs = 15 * 1000;
            nreq.m_TotalTimeoutMs = k_UpgradeHttpTimeoutMs;
            nreq.m_MaxRedirects = 10;
            nreq.m_AllowHttpLoopback = allowLoopbackHttp;
            nreq.m_FollowRedirects = true;
            nreq.m_OutputPath = outPath;
            auto nres = RegistryInternal::NativeHttpPerform(nreq, &transient);
            if (!nres)
            {
                res = std::unexpected(nres.error());
            }
            else
            {
                DownloadResponse mapped;
                mapped.m_Status = nres->m_Status;
                mapped.m_FilePath = outPath;
                mapped.m_Headers = std::move(nres->m_Headers);
                res = std::move(mapped);
            }
        }
        else
        {
            res = HttpGetToFileCurl(url, outPath, hdrPath, headers, maxBytes, allowLoopbackHttp);
        }

        if (!res)
        {
            if (transient && res.error().m_Code == "PKG0002" && attempt + 1 < k_MaxUpgradeHttpAttempts)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(ComputeUpgradeBackoffMs(attempt + 1)));
                continue;
            }
            return res;
        }
        if (IsRetryableHttpStatus(res->m_Status) && attempt + 1 < k_MaxUpgradeHttpAttempts)
        {
            int64_t waitMs = ComputeUpgradeBackoffMs(attempt + 1);
            if (const auto k_RetryAfter = RegistryInternal::ParseRetryAfterSeconds(res->m_Headers))
            {
                if (*k_RetryAfter > k_MaxUpgradeRetryAfterSecs)
                {
                    return res;
                }
                waitMs = *k_RetryAfter * 1000;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            continue;
        }
        return res;
    }
    return MakeError("PKG0002", "HTTP request exhausted retries for " + Shown(url));
}

auto UpgradeCacheDir() -> Fs::path
{
    return UpgradeScratchParent().parent_path() / "upgrade";
}

struct UpgradeMetaCache
{
    bool m_HasMeta = false;
    int64_t m_FetchedAt = 0;
    int64_t m_MaxAge = 0;
    std::string m_Etag;
};

auto IsValidHeaderEtag(std::string_view etag) -> bool
{
    return !etag.empty() && std::all_of(etag.begin(), etag.end(),
                                        [](char c)
                                        {
                                            const auto k_B = static_cast<unsigned char>(c);
                                            return k_B >= 0x20 && k_B <= 0x7e;
                                        });
}

auto ReadUpgradeMeta(const Fs::path& metaPath) -> UpgradeMetaCache
{
    UpgradeMetaCache meta;
    std::error_code ec;
    if (!Fs::is_regular_file(metaPath, ec))
    {
        return meta;
    }
    const std::ifstream k_F(metaPath, std::ios::binary);
    if (!k_F)
    {
        return meta;
    }
    std::ostringstream ss;
    ss << k_F.rdbuf();
    auto parsed = Agni::Protocol::TryParseJson(ss.str());
    if (!parsed.m_Value || !parsed.m_Value->IsObject())
    {
        return meta;
    }
    const auto& j = *parsed.m_Value;
    if (const auto k_Fa = j.IntegerAt("fetched_at"); k_Fa && *k_Fa >= 0)
    {
        meta.m_FetchedAt = *k_Fa;
        meta.m_HasMeta = true;
    }
    if (const auto k_Ma = j.IntegerAt("max_age"))
    {
        meta.m_MaxAge = std::clamp<int64_t>(*k_Ma, 0, k_MaxUpgradeMetaMaxAgeSecs);
    }
    if (const auto* et = j.StringAt("etag"); et && IsValidHeaderEtag(*et))
    {
        meta.m_Etag = *et;
    }
    return meta;
}

void WriteUpgradeMeta(const Fs::path& metaPath, int64_t fetchedAt, int64_t maxAge, const std::string& etag)
{
    auto obj = Agni::Protocol::Json::Object();
    obj.Set("fetched_at", Agni::Protocol::Json::Number(std::max<int64_t>(0, fetchedAt)));
    obj.Set("max_age", Agni::Protocol::Json::Number(std::clamp<int64_t>(maxAge, 0, k_MaxUpgradeMetaMaxAgeSecs)));
    obj.Set("etag", Agni::Protocol::Json::String(IsValidHeaderEtag(etag) ? etag : std::string{}));
    if (!RegistryInternal::AtomicWriteText(metaPath, obj.Dump(), false))
    {
    }
}

auto ReadFileBounded(const Fs::path& path, size_t maxBytes) -> std::expected<std::string, Error>;

auto FetchReleaseJsonCached(const std::string& url, const Fs::path& jsonPath, const Fs::path& hdrPath,
                            const std::vector<std::pair<std::string, std::string>>& baseHeaders, size_t maxBytes,
                            bool allowLoopbackHttp) -> std::expected<DownloadResponse, Error>
{
    const Fs::path k_CacheDir = UpgradeCacheDir();
    const std::string k_Key = Agni::Sha256Hex(url).substr(0, 24);
    const Fs::path k_CachedJson = k_CacheDir / (k_Key + ".json");
    const Fs::path k_CachedMeta = k_CacheDir / (k_Key + ".meta");

    std::optional<std::string> cachedBody;
    std::error_code ec;
    if (Fs::is_regular_file(k_CachedJson, ec))
    {
        if (auto body = ReadFileBounded(k_CachedJson, maxBytes); body && !body->empty())
        {
            auto parsed = Agni::Protocol::TryParseJson(*body);
            if (parsed.m_Value && parsed.m_Value->IsObject())
            {
                cachedBody = std::move(*body);
            }
        }
    }
    const UpgradeMetaCache k_Meta = ReadUpgradeMeta(k_CachedMeta);
    const int64_t k_Now = CurrentEpochSeconds();
    const bool k_CacheFresh = cachedBody && k_Meta.m_HasMeta && k_Meta.m_FetchedAt >= 0 && k_Meta.m_MaxAge > 0 &&
                              k_Now >= k_Meta.m_FetchedAt && (k_Now - k_Meta.m_FetchedAt) < k_Meta.m_MaxAge;
    if (k_CacheFresh)
    {
        if (auto wrote = RegistryInternal::AtomicWriteText(jsonPath, *cachedBody, false); !wrote)
        {
            return std::unexpected(wrote.error());
        }
        DownloadResponse resp;
        resp.m_Status = 200;
        resp.m_FilePath = jsonPath;
        return resp;
    }

    std::vector<std::pair<std::string, std::string>> reqHeaders = baseHeaders;
    if (cachedBody && IsValidHeaderEtag(k_Meta.m_Etag))
    {
        reqHeaders.emplace_back("If-None-Match", k_Meta.m_Etag);
    }
    auto resp = HttpGetToFile(url, jsonPath, hdrPath, reqHeaders, maxBytes, allowLoopbackHttp);
    if (!resp)
    {
        return resp;
    }
    if (resp->m_Status == 304 && cachedBody)
    {
        const int64_t k_NewMaxAge =
            std::clamp<int64_t>(RegistryInternal::ParseCacheControlMaxAge(resp->m_Headers).value_or(k_Meta.m_MaxAge), 0,
                                k_MaxUpgradeMetaMaxAgeSecs);
        std::string newEtag = k_Meta.m_Etag;
        if (const auto k_Et = UpgradeHeaderValueCI(resp->m_Headers, "etag"); k_Et && IsValidHeaderEtag(*k_Et))
        {
            newEtag = std::string(*k_Et);
        }
        WriteUpgradeMeta(k_CachedMeta, k_Now, k_NewMaxAge, newEtag);
        if (auto wrote = RegistryInternal::AtomicWriteText(jsonPath, *cachedBody, false); !wrote)
        {
            return std::unexpected(wrote.error());
        }
        resp->m_Status = 200;
        return resp;
    }
    if (resp->m_Status == 200)
    {
        if (auto freshBody = ReadFileBounded(jsonPath, maxBytes); freshBody && !freshBody->empty())
        {
            auto parsed = Agni::Protocol::TryParseJson(*freshBody);
            if (parsed.m_Value && parsed.m_Value->IsObject())
            {
                const int64_t k_NewMaxAge =
                    std::clamp<int64_t>(RegistryInternal::ParseCacheControlMaxAge(resp->m_Headers).value_or(0), 0,
                                        k_MaxUpgradeMetaMaxAgeSecs);
                std::string newEtag;
                if (const auto k_Et = UpgradeHeaderValueCI(resp->m_Headers, "etag"); k_Et && IsValidHeaderEtag(*k_Et))
                {
                    newEtag = std::string(*k_Et);
                }
                if (k_NewMaxAge > 0 || !newEtag.empty())
                {
                    if (RegistryInternal::AtomicWriteText(k_CachedJson, *freshBody, false))
                    {
                        WriteUpgradeMeta(k_CachedMeta, k_Now, k_NewMaxAge, newEtag);
                    }
                }
            }
        }
    }
    return resp;
}

auto ReadFileBounded(const Fs::path& path, size_t maxBytes) -> std::expected<std::string, Error>
{
    std::error_code ec;
    const auto k_Sz = Fs::file_size(path, ec);
    if (ec || k_Sz > maxBytes)
    {
        return MakeError("PKG0007", "file exceeds size limit or cannot be read: " + path.string());
    }
    std::string out(static_cast<size_t>(k_Sz), '\0');
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return MakeError("PKG0002", "cannot open file: " + path.string());
    }
    if (k_Sz > 0)
    {
        in.read(out.data(), static_cast<std::streamsize>(k_Sz));
        if (!in)
        {
            return MakeError("PKG0002", "cannot read file: " + path.string());
        }
    }
    return out;
}

auto BodyErrorHint(const Fs::path& bodyPath) -> std::string
{
    std::error_code ec;
    if (!Fs::is_regular_file(bodyPath, ec))
    {
        return {};
    }
    const auto k_Sz = Fs::file_size(bodyPath, ec);
    if (ec || k_Sz == 0)
    {
        return {};
    }
    const size_t k_N = static_cast<size_t>(std::min<uintmax_t>(k_Sz, 4096));
    std::string text(k_N, '\0');
    std::ifstream in(bodyPath, std::ios::binary);
    if (!in)
    {
        return {};
    }
    in.read(text.data(), static_cast<std::streamsize>(k_N));
    text.resize(static_cast<size_t>(in.gcount()));
    auto parsed = Agni::Protocol::TryParseJson(text);
    if (!parsed.m_Value)
    {
        return Shown(text);
    }
    const auto& j = *parsed.m_Value;
    if (j.IsObject())
    {
        if (const auto* m = j.StringAt("message"); m && !m->empty())
        {
            return Shown(*m);
        }
        if (const auto* e = j.StringAt("error"); e && !e->empty())
        {
            return Shown(*e);
        }
    }
    return Shown(text);
}

auto FindSha256InSums(std::string_view sumsText, std::string_view targetFilename) -> std::optional<std::string>
{
    size_t pos = 0;
    while (pos <= sumsText.size())
    {
        size_t end = sumsText.find('\n', pos);
        if (end == std::string_view::npos)
        {
            end = sumsText.size();
        }
        const std::string k_Line = TrimCopy(sumsText.substr(pos, end - pos));
        pos = end + 1;
        if (k_Line.empty() || k_Line.front() == '#')
        {
            continue;
        }
        if (k_Line.size() < 66)
        {
            continue;
        }
        const std::string_view k_Digest = std::string_view(k_Line).substr(0, 64);
        if (!IsHex64(k_Digest))
        {
            continue;
        }
        size_t p = 64;
        if (k_Line[p] != ' ' && k_Line[p] != '\t')
        {
            continue;
        }
        while (p < k_Line.size() && (k_Line[p] == ' ' || k_Line[p] == '\t'))
        {
            ++p;
        }
        if (p < k_Line.size() && k_Line[p] == '*')
        {
            ++p;
        }
        std::string_view fname = std::string_view(k_Line).substr(p);
        if (fname.starts_with("./"))
        {
            fname.remove_prefix(2);
        }
        if (fname == targetFilename)
        {
            return AsciiLower(k_Digest);
        }
    }
    return std::nullopt;
}

auto ValidateArchiveEntryPath(std::string_view raw) -> std::expected<void, Error>
{
    std::string_view s = raw;
    if (!s.empty() && s.back() == '\r')
    {
        s.remove_suffix(1);
    }
    if (s.empty())
    {
        return {};
    }
    while (s.ends_with('/'))
    {
        s.remove_suffix(1);
    }
    if (s.empty() || s == ".")
    {
        return {};
    }
    if (s.starts_with("./"))
    {
        s.remove_prefix(2);
    }
    if (s.empty())
    {
        return {};
    }
    if (s.front() == '/' || s.front() == '\\')
    {
        return MakeError("PKG0007", "archive entry path escapes root: " + Shown(raw));
    }
    if (s.find('\\') != std::string_view::npos || s.find(':') != std::string_view::npos)
    {
        return MakeError("PKG0007", "archive entry path contains forbidden characters: " + Shown(raw));
    }
    for (size_t start = 0; start <= s.size();)
    {
        size_t end = s.find('/', start);
        if (end == std::string_view::npos)
        {
            end = s.size();
        }
        const std::string_view k_Seg = s.substr(start, end - start);
        if (k_Seg == "..")
        {
            return MakeError("PKG0007", "archive entry path contains '..': " + Shown(raw));
        }
        if (end == s.size())
        {
            break;
        }
        start = end + 1;
    }
    return {};
}

auto ExtractArchiveChecked(const Fs::path& archivePath, const Fs::path& extractDir) -> std::expected<void, Error>
{
    const auto k_TarExe = FindTarProgram();
    if (!k_TarExe)
    {
        return std::unexpected(k_TarExe.error());
    }
#ifdef _WIN32
    const char* listFlag = "-tf";
    const char* verboseFlag = "-tvf";
    const char* extractFlag = "-xf";
#else
    const char* listFlag = "-tzf";
    const char* verboseFlag = "-tvzf";
    const char* extractFlag = "-xzf";
#endif

    // 1. Validate all entry paths before extraction.
    const auto k_ListRes = TryCaptureProcess({*k_TarExe, listFlag, Agni::PathToUtf8(archivePath)},
                                             size_t{8} * 1024 * 1024, false, k_UpgradeHttpTimeoutMs);
    if (!k_ListRes)
    {
        return MakeError("PKG0007", "cannot inspect release archive: " + Shown(k_ListRes.error()));
    }
    if (k_ListRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "cannot inspect release archive: " + Shown(k_ListRes->m_Err));
    }
    size_t entryCount = 0;
    {
        std::istringstream iss(k_ListRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (++entryCount > k_MaxArchiveEntries)
            {
                return MakeError("PKG0007", "release archive exceeds maximum entry count");
            }
            if (const auto k_Ok = ValidateArchiveEntryPath(line); !k_Ok)
            {
                return k_Ok;
            }
        }
    }

    // 2. Reject symlinks / hardlinks / special files before extracting.
    const auto k_VlistRes = TryCaptureProcess({*k_TarExe, verboseFlag, Agni::PathToUtf8(archivePath)},
                                              size_t{16} * 1024 * 1024, false, k_UpgradeHttpTimeoutMs);
    if (!k_VlistRes)
    {
        return MakeError("PKG0007", "cannot inspect release archive metadata: " + Shown(k_VlistRes.error()));
    }
    if (k_VlistRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "cannot inspect release archive metadata: " + Shown(k_VlistRes->m_Err));
    }
    {
        std::istringstream iss(k_VlistRes->m_Out);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.empty() || line == "\r")
            {
                continue;
            }
            if (line.front() != '-' && line.front() != 'd')
            {
                return MakeError("PKG0007", "release archive contains unsupported non-file entry");
            }
        }
    }

    // 3. Extract into isolated temporary directory.
    std::error_code ec;
    Fs::create_directories(extractDir, ec);
    if (ec)
    {
        return MakeError("PKG0002", "cannot create extraction directory " + extractDir.string());
    }
    const auto k_ExtRes = TryCaptureProcess({*k_TarExe, extractFlag, archivePath.string(), "-C", extractDir.string()},
                                            size_t{1024} * 1024, false, k_UpgradeHttpTimeoutMs);
    if (!k_ExtRes)
    {
        return MakeError("PKG0007", "failed to extract release archive: " + Shown(k_ExtRes.error()));
    }
    if (k_ExtRes->m_ExitCode != 0)
    {
        return MakeError("PKG0007", "failed to extract release archive: " + Shown(k_ExtRes->m_Err));
    }

    // 4. Verify no symlinks landed in extract_dir.
    for (Fs::recursive_directory_iterator it(extractDir, Fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec))
    {
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || k_St.type() == Fs::file_type::symlink)
        {
            return MakeError("PKG0007", "extracted archive contains forbidden symbolic link");
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "failed to scan extracted archive tree");
    }
    return {};
}

auto LocatePayloadRoot(const Fs::path& extractDir) -> std::expected<Fs::path, Error>
{
    std::error_code ec;
    if (Fs::is_directory(extractDir / "bin", ec))
    {
        return extractDir;
    }
    std::vector<Fs::path> dirs;
    size_t files = 0;
    for (Fs::directory_iterator it(extractDir, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (it->is_directory(entryEc))
        {
            dirs.push_back(it->path());
        }
        else
        {
            ++files;
        }
    }
    if (files == 0 && dirs.size() == 1 && Fs::is_directory(dirs[0] / "bin", ec))
    {
        return dirs[0];
    }
    return MakeError("PKG0007", "release archive does not contain expected bin/ directory");
}

auto CopyFileWithPerms(const Fs::path& src, const Fs::path& dst) -> std::expected<void, Error>
{
    std::error_code ec;
    Fs::copy_file(src, dst, Fs::copy_options::none, ec);
    if (ec)
    {
        return MakeError("PKG0003", "cannot stage file " + dst.string() + ": " + ec.message());
    }
#ifndef _WIN32
    const auto k_St = Fs::status(src, ec);
    if (!ec)
    {
        Fs::permissions(dst, k_St.permissions(), Fs::perm_options::replace, ec);
    }
#endif
    return {};
}

auto CopyDirRecursive(const Fs::path& srcDir, const Fs::path& dstDir) -> std::expected<void, Error>
{
    std::error_code ec;
    Fs::create_directories(dstDir, ec);
    if (ec)
    {
        return MakeError("PKG0003", "cannot create directory " + dstDir.string() + ": " + ec.message());
    }
    for (Fs::recursive_directory_iterator it(srcDir, ec), end; !ec && it != end; it.increment(ec))
    {
        const auto k_Rel = it->path().lexically_relative(srcDir);
        const Fs::path k_Target = dstDir / k_Rel;
        const auto k_St = Fs::symlink_status(it->path(), ec);
        if (ec || k_St.type() == Fs::file_type::symlink)
        {
            return MakeError("PKG0007", "refusing symbolic link in upgrade payload: " + k_Rel.string());
        }
        if (k_St.type() == Fs::file_type::directory)
        {
            Fs::create_directories(k_Target, ec);
            if (ec)
            {
                return MakeError("PKG0003", "cannot create directory " + k_Target.string());
            }
        }
        else if (k_St.type() == Fs::file_type::regular)
        {
            Fs::create_directories(k_Target.parent_path(), ec);
            if (ec)
            {
                return MakeError("PKG0003", "cannot create parent directory for " + k_Target.string());
            }
            if (const auto k_Ok = CopyFileWithPerms(it->path(), k_Target); !k_Ok)
            {
                return k_Ok;
            }
        }
        else
        {
            return MakeError("PKG0007", "unexpected upgrade entry: " + k_Rel.string());
        }
    }
    if (ec)
    {
        return MakeError("PKG0003", "cannot iterate directory " + srcDir.string() + ": " + ec.message());
    }
    return {};
}

// Validate the extracted package before touching the installation. The release producer
// checks exact source and archive bytes. The updater also needs a complete runnable layout.
auto RequireAsset(const Fs::path& path) -> std::expected<void, Error>
{
    std::error_code ec;
    if (!Fs::is_regular_file(Fs::symlink_status(path, ec)) || Fs::file_size(path, ec) == 0 || ec)
    {
        return MakeError("PKG0007", "missing or empty release file: " + path.string());
    }
    return {};
}

auto CheckPayload(const Fs::path& payload, const Fs::path& tool) -> std::expected<void, Error>
{
    const auto k_Bin = payload / "bin";
    if (const auto k_Ok = RequireAsset(k_Bin / tool); !k_Ok)
    {
        return k_Ok;
    }
    std::error_code ec;
    for (Fs::directory_iterator it(k_Bin, ec), end; it != end; it.increment(ec))
    {
        if (ec)
        {
            return MakeError("PKG0007", "cannot inspect release bin directory: " + ec.message());
        }
        if (it->path().filename() != tool)
        {
            return MakeError("PKG0007", "unexpected release bin entry: " + it->path().filename().string());
        }
    }
    if (ec)
    {
        return MakeError("PKG0007", "cannot inspect release bin directory: " + ec.message());
    }
    if (Fs::exists(payload / "stdlib", ec))
    {
        return MakeError("PKG0007", "expected the standard library under share/agni/stdlib");
    }
    for (const char* name :
         {"share/agni/stdlib/std/math.agni", "share/agni/debug/agni.natvis", "share/agni/debug/agni_lldb.py",
          "share/agni/debug/agni_gdb.py", "share/licenses/agni/tomlplusplus/LICENSE",
          "share/licenses/agni/tomlplusplus/NOTICE.md", "share/licenses/agni/LICENSE-LLVM.txt",
          "share/licenses/agni/LICENSE-compiler-rt.txt", "share/licenses/agni/LICENSE-llvm-libc.txt",
          "share/licenses/agni/LICENSE-CORE-MATH.txt", "share/licenses/agni/LICENSE-BLAKE3.txt"})
    {
        if (const auto k_Ok = RequireAsset(payload / name); !k_Ok)
        {
            return k_Ok;
        }
    }
    // Same required set as scripts/stage_vendors.py. Read DEPS and ARCHIVES with the
    // actual linker rules, always from this payload, even with a development stage set.
    const auto k_Vendor = payload / "lib/agni/vendor";
    const auto k_Inputs = Agni::VendorLinkInputs(
        {"argon2", "aws-lc", "blake3", "c-ares", "llhttp", "lz4", "nghttp2", "ngtcp2", "sqlite", "zlib-ng", "zstd"},
        k_Vendor);
    if (!k_Inputs.m_Error.empty())
    {
        return MakeError("PKG0007", "incomplete release vendor data: " + k_Inputs.m_Error);
    }
    for (const auto& name : k_Inputs.m_Libs)
    {
        if (const auto k_Ok = RequireAsset(k_Vendor / name / "NOTICE.txt"); !k_Ok)
        {
            return k_Ok;
        }
    }
    for (const auto& archive : k_Inputs.m_Archives)
    {
        if (const auto k_Ok = RequireAsset(archive); !k_Ok)
        {
            return k_Ok;
        }
    }
    return {};
}

// Check each parent before inspecting its children. The installation may share a prefix
// with unrelated programs, including a user-owned bin directory.
auto InstalledEntry(const Fs::path& prefix, const Fs::path& relative, Fs::file_type expected)
    -> std::expected<bool, Error>
{
    auto path = prefix;
    for (const auto& part : relative)
    {
        path /= part;
        std::error_code ec;
        const auto k_Type = Fs::symlink_status(path, ec).type();
        if (k_Type == Fs::file_type::not_found && (!ec || ec == std::errc::no_such_file_or_directory))
        {
            return false;
        }
        const auto k_Wanted = path == prefix / relative ? expected : Fs::file_type::directory;
        if (ec || k_Type != k_Wanted)
        {
            return MakeError("PKG0003", "unexpected install path: " + path.string());
        }
#ifdef _WIN32
        const auto k_Attributes = GetFileAttributesW(path.c_str());
        if (k_Attributes == INVALID_FILE_ATTRIBUTES || (k_Attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            return MakeError("PKG0003", "refusing linked or inaccessible install path: " + path.string());
        }
#endif
    }
    return true;
}

auto MoveUpgradeFile(const Fs::path& from, const Fs::path& to) -> std::error_code
{
    std::error_code ec;
    Fs::rename(from, to, ec);
#ifdef _WIN32
    for (int n = 0; ec == std::errc::permission_denied && n < 15; ++n)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Fs::rename(from, to, ec);
    }
#endif
    return ec;
}

struct UpgradeUnit
{
    Fs::path m_Current, m_Staged, m_Saved;
    bool m_Existing;
    bool m_Moved = false;
    bool m_Placed = false;
};

auto InstallPayload(const Fs::path& payload, const Fs::path& prefix, const Fs::path& self) -> std::expected<void, Error>
{
#ifdef _WIN32
    constexpr auto k_Suffix = ".exe";
#else
    constexpr auto k_Suffix = "";
#endif
    const Fs::path k_Tool = std::string(Agni::k_ToolName) + k_Suffix;
    const auto k_Executable = Fs::path("bin") / k_Tool;
    if (const auto k_Ok = CheckPayload(payload, k_Tool); !k_Ok)
    {
        return k_Ok;
    }
    std::error_code ec;
    const auto k_ExeInstalled = InstalledEntry(prefix, k_Executable, Fs::file_type::regular);
    if (!k_ExeInstalled)
    {
        return std::unexpected(k_ExeInstalled.error());
    }
    const bool k_SameExe = Fs::equivalent(self, prefix / k_Executable, ec) && !ec;
    if (!prefix.is_absolute() || prefix == prefix.root_path() || !*k_ExeInstalled || !k_SameExe)
    {
        return MakeError("PKG0003", "upgrade requires an installed bin/" + k_Tool.string());
    }
    const auto k_Previous = Fs::path("bin") / (std::string("agnic") + k_Suffix);
    const auto k_HasCurrentMath = InstalledEntry(prefix, "share/agni/stdlib/std/math.agni", Fs::file_type::regular);
    if (!k_HasCurrentMath)
    {
        return std::unexpected(k_HasCurrentMath.error());
    }
    const bool k_Current = *k_HasCurrentMath;
    bool legacy = false;
    if (!k_Current)
    {
        const auto k_HasPrev = InstalledEntry(prefix, k_Previous, Fs::file_type::regular);
        if (!k_HasPrev)
        {
            return std::unexpected(k_HasPrev.error());
        }
        const auto k_HasLegacyMath = InstalledEntry(prefix, "stdlib/std/math.agni", Fs::file_type::regular);
        if (!k_HasLegacyMath)
        {
            return std::unexpected(k_HasLegacyMath.error());
        }
        legacy = *k_HasPrev && *k_HasLegacyMath;
    }
    if (!k_Current && !legacy)
    {
        return MakeError("PKG0003", "cannot identify an Agni installation under " + prefix.string());
    }

    const auto k_Recovery = prefix / (".agni-recovery." + std::to_string(NextNonce()));
    std::vector<UpgradeUnit> units;
    if (legacy)
    {
        // Move former tools outside PATH. Do not remove equivalently named user programs.
        for (const char* name : {"agnic", "fmt-cx"})
        {
            const auto k_Rel = Fs::path("bin") / (std::string(name) + k_Suffix);
            const auto k_Path = prefix / k_Rel;
            if (!Fs::is_regular_file(Fs::symlink_status(k_Path, ec)))
            {
                continue;
            }
            const auto k_HasRel = InstalledEntry(prefix, k_Rel, Fs::file_type::regular);
            if (!k_HasRel)
            {
                return std::unexpected(k_HasRel.error());
            }
            if (!*k_HasRel)
            {
                continue;
            }
            units.push_back({k_Path, {}, k_Recovery / "old" / k_Rel, true});
        }
    }
    for (const char* item : {"share/agni/stdlib", "share/agni/debug", "share/licenses/agni", "lib/agni/vendor"})
    {
        const auto k_HasItem = InstalledEntry(prefix, item, Fs::file_type::directory);
        if (!k_HasItem)
        {
            return std::unexpected(k_HasItem.error());
        }
        units.push_back({prefix / item, k_Recovery / "new" / item, k_Recovery / "old" / item, *k_HasItem});
    }
    units.push_back(
        {prefix / k_Executable, k_Recovery / "new" / k_Executable, k_Recovery / "old" / k_Executable, true});

    // Stage on the destination volume. No old files move until all copies are complete.
    if (!Fs::create_directory(k_Recovery, ec) || ec)
    {
        return MakeError("PKG0003", "cannot reserve upgrade recovery directory " + k_Recovery.string());
    }
    auto const k_Rollback = [&](Error original) -> std::unexpected<Error>
    {
        bool restored = true;
        for (auto const& unit : std::views::reverse(units))
        {
            if (unit.m_Placed && MoveUpgradeFile(unit.m_Current, unit.m_Staged))
            {
                restored = false;
                continue;
            }
            if (unit.m_Moved && MoveUpgradeFile(unit.m_Saved, unit.m_Current))
            {
                restored = false;
            }
        }
        if (!restored)
        {
            return MakeError("PKG0003", "incomplete rollback, recover files from " + k_Recovery.string());
        }
        std::error_code rmEc;
        Fs::remove_all(k_Recovery, rmEc);
        return std::unexpected(std::move(original));
    };

    for (auto& unit : units)
    {
        if (unit.m_Existing)
        {
            Fs::create_directories(unit.m_Saved.parent_path(), ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
        }
        if (unit.m_Staged.empty())
        {
            continue;
        }
        Fs::create_directories(unit.m_Current.parent_path(), ec);
        if (ec)
        {
            return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
        }
        Fs::create_directories(unit.m_Staged.parent_path(), ec);
        if (ec)
        {
            return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
        }
        if (&unit == &units.back())
        {
            if (const auto k_Ok = CopyFileWithPerms(payload / k_Executable, unit.m_Staged); !k_Ok)
            {
                return k_Rollback(k_Ok.error());
            }
#ifndef _WIN32
            // Preserve the existing access scope and never add special mode bits.
            const auto k_St = Fs::status(self, ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
            const auto k_Access = k_St.permissions() & Fs::perms::all;
            Fs::permissions(unit.m_Staged, k_Access, Fs::perm_options::replace, ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
            if (const auto k_Ok = CopyFileWithPerms(self, unit.m_Saved); !k_Ok)
            {
                return k_Rollback(k_Ok.error());
            }
            Fs::permissions(unit.m_Saved, k_Access, Fs::perm_options::replace, ec);
            if (ec)
            {
                return k_Rollback(Error("PKG0003", "cannot install release: " + ec.message()));
            }
#endif
        }
        else
        {
            if (const auto k_Ok = CopyDirRecursive(payload / unit.m_Current.lexically_relative(prefix), unit.m_Staged);
                !k_Ok)
            {
                return k_Rollback(k_Ok.error());
            }
        }
    }
    for (auto& unit : units)
    {
#ifdef _WIN32
        const bool k_SaveFirst = unit.m_Existing;
#else
        // The old image was copied above. POSIX can rename over the running file atomically.
        const bool k_SaveFirst = unit.m_Existing && &unit != &units.back();
#endif
        if (k_SaveFirst)
        {
            if (auto const k_MoveEc = MoveUpgradeFile(unit.m_Current, unit.m_Saved))
            {
                return k_Rollback(
                    Error("PKG0003", "cannot save " + unit.m_Current.string() + ": " + k_MoveEc.message()));
            }
            unit.m_Moved = true;
        }
        if (!unit.m_Staged.empty())
        {
            if (auto const k_MoveEc = MoveUpgradeFile(unit.m_Staged, unit.m_Current))
            {
                return k_Rollback(
                    Error("PKG0003", "cannot install " + unit.m_Current.string() + ": " + k_MoveEc.message()));
            }
            unit.m_Placed = true;
        }
    }
    // Retain the prior release, including a running Windows executable, outside PATH.
    Fs::remove_all(k_Recovery / "new", ec);
    return {};
}

} // namespace

auto PortableHostAssetName(std::string_view version) -> std::string
{
    const std::string k_Ver = StripLeadingV(version);
    return "agni-" + k_Ver + "-portable-" + std::string(PortablePlatformSlug()) + std::string(PlatformArchiveExt());
}

auto PortableSdkAssetName(std::string_view version, std::string_view profile, int runtimeAbi) -> std::string
{
    const std::string k_Ver = StripLeadingV(version);
    return "agni-" + k_Ver + "-portable-sdk-" + std::string(profile) + "-r" + std::to_string(runtimeAbi) + ".tar.gz";
}

auto IsPortableAssetName(std::string_view assetName) -> bool
{
    if (!assetName.starts_with("agni-"))
    {
        return false;
    }
    if (assetName.find("-portable-") == std::string_view::npos)
    {
        return false;
    }
    return assetName.ends_with(".zip") || assetName.ends_with(".tar.gz");
}

auto IsLegacyAssetName(std::string_view assetName) -> bool
{
    if (!assetName.starts_with("agni-") || assetName.find("-portable-") != std::string_view::npos)
    {
        return false;
    }
    return assetName.ends_with("-windows-x64.zip") || assetName.ends_with("-windows-arm64.zip") ||
           assetName.ends_with("-linux-x64.tar.gz") || assetName.ends_with("-linux-arm64.tar.gz") ||
           assetName.ends_with("-macos-x64.tar.gz") || assetName.ends_with("-macos-arm64.tar.gz");
}

auto IsPortableInstallRoot(const Fs::path& installRoot) -> std::expected<bool, Error>
{
    const Fs::path k_Manifest = installRoot / "toolchain.json";
    std::error_code ec;
    const auto k_St = Fs::symlink_status(k_Manifest, ec);
    const bool k_Exists = !ec && k_St.type() != Fs::file_type::not_found;
#if defined(AGNI_PORTABLE_BUILD) && AGNI_PORTABLE_BUILD
    if (!k_Exists || k_St.type() != Fs::file_type::regular)
    {
        return MakeError("PKG0003",
                         "broken portable installation: missing or invalid toolchain.json at " + installRoot.string());
    }
#else
    if (!k_Exists)
    {
        return false;
    }
    if (k_St.type() != Fs::file_type::regular)
    {
        return MakeError("PKG0003", "invalid toolchain.json (expected regular file) at " + installRoot.string());
    }
#endif
    const auto k_Tc = ParseStrictJsonFile(k_Manifest, k_MaxPortableManifestBytes);
    if (!k_Tc)
    {
        return std::unexpected(k_Tc.error());
    }
    if (k_Tc->IntegerAt("schema") != 1)
    {
        return MakeError("PKG0003", "unsupported toolchain.json schema at " + installRoot.string());
    }
    const auto* mode = k_Tc->StringAt("mode");
    if (mode && *mode == "bundled")
    {
        return true;
    }
#if defined(AGNI_PORTABLE_BUILD) && AGNI_PORTABLE_BUILD
    return MakeError("PKG0003", "portable build requires mode 'bundled' in toolchain.json at " + installRoot.string());
#else
    return false;
#endif
}

auto RunUpgrade(const UpgradeOptions& options) -> std::expected<UpgradeResult, Error>
{
    const std::string k_Repo = options.m_Repo.empty() ? std::string(k_DefaultUpgradeRepo) : options.m_Repo;
    if (!ValidRepoSlug(k_Repo))
    {
        return MakeError("PKG0001", "invalid --repo value '" + Shown(k_Repo) + "' (expected owner/repo)");
    }

    std::string rawApiUrl = options.m_ApiUrl;
    if (rawApiUrl.empty())
    {
        if (const auto k_EnvApi = Agni::TryAgniEnv("UPGRADE_API_URL"); k_EnvApi && *k_EnvApi && !(*k_EnvApi)->empty())
        {
            rawApiUrl = **k_EnvApi;
        }
        else
        {
            rawApiUrl = std::string(k_DefaultGithubApiUrl);
        }
    }
    const std::string k_ApiUrl = StripTrailingSlashes(rawApiUrl);
    const bool k_AllowLoopbackHttp = k_ApiUrl.starts_with("http://") && IsLoopbackHttp(k_ApiUrl.substr(7));
    if (!ValidUpgradeUrl(k_ApiUrl, k_AllowLoopbackHttp))
    {
        return MakeError("PKG0001", "invalid or insecure --api-url: " + Shown(k_ApiUrl));
    }

    const std::string k_CurrentVersion = NormalizeCurrentVersion(AGNI_COMPILER_VERSION);
    const auto k_CurrentSv = ParseSemver(k_CurrentVersion);
    if (!k_CurrentSv)
    {
        return MakeError("PKG0002", "cannot parse current compiler version: " + k_CurrentVersion);
    }

    std::string requestedVersion;
    if (!options.m_Version.empty())
    {
        requestedVersion = StripLeadingV(options.m_Version);
        if (!ParseSemver(requestedVersion))
        {
            return MakeError("PKG0001",
                             "invalid --version '" + Shown(options.m_Version) + "' (expected e.g. 0.5.0 or v0.5.0)");
        }
    }

    if (!options.m_ExpectedSha256.empty() && !IsHex64(options.m_ExpectedSha256))
    {
        return MakeError("PKG0001", "invalid expected SHA-256 receipt (expected 64 hex characters)");
    }

    const auto k_SelfExeRes = Agni::TryExecutablePath();
    if (!k_SelfExeRes)
    {
        return MakeError("PKG0002", k_SelfExeRes.error());
    }
    const Fs::path& selfExe = *k_SelfExeRes;
    const Fs::path k_ExeDir = selfExe.parent_path();
    const bool k_HasBinDir = AsciiLower(k_ExeDir.filename().string()) == "bin";
    const Fs::path k_InstallRoot = k_HasBinDir ? k_ExeDir.parent_path() : k_ExeDir;

    // Detect portable distribution flavor BEFORE any legacy lookup or mutation.
    const auto k_IsPortableRes = IsPortableInstallRoot(k_InstallRoot);
    if (!k_IsPortableRes)
    {
        return std::unexpected(k_IsPortableRes.error());
    }
    const bool k_IsPortable = *k_IsPortableRes;

    // Refuse in-place mutation of a portable installation immediately, even with --force.
    if (k_IsPortable && !options.m_CheckOnly && options.m_StageDir.empty())
    {
        return MakeError("PKG0003", PortableActivationInstructions({}, k_InstallRoot.string()));
    }

    Fs::path stageTargetDir;
    Fs::path stageParentDir;
    if (k_IsPortable && !options.m_CheckOnly)
    {
        std::error_code ec;
        stageTargetDir = Fs::path(options.m_StageDir);
        if (stageTargetDir.empty())
        {
            return MakeError("PKG0001", "portable --stage-dir must not be empty");
        }
        if (!stageTargetDir.is_absolute())
        {
            stageTargetDir = Fs::absolute(stageTargetDir, ec);
            if (ec)
            {
                return MakeError("PKG0001", "cannot resolve --stage-dir: " + ec.message());
            }
        }
        stageTargetDir = stageTargetDir.lexically_normal();
        stageParentDir = stageTargetDir.parent_path();
        if (stageParentDir.empty() || stageTargetDir == stageTargetDir.root_path())
        {
            return MakeError("PKG0001", "invalid portable --stage-dir (must be a dedicated sibling directory)");
        }
        // Refuse existing unmanaged destination (never overwrite existing files/dirs/symlinks).
        const auto k_DstSt = Fs::symlink_status(stageTargetDir, ec);
        if (k_DstSt.type() != Fs::file_type::not_found && (!ec || ec != std::errc::no_such_file_or_directory))
        {
            return MakeError("PKG0003", "refusing existing destination for --stage-dir: " + stageTargetDir.string());
        }
        // Ensure parent exists and is a real directory (not a symlink/reparse point).
        const auto k_ParentSt = Fs::symlink_status(stageParentDir, ec);
        if (ec || k_ParentSt.type() != Fs::file_type::directory)
        {
            return MakeError("PKG0003", "parent directory of --stage-dir must be an existing directory: " +
                                            stageParentDir.string());
        }
        const auto k_InstallNorm = k_InstallRoot.lexically_normal();
        if (stageTargetDir == k_InstallNorm ||
            stageTargetDir.string().starts_with(k_InstallNorm.string() +
                                                std::string(1, Fs::path::preferred_separator)) ||
            k_InstallNorm.string().starts_with(stageTargetDir.string() + std::string(1, Fs::path::preferred_separator)))
        {
            return MakeError("PKG0003", "--stage-dir must be separate from the active installation root");
        }
        // Same-volume preflight against current installation root (when readable).
        const auto k_InstallId = Agni::GetFileIdentity(k_InstallRoot);
        const auto k_ParentId = Agni::GetFileIdentity(stageParentDir);
        if (k_InstallId && k_ParentId && k_InstallId->m_Volume != k_ParentId->m_Volume)
        {
            return MakeError("PKG0003", "--stage-dir must reside on the same volume as the installation root for "
                                        "atomic sibling activation");
        }
    }

    const Fs::path k_ScratchParent = (k_IsPortable && !options.m_CheckOnly) ? stageParentDir : UpgradeScratchParent();
    auto scratchRes = TempDirGuard::Create(k_ScratchParent, k_IsPortable ? ".agni-portable-stage" : "upgrade");
    if (!scratchRes)
    {
        return std::unexpected(scratchRes.error());
    }
    TempDirGuard const k_Scratch = std::move(*scratchRes);
    const Fs::path k_HdrPath = k_Scratch.m_Dir / "headers.txt";
    const Fs::path k_JsonPath = k_Scratch.m_Dir / "release.json";

    std::vector<std::pair<std::string, std::string>> apiHeaders = {
        {"Accept", "application/vnd.github+json"},
        {"User-Agent", "agni/" + k_CurrentVersion},
    };
    if (IsGithubApiUrl(k_ApiUrl))
    {
        if (const auto k_Tok = TryEnvironmentValue("GITHUB_TOKEN"); k_Tok && *k_Tok && !(*k_Tok)->empty())
        {
            const std::string k_TrimTok = TrimCopy(**k_Tok);
            const bool k_CleanTok = !k_TrimTok.empty() && std::all_of(k_TrimTok.begin(), k_TrimTok.end(),
                                                                      [](char c)
                                                                      {
                                                                          const auto k_B =
                                                                              static_cast<unsigned char>(c);
                                                                          return k_B >= 0x21 && k_B < 0x7f;
                                                                      });
            if (k_CleanTok)
            {
                apiHeaders.emplace_back("Authorization", "Bearer " + k_TrimTok);
            }
        }
    }

    DownloadResponse relResp;
    if (requestedVersion.empty())
    {
        const std::string k_Url = k_ApiUrl + "/repos/" + k_Repo + "/releases/latest";
        if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
        {
            std::cerr << "[upgrade] querying " << k_Url << "\n";
        }
        auto resp = FetchReleaseJsonCached(k_Url, k_JsonPath, k_HdrPath, apiHeaders, k_MaxApiResponseBytes,
                                           k_AllowLoopbackHttp);
        if (!resp)
        {
            return std::unexpected(resp.error());
        }
        relResp = std::move(*resp);
        if (relResp.m_Status != 200)
        {
            return MakeError("PKG0002", "failed to fetch latest release for " + k_Repo + " (HTTP " +
                                            std::to_string(relResp.m_Status) + "): " + BodyErrorHint(k_JsonPath));
        }
    }
    else
    {
        const std::string k_UrlV = k_ApiUrl + "/repos/" + k_Repo + "/releases/tags/v" + requestedVersion;
        if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
        {
            std::cerr << "[upgrade] querying " << k_UrlV << "\n";
        }
        auto resp = FetchReleaseJsonCached(k_UrlV, k_JsonPath, k_HdrPath, apiHeaders, k_MaxApiResponseBytes,
                                           k_AllowLoopbackHttp);
        if (!resp)
        {
            return std::unexpected(resp.error());
        }
        relResp = std::move(*resp);
        if (relResp.m_Status == 404)
        {
            const std::string k_UrlBare = k_ApiUrl + "/repos/" + k_Repo + "/releases/tags/" + requestedVersion;
            if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
            {
                std::cerr << "[upgrade] querying " << k_UrlBare << "\n";
            }
            resp = FetchReleaseJsonCached(k_UrlBare, k_JsonPath, k_HdrPath, apiHeaders, k_MaxApiResponseBytes,
                                          k_AllowLoopbackHttp);
            if (!resp)
            {
                return std::unexpected(resp.error());
            }
            relResp = std::move(*resp);
        }
        if (relResp.m_Status != 200)
        {
            return MakeError("PKG0002", "release " + requestedVersion + " not found for " + k_Repo + " (HTTP " +
                                            std::to_string(relResp.m_Status) + "): " + BodyErrorHint(k_JsonPath));
        }
    }

    const auto k_ReleaseBody = ReadFileBounded(k_JsonPath, k_MaxApiResponseBytes);
    if (!k_ReleaseBody)
    {
        return std::unexpected(k_ReleaseBody.error());
    }
    auto relOutcome = Agni::Protocol::TryParseJson(*k_ReleaseBody);
    if (!relOutcome.m_Value)
    {
        return MakeError("PKG0007", "malformed JSON in release metadata from " + Shown(k_ApiUrl));
    }
    const auto& relJson = *relOutcome.m_Value;
    if (!relJson.IsObject())
    {
        return MakeError("PKG0007", "release metadata response is not a JSON object");
    }

    const auto* tagPtr = relJson.StringAt("tag_name");
    if (!tagPtr || tagPtr->empty())
    {
        return MakeError("PKG0007", "release metadata is missing tag_name");
    }
    const std::string k_TagName = *tagPtr;
    const std::string k_TargetVersion = StripLeadingV(k_TagName);
    const auto k_TargetSv = ParseSemver(k_TargetVersion);
    if (!k_TargetSv)
    {
        return MakeError("PKG0007", "release tag_name is not valid semver: " + Shown(k_TagName));
    }

    const std::string k_Slug(PlatformSlug());
    const std::string k_Ext(PlatformArchiveExt());
    std::string expectedAsset =
        k_IsPortable ? PortableHostAssetName(k_TargetVersion) : ("agni-" + k_TargetVersion + "-" + k_Slug + k_Ext);
    const std::string k_AltAsset = k_IsPortable ? std::string{} : ("agni-v" + k_TargetVersion + "-" + k_Slug + k_Ext);

    UpgradeResult result;
    result.m_CurrentVersion = k_CurrentVersion;
    result.m_TargetVersion = k_TargetVersion;
    result.m_TagName = k_TagName;
    result.m_Repo = k_Repo;
    result.m_AssetName = expectedAsset;
    result.m_InstallRoot = k_InstallRoot.string();
    result.m_CheckOnly = options.m_CheckOnly;
    result.m_UpdateAvailable = (*k_TargetSv > *k_CurrentSv);
    result.m_Forced = options.m_Force;
    result.m_IsPortable = k_IsPortable;

    if (k_IsPortable)
    {
        result.m_ActivationInstructions = PortableActivationInstructions({}, k_InstallRoot.string());
    }

    if (options.m_CheckOnly)
    {
        // For portable check-only, ensure we never report a legacy-only release as a matching portable asset.
        if (k_IsPortable)
        {
            bool foundPortable = false;
            const auto* assets = relJson.Get("assets");
            if (assets && assets->IsArray())
            {
                for (const auto& item : assets->Items())
                {
                    if (item.IsObject())
                    {
                        const auto* name = item.StringAt("name");
                        if (name && *name == expectedAsset && IsPortableAssetName(*name))
                        {
                            foundPortable = true;
                            break;
                        }
                    }
                }
            }
            if (!foundPortable)
            {
                result.m_UpdateAvailable = false;
                result.m_ActivationInstructions =
                    "Release " + k_TagName + " does not contain matching portable asset '" + expectedAsset +
                    "'. Legacy assets are intentionally excluded for portable installations.";
            }
        }
        return result;
    }

    const bool k_SameOrOlder = requestedVersion.empty() ? (*k_TargetSv <= *k_CurrentSv) : (*k_TargetSv == *k_CurrentSv);
    if (k_SameOrOlder && !options.m_Force)
    {
        return result;
    }

    const auto* assets = relJson.Get("assets");
    if (!assets || !assets->IsArray())
    {
        return MakeError("PKG0007", "release " + k_TagName + " contains no assets");
    }

    std::string assetUrl;
    std::string altAssetUrl;
    std::string portableSumsUrl;
    std::string sumsUrl;
    for (const auto& item : assets->Items())
    {
        if (!item.IsObject())
        {
            continue;
        }
        const auto* name = item.StringAt("name");
        const auto* dl = item.StringAt("browser_download_url");
        if (!name || !dl)
        {
            continue;
        }
        if (*name == expectedAsset)
        {
            if (k_IsPortable ? IsPortableAssetName(*name) : IsLegacyAssetName(*name))
            {
                assetUrl = *dl;
            }
        }
        else if (!k_AltAsset.empty() && *name == k_AltAsset && IsLegacyAssetName(*name))
        {
            altAssetUrl = *dl;
        }
        else if (*name == "SHA256SUMS-portable.txt")
        {
            portableSumsUrl = *dl;
        }
        else if (*name == "SHA256SUMS.txt")
        {
            sumsUrl = *dl;
        }
    }
    if (k_IsPortable && !portableSumsUrl.empty())
    {
        sumsUrl = portableSumsUrl;
    }
    if (assetUrl.empty() && !altAssetUrl.empty())
    {
        expectedAsset = k_AltAsset;
        assetUrl = altAssetUrl;
        result.m_AssetName = expectedAsset;
    }
    if (assetUrl.empty())
    {
        return MakeError("PKG0007", "release " + k_TagName + " does not contain asset '" + expectedAsset + "'");
    }
    if (sumsUrl.empty())
    {
        return MakeError("PKG0007", std::string("release ") + k_TagName +
                                        (k_IsPortable ? " does not contain SHA256SUMS-portable.txt or SHA256SUMS.txt"
                                                      : " does not contain SHA256SUMS.txt"));
    }

    const std::vector<std::pair<std::string, std::string>> k_DlHeaders = {
        {"User-Agent", "agni/" + k_CurrentVersion},
    };

    const Fs::path k_SumsPath = k_Scratch.m_Dir / "SHA256SUMS.txt";
    if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
    {
        std::cerr << "[upgrade] downloading " << sumsUrl << "\n";
    }
    const auto k_SumsResp =
        HttpGetToFile(sumsUrl, k_SumsPath, k_HdrPath, k_DlHeaders, k_MaxChecksumFileBytes, k_AllowLoopbackHttp);
    if (!k_SumsResp)
    {
        return std::unexpected(k_SumsResp.error());
    }
    if (k_SumsResp->m_Status != 200)
    {
        return MakeError("PKG0002",
                         "failed to download SHA256SUMS.txt (HTTP " + std::to_string(k_SumsResp->m_Status) + ")");
    }
    const auto k_SumsText = ReadFileBounded(k_SumsPath, k_MaxChecksumFileBytes);
    if (!k_SumsText)
    {
        return std::unexpected(k_SumsText.error());
    }
    const auto k_WantSha256 = FindSha256InSums(*k_SumsText, expectedAsset);
    if (!k_WantSha256)
    {
        return MakeError("PKG0007", "SHA256SUMS.txt does not list checksum for '" + expectedAsset + "'");
    }
    if (k_IsPortable && options.m_ExpectedSha256.empty())
    {
        return MakeError("PKG0007",
                         "unauthenticated remote portable staging is refused without signed metadata verification: "
                         "verify the release attestation independently and re-run with --expected-sha256 <64-hex>, "
                         "or download and extract '" +
                             expectedAsset + "' side-by-side manually");
    }
    if (!options.m_ExpectedSha256.empty() && AsciiLower(options.m_ExpectedSha256) != *k_WantSha256)
    {
        return MakeError("PKG0007", "SHA256SUMS.txt entry for '" + expectedAsset +
                                        "' disagrees with externally supplied expected digest");
    }

    if (k_IsPortable)
    {
        std::error_code ec;
        const auto k_Space = Fs::space(stageParentDir, ec);
        if (!ec && k_Space.available < k_PortableSpaceHeadroomBytes + uint64_t{3} * k_MaxArchiveDownloadBytes / 4)
        {
            return MakeError("PKG0003", "insufficient disk space in " + stageParentDir.string() +
                                            " for portable side-by-side staging");
        }
    }

    const Fs::path k_ArchivePath = k_Scratch.m_Dir / expectedAsset;
    if (options.m_Verbose && !options.m_Quiet && !options.m_Json)
    {
        std::cerr << "[upgrade] downloading " << assetUrl << "\n";
    }
    const auto k_ArcResp =
        HttpGetToFile(assetUrl, k_ArchivePath, k_HdrPath, k_DlHeaders, k_MaxArchiveDownloadBytes, k_AllowLoopbackHttp);
    if (!k_ArcResp)
    {
        return std::unexpected(k_ArcResp.error());
    }
    if (k_ArcResp->m_Status != 200)
    {
        return MakeError("PKG0002",
                         "failed to download " + expectedAsset + " (HTTP " + std::to_string(k_ArcResp->m_Status) + ")");
    }

    const auto k_ArchiveBytes = ReadFileBounded(k_ArchivePath, k_MaxArchiveDownloadBytes);
    if (!k_ArchiveBytes)
    {
        return std::unexpected(k_ArchiveBytes.error());
    }
    if (k_IsPortable)
    {
        std::error_code ec;
        const auto k_Space = Fs::space(stageParentDir, ec);
        const uint64_t k_Need = static_cast<uint64_t>(k_ArchiveBytes->size()) * 3 + k_PortableSpaceHeadroomBytes;
        if (!ec && k_Space.available < k_Need)
        {
            return MakeError("PKG0003", "insufficient disk space in " + stageParentDir.string() +
                                            " for expanded portable archive and rollback safety margin");
        }
    }
    const std::string k_GotSha256 = Agni::Sha256Hex(*k_ArchiveBytes);
    if (k_GotSha256 != *k_WantSha256)
    {
        return MakeError("PKG0007", "SHA-256 checksum mismatch for '" + expectedAsset + "': expected " + *k_WantSha256 +
                                        ", got " + k_GotSha256);
    }

    const Fs::path k_ExtractDir = k_Scratch.m_Dir / "extracted";
    if (k_IsPortable)
    {
#ifdef _WIN32
        const Fs::path k_Tool = std::string(Agni::k_ToolName) + ".exe";
#else
        const Fs::path k_Tool = std::string(Agni::k_ToolName);
#endif
        const std::string k_Enclosing = PortableEnclosingDirName(k_TargetVersion);
        const auto k_PayloadRoot = ExtractPortableArchiveChecked(k_ArchivePath, k_ExtractDir, k_Enclosing);
        if (!k_PayloadRoot)
        {
            return std::unexpected(k_PayloadRoot.error());
        }
        if (const auto k_Ok = CheckPortablePayload(*k_PayloadRoot, k_Tool); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        // Re-check destination did not appear concurrently before atomic activation rename.
        std::error_code ec;
        const auto k_DstCheck = Fs::symlink_status(stageTargetDir, ec);
        if (k_DstCheck.type() != Fs::file_type::not_found && (!ec || ec != std::errc::no_such_file_or_directory))
        {
            return MakeError("PKG0003", "destination appeared before activation: " + stageTargetDir.string());
        }
        const auto k_RenameEc = MoveUpgradeFile(*k_PayloadRoot, stageTargetDir);
        if (k_RenameEc)
        {
            return MakeError("PKG0003", "failed to activate staged portable directory " + stageTargetDir.string() +
                                            ": " + k_RenameEc.message());
        }
        const Fs::path k_NewExe = stageTargetDir / "bin" / k_Tool;
        result.m_Upgraded = true;
        result.m_InstallRoot = stageTargetDir.string();
        result.m_StagedExecutable = k_NewExe.string();
        result.m_ActivationInstructions = PortableActivationInstructions(k_NewExe.string(), k_InstallRoot.string());
        return result;
    }

    if (const auto k_Ok = ExtractArchiveChecked(k_ArchivePath, k_ExtractDir); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    const auto k_PayloadRoot = LocatePayloadRoot(k_ExtractDir);
    if (!k_PayloadRoot)
    {
        return std::unexpected(k_PayloadRoot.error());
    }

    if (!k_HasBinDir)
    {
        return MakeError("PKG0003", "upgrade requires the installed tool in a bin directory");
    }
    if (const auto k_Ok = InstallPayload(*k_PayloadRoot, k_InstallRoot, selfExe); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }

    result.m_Upgraded = true;
    return result;
}

} // namespace Agni::Project
