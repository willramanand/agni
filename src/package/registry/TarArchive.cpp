#include "package/registry/TarArchive.hpp"

#include "base/Hash.hpp"
#include "DiagnosticRender.hpp"
#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "package/registry/GzipCodec.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::Project::RegistryInternal
{
namespace Fs = std::filesystem;
namespace
{

constexpr size_t k_MaxPaxBytes = 8192;

auto AsciiLower(std::string_view s) -> std::string
{
    std::string out(s);
    for (char& c : out)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

} // namespace

// ---------- Path Security & Tar Rules (§4.2 & §5.3) ----------

auto IsWindowsReservedStem(std::string_view seg) -> bool
{
    const auto k_Dot = seg.find('.');
    const std::string k_Stem = AsciiLower(k_Dot == std::string_view::npos ? seg : seg.substr(0, k_Dot));
    static const std::set<std::string_view> k_Exact = {"con", "prn", "aux", "nul"};
    if (k_Exact.contains(k_Stem))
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

auto ValidUtf8(std::string_view s) -> bool
{
    for (size_t i = 0; i < s.size();)
    {
        const auto k_B0 = static_cast<unsigned char>(s[i]);
        if (k_B0 < 0x80U)
        {
            ++i;
            continue;
        }
        size_t need = 0;
        uint32_t cp = 0;
        uint32_t minCp = 0;
        if ((k_B0 & 0xE0U) == 0xC0U)
        {
            need = 2;
            cp = k_B0 & 0x1FU;
            minCp = 0x80U;
        }
        else if ((k_B0 & 0xF0U) == 0xE0U)
        {
            need = 3;
            cp = k_B0 & 0x0FU;
            minCp = 0x800U;
        }
        else if ((k_B0 & 0xF8U) == 0xF0U)
        {
            need = 4;
            cp = k_B0 & 0x07U;
            minCp = 0x10000U;
        }
        else
        {
            return false;
        }
        if (i + need > s.size())
        {
            return false;
        }
        for (size_t k = 1; k < need; ++k)
        {
            const auto k_Bk = static_cast<unsigned char>(s[i + k]);
            if ((k_Bk & 0xC0U) != 0x80U)
            {
                return false;
            }
            cp = (cp << 6U) | (k_Bk & 0x3FU);
        }
        if (cp < minCp || cp > 0x10FFFFU || (cp >= 0xD800U && cp <= 0xDFFFU))
        {
            return false;
        }
        i += need;
    }
    return true;
}

auto ValidateArchiveRelpath(std::string_view raw, bool isDir) -> std::expected<std::string, Error>
{
    if (raw.empty())
    {
        return RegError("PKG0007", "archive contains empty entry path");
    }
    if (!ValidUtf8(raw))
    {
        return RegError("PKG0007", "archive entry path is not valid UTF-8: " + Shown(raw));
    }
    if (raw.front() == '/' || raw.starts_with("./"))
    {
        return RegError("PKG0007", "archive entry path escapes root: " + Shown(raw));
    }
    if (isDir && raw.back() == '/')
    {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw.back() == '/')
    {
        return RegError("PKG0007", "archive contains malformed entry path: " + Shown(raw));
    }
    if (raw.size() > 1024)
    {
        return RegError("PKG0007", "archive entry path exceeds 1024 bytes");
    }
    for (const char k_C : raw)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B < 0x20 || k_B == 0x7f || k_C == '\\' || k_C == ':' || k_C == '<' || k_C == '>' || k_C == '"' ||
            k_C == '|' || k_C == '?' || k_C == '*')
        {
            return RegError("PKG0007", "archive entry path contains forbidden character: " + Shown(raw));
        }
    }
    std::string normalized;
    size_t segIdx = 0;
    for (size_t start = 0; start <= raw.size();)
    {
        auto end = raw.find('/', start);
        if (end == std::string_view::npos)
        {
            end = raw.size();
        }
        const std::string_view k_Seg = raw.substr(start, end - start);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == ".." || k_Seg.back() == '.' || k_Seg.back() == ' ')
        {
            return RegError("PKG0007", "archive entry segment is unsafe: " + Shown(raw));
        }
        if (IsWindowsReservedStem(k_Seg))
        {
            return RegError("PKG0007", "archive entry uses Windows reserved name: " + Shown(raw));
        }
        const std::string k_Low = AsciiLower(k_Seg);
        if (k_Low == ".git" || k_Low == ".agni" || k_Low == ".crux" || k_Low.starts_with(".env"))
        {
            return RegError("PKG0007", "archive contains forbidden metadata path: " + Shown(raw));
        }
        if (segIdx++ > 0)
        {
            normalized.push_back('/');
        }
        normalized.append(k_Seg);
        if (end == raw.size())
        {
            break;
        }
        start = end + 1;
    }
    return normalized;
}

auto ParseTarOctal(const uint8_t* p, size_t n) -> std::expected<uint64_t, Error>
{
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0))
    {
        ++i;
    }
    uint64_t val = 0;
    for (; i < n && p[i] != 0 && p[i] != ' '; ++i)
    {
        if (p[i] < '0' || p[i] > '7')
        {
            return RegError("PKG0007", "invalid octal field in tar header");
        }
        val = (val << 3U) | static_cast<uint64_t>(p[i] - '0');
    }
    return val;
}

auto AllZero512(const uint8_t* p) -> bool
{
    for (size_t i = 0; i < 512; ++i)
    {
        if (p[i] != 0)
        {
            return false;
        }
    }
    return true;
}

auto ReadTarCstr(const uint8_t* p, size_t n) -> std::string
{
    size_t len = 0;
    while (len < n && p[len] != 0)
    {
        ++len;
    }
    return std::string(p, p + len);
}

void WriteTarOctal(uint8_t* dst, size_t width, uint64_t val)
{
    std::memset(dst, '0', width - 1);
    dst[width - 1] = 0;
    for (size_t i = width - 1; i > 0; --i)
    {
        dst[i - 1] = static_cast<uint8_t>('0' + (val & 7U));
        val >>= 3U;
    }
}

void AppendTarHeader(std::vector<uint8_t>& tar, std::string_view name, std::string_view prefix, uint8_t typeflag,
                     uint64_t size)
{
    std::array<uint8_t, 512> hdr{};
    std::memcpy(hdr.data(), name.data(), std::min<size_t>(name.size(), 100));
    WriteTarOctal(hdr.data() + 100, 8, typeflag == '5' ? 0755U : 0644U);
    WriteTarOctal(hdr.data() + 108, 8, 0U);
    WriteTarOctal(hdr.data() + 116, 8, 0U);
    WriteTarOctal(hdr.data() + 124, 12, size);
    WriteTarOctal(hdr.data() + 136, 12, 0U);
    std::memset(hdr.data() + 148, ' ', 8);
    hdr[156] = typeflag;
    std::memcpy(hdr.data() + 257, "ustar\0", 6);
    std::memcpy(hdr.data() + 263, "00", 2);
    if (!prefix.empty())
    {
        std::memcpy(hdr.data() + 345, prefix.data(), std::min<size_t>(prefix.size(), 155));
    }
    uint64_t sum = 0;
    for (const uint8_t k_B : hdr)
    {
        sum += k_B;
    }
    WriteTarOctal(hdr.data() + 148, 7, sum);
    hdr[155] = ' ';
    tar.insert(tar.end(), hdr.begin(), hdr.end());
}

auto ParsePaxOverrides(const uint8_t* buf, size_t len, std::optional<std::string>& outPath,
                       std::optional<uint64_t>& outSize) -> std::expected<void, Error>
{
    size_t pos = 0;
    while (pos < len)
    {
        size_t sp = pos;
        while (sp < len && buf[sp] >= '0' && buf[sp] <= '9')
        {
            ++sp;
        }
        if (sp == pos || sp >= len || buf[sp] != ' ')
        {
            return RegError("PKG0007", "malformed PAX extended header in archive");
        }
        uint64_t recLen = 0;
        for (size_t k = pos; k < sp; ++k)
        {
            const uint64_t k_Digit = static_cast<uint64_t>(buf[k] - '0');
            if (recLen > (k_MaxPaxBytes - k_Digit) / 10)
            {
                return RegError("PKG0007", "PAX record length overflow in archive");
            }
            recLen = recLen * 10 + k_Digit;
        }
        if (recLen < static_cast<uint64_t>(sp - pos + 3) || pos + recLen > static_cast<uint64_t>(len))
        {
            return RegError("PKG0007", "out-of-bounds PAX record length in archive");
        }
        const size_t k_RecEnd = pos + static_cast<size_t>(recLen);
        if (buf[k_RecEnd - 1] != '\n')
        {
            return RegError("PKG0007", "unterminated PAX record in archive");
        }
        const std::string k_Kv(buf + sp + 1, buf + k_RecEnd - 1);
        const std::string_view k_KvView(k_Kv);
        const auto k_Eq = k_KvView.find('=');
        if (k_Eq == std::string_view::npos)
        {
            return RegError("PKG0007", "malformed PAX key/value record");
        }
        const std::string_view k_Key = k_KvView.substr(0, k_Eq);
        const std::string_view k_Val = k_KvView.substr(k_Eq + 1);
        if (k_Key == "path")
        {
            outPath = std::string(k_Val);
        }
        else if (k_Key == "size")
        {
            uint64_t parsed = 0;
            if (k_Val.empty())
            {
                return RegError("PKG0007", "empty PAX size override");
            }
            for (const char k_C : k_Val)
            {
                if (k_C < '0' || k_C > '9')
                {
                    return RegError("PKG0007", "invalid PAX size override");
                }
                const uint64_t k_Digit = static_cast<uint64_t>(k_C - '0');
                if (parsed > (k_MaxRegistrySingleFileBytes - k_Digit) / 10)
                {
                    return RegError("PKG0007", "PAX size override exceeds maximum file limit");
                }
                parsed = parsed * 10 + k_Digit;
            }
            outSize = parsed;
        }
        pos = k_RecEnd;
    }
    return {};
}

// ---------- Gitignore & Publish File Discovery ----------

auto GlobMatch(std::string_view pat, std::string_view str) -> bool
{
    size_t p = 0;
    size_t s = 0;
    size_t star = std::string_view::npos;
    size_t matchS = 0;
    while (s < str.size())
    {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s]))
        {
            ++p;
            ++s;
        }
        else if (p < pat.size() && pat[p] == '*')
        {
            star = p++;
            matchS = s;
        }
        else if (star != std::string_view::npos)
        {
            p = star + 1;
            s = ++matchS;
        }
        else
        {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*')
    {
        ++p;
    }
    return p == pat.size();
}

auto LoadGitignore(const Fs::path& root) -> std::vector<GitignoreRule>
{
    std::vector<GitignoreRule> rules;
    std::ifstream in(root / ".gitignore", std::ios::binary);
    if (!in)
    {
        return rules;
    }
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.empty() || line.front() == '#')
        {
            continue;
        }
        GitignoreRule r;
        std::string_view sv(line);
        if (sv.front() == '!')
        {
            r.m_Negate = true;
            sv.remove_prefix(1);
        }
        if (sv.empty())
        {
            continue;
        }
        if (sv.back() == '/')
        {
            r.m_DirOnly = true;
            sv.remove_suffix(1);
        }
        if (!sv.empty() && sv.front() == '/')
        {
            r.m_Anchored = true;
            sv.remove_prefix(1);
        }
        else if (sv.find('/') != std::string_view::npos)
        {
            r.m_Anchored = true;
        }
        if (!sv.empty())
        {
            r.m_Pattern = std::string(sv);
            rules.push_back(std::move(r));
        }
    }
    return rules;
}

auto GitignoredBy(const std::vector<GitignoreRule>& rules, std::string_view relPath, std::string_view baseName,
                  bool isDir) -> bool
{
    bool ignored = false;
    for (const auto& r : rules)
    {
        if (r.m_DirOnly && !isDir)
        {
            continue;
        }
        const bool k_Hit = r.m_Anchored ? GlobMatch(r.m_Pattern, relPath) : GlobMatch(r.m_Pattern, baseName);
        if (k_Hit)
        {
            ignored = !r.m_Negate;
        }
    }
    return ignored;
}

auto BuiltinExcludedEntry(std::string_view relPath, std::string_view baseName, bool isDir) -> bool
{
    const std::string k_Low = AsciiLower(baseName);
    if (k_Low == ".git" || k_Low == ".agni" || k_Low == ".crux" || k_Low == ".ds_store" || k_Low.starts_with(".env") ||
        k_Low.ends_with(".staged") || (isDir && (k_Low == "target" || k_Low == "build" || k_Low.starts_with("build-"))))
    {
        return true;
    }
    (void)relPath;
    return false;
}

// ---------- Tar Pack / Unpack Helpers ----------

auto UnpackTarGzVerified(const std::vector<uint8_t>& bytes, const Fs::path& stagingDir) -> std::expected<void, Error>
{
    if (bytes.size() > k_MaxRegistryArchiveBytes)
    {
        return RegError("PKG0007", "downloaded registry archive exceeds 10 MiB limit");
    }
    const auto k_TarRes = GunzipBounded(bytes, k_MaxRegistryUnpackedBytes);
    if (!k_TarRes)
    {
        return std::unexpected(k_TarRes.error());
    }
    const auto& tar = *k_TarRes;
    if (tar.size() % 512 != 0)
    {
        return RegError("PKG0007", "corrupt tar stream: size is not a multiple of 512 bytes");
    }

    std::error_code ec;
    Fs::create_directories(stagingDir, ec);
    if (ec)
    {
        return RegError("PKG0002", "cannot create registry staging directory " + stagingDir.string());
    }

    std::set<std::string> seenLowerPaths;
    std::map<std::string, std::string> canonicalDirs;
    std::set<std::string> filePaths;
    size_t entries = 0;
    size_t totalFileBytes = 0;
    std::optional<std::string> paxPath;
    std::optional<uint64_t> paxSize;
    bool sawEof = false;

    size_t offset = 0;
    while (offset + 512 <= tar.size())
    {
        const uint8_t* hdr = tar.data() + offset;
        if (AllZero512(hdr))
        {
            for (size_t z = offset + 512; z < tar.size(); ++z)
            {
                if (tar[z] != 0)
                {
                    return RegError("PKG0007", "trailing non-zero data after tar EOF marker");
                }
            }
            sawEof = true;
            break;
        }

        const auto k_WantSum = ParseTarOctal(hdr + 148, 8);
        if (!k_WantSum)
        {
            return std::unexpected(k_WantSum.error());
        }
        uint64_t gotSum = 0;
        for (size_t i = 0; i < 512; ++i)
        {
            gotSum += (i >= 148 && i < 156) ? static_cast<uint64_t>(' ') : hdr[i];
        }
        if (*k_WantSum != gotSum)
        {
            return RegError("PKG0007", "tar header checksum mismatch");
        }

        const uint8_t k_Typeflag = hdr[156];
        const auto k_SizeRes = ParseTarOctal(hdr + 124, 12);
        if (!k_SizeRes)
        {
            return std::unexpected(k_SizeRes.error());
        }
        uint64_t size = *k_SizeRes;
        std::string rawName = ReadTarCstr(hdr, 100);
        const std::string k_RawPrefix = ReadTarCstr(hdr + 345, 155);
        if (!k_RawPrefix.empty())
        {
            std::string fullName = k_RawPrefix;
            fullName += '/';
            fullName += rawName;
            rawName = std::move(fullName);
        }
        offset += 512;

        if (k_Typeflag == 'x')
        {
            if (size > k_MaxPaxBytes || offset + ((size + 511) / 512) * 512 > tar.size())
            {
                return RegError("PKG0007", "oversized or truncated PAX header in archive");
            }
            if (auto ok = ParsePaxOverrides(tar.data() + offset, static_cast<size_t>(size), paxPath, paxSize); !ok)
            {
                return ok;
            }
            offset += static_cast<size_t>(((size + 511) / 512) * 512);
            continue;
        }
        if (k_Typeflag == 'g')
        {
            return RegError("PKG0007", "global PAX headers are forbidden in registry archives");
        }
        if (k_Typeflag != '0' && k_Typeflag != '\0' && k_Typeflag != '5')
        {
            return RegError("PKG0007", "archive contains forbidden non-regular entry type");
        }
        const bool k_IsDir = (k_Typeflag == '5');
        if (paxPath)
        {
            rawName = *paxPath;
            paxPath.reset();
        }
        if (paxSize)
        {
            size = *paxSize;
            paxSize.reset();
        }

        if (++entries > k_MaxRegistryEntries)
        {
            return RegError("PKG0007", "archive exceeds maximum of 4096 entries");
        }
        if (size > k_MaxRegistrySingleFileBytes || (k_IsDir && size != 0))
        {
            return RegError("PKG0007", "archive file exceeds 16 MiB limit or directory has non-zero size");
        }
        if (totalFileBytes + size > k_MaxRegistryUnpackedBytes)
        {
            return RegError("PKG0007", "archive total extracted bytes exceed 64 MiB limit");
        }
        const size_t k_Padded = static_cast<size_t>(((size + 511) / 512) * 512);
        if (offset + k_Padded > tar.size())
        {
            return RegError("PKG0007", "truncated tar entry payload in archive");
        }

        const auto k_RelRes = ValidateArchiveRelpath(rawName, k_IsDir);
        if (!k_RelRes)
        {
            return std::unexpected(k_RelRes.error());
        }
        const auto& rel = *k_RelRes;
        const std::string k_LowRel = AsciiLower(rel);
        if (!seenLowerPaths.insert(k_LowRel).second)
        {
            return RegError("PKG0007", "archive contains case-colliding path: " + Shown(rel));
        }

        // Track and validate all parent directory prefixes so files never collide with dirs
        // and different case variants of an implicit/explicit parent directory cannot coexist.
        for (size_t slash = rel.find('/'); slash != std::string::npos; slash = rel.find('/', slash + 1))
        {
            const std::string k_Pref = rel.substr(0, slash);
            const std::string k_LowPref = AsciiLower(k_Pref);
            if (filePaths.contains(k_LowPref))
            {
                return RegError("PKG0007", "archive entry path traverses through regular file: " + Shown(rel));
            }
            const auto [k_It, k_Inserted] = canonicalDirs.emplace(k_LowPref, k_Pref);
            if (!k_Inserted && k_It->second != k_Pref)
            {
                return RegError("PKG0007", "archive contains case-colliding directory: " + Shown(rel));
            }
        }

        const Fs::path k_Dst = stagingDir / Fs::path(rel);
        if (k_IsDir)
        {
            if (filePaths.contains(k_LowRel))
            {
                return RegError("PKG0007", "archive entry collides with regular file: " + Shown(rel));
            }
            const auto [k_It, k_Inserted] = canonicalDirs.emplace(k_LowRel, rel);
            if (!k_Inserted && k_It->second != rel)
            {
                return RegError("PKG0007", "archive contains case-colliding directory: " + Shown(rel));
            }
            Fs::create_directories(k_Dst, ec);
            if (ec)
            {
                return RegError("PKG0002", "cannot create directory in staging cache: " + Shown(rel));
            }
        }
        else
        {
            if (canonicalDirs.contains(k_LowRel))
            {
                return RegError("PKG0007", "archive entry collides with directory: " + Shown(rel));
            }
            filePaths.insert(k_LowRel);
            totalFileBytes += static_cast<size_t>(size);
            Fs::create_directories(k_Dst.parent_path(), ec);
            if (ec)
            {
                return RegError("PKG0002", "cannot create parent directory in staging cache: " + Shown(rel));
            }
            std::ofstream out(k_Dst, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                     static_cast<unsigned>(std::ios::trunc)));
            if (!out)
            {
                return RegError("PKG0002", "cannot write extracted file: " + Shown(rel));
            }
            if (size > 0)
            {
                std::array<char, 65536> buf{};
                size_t written = 0;
                while (written < size)
                {
                    const size_t k_Chunk = std::min(buf.size(), static_cast<size_t>(size) - written);
                    std::memcpy(buf.data(), tar.data() + offset + written, k_Chunk);
                    out.write(buf.data(), static_cast<std::streamsize>(k_Chunk));
                    written += k_Chunk;
                }
            }
            out.close();
            if (!out)
            {
                return RegError("PKG0002", "failed writing extracted file: " + Shown(rel));
            }
        }
        offset += k_Padded;
    }
    if (!sawEof)
    {
        return RegError("PKG0007", "truncated tar stream missing EOF marker");
    }
    return {};
}

auto PackTarGzDeterministic(const Fs::path& packageRoot) -> std::expected<PackedArchive, Error>
{
    std::error_code ec;
    const Fs::path k_CanonicalRoot = Fs::canonical(packageRoot, ec);
    if (ec)
    {
        return RegError("PKG0002", "cannot resolve package directory " + packageRoot.string());
    }
    const auto k_Rules = LoadGitignore(k_CanonicalRoot);

    std::vector<std::pair<std::string, Fs::path>> files;
    std::set<std::string> lowerPaths;

    for (auto it = Fs::recursive_directory_iterator(k_CanonicalRoot, ec);
         !ec && it != Fs::recursive_directory_iterator(); it.increment(ec))
    {
        const auto k_Status = it->symlink_status(ec);
        if (ec)
        {
            return RegError("PKG0002", "cannot inspect package tree while packing");
        }
        const std::string k_Rel = it->path().lexically_relative(k_CanonicalRoot).generic_string();
        const std::string k_Base = it->path().filename().string();
        const bool k_IsDir = Fs::is_directory(k_Status);
        if (BuiltinExcludedEntry(k_Rel, k_Base, k_IsDir) || GitignoredBy(k_Rules, k_Rel, k_Base, k_IsDir))
        {
            if (k_IsDir)
            {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (Fs::is_symlink(k_Status))
        {
            return RegError("PKG0001", "cannot publish package containing symlink: " + Shown(k_Rel));
        }
        if (!k_IsDir && !Fs::is_regular_file(k_Status))
        {
            return RegError("PKG0001", "cannot publish special file: " + Shown(k_Rel));
        }
        if (Fs::is_regular_file(k_Status))
        {
            const auto k_Clean = ValidateArchiveRelpath(k_Rel, false);
            if (!k_Clean)
            {
                return std::unexpected(k_Clean.error());
            }
            if (!lowerPaths.insert(AsciiLower(*k_Clean)).second)
            {
                return RegError("PKG0001", "package contains case-colliding file paths: " + Shown(*k_Clean));
            }
            files.emplace_back(*k_Clean, it->path());
        }
    }
    if (ec)
    {
        return RegError("PKG0002", "cannot walk package directory " + k_CanonicalRoot.string());
    }
    if (files.size() > k_MaxRegistryEntries)
    {
        return RegError("PKG0001", "package exceeds maximum of 4096 packed files");
    }
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b)
              {
                  return a.first < b.first;
              });

    PackedArchive packed;
    std::vector<uint8_t> tar;
    Hasher treeHasher;
    treeHasher.Update("agni-git-tree-1\n");

    for (const auto& [k_Rel, k_FullPath] : files)
    {
        const auto k_Sz = Fs::file_size(k_FullPath, ec);
        if (ec || k_Sz > k_MaxRegistrySingleFileBytes)
        {
            return RegError("PKG0001", "packed file exceeds 16 MiB limit or cannot be sized: " + Shown(k_Rel));
        }
        if (packed.m_UncompressedBytes + static_cast<size_t>(k_Sz) > k_MaxRegistryUnpackedBytes)
        {
            return RegError("PKG0001", "packed package exceeds 64 MiB uncompressed limit");
        }
        std::vector<uint8_t> data(static_cast<size_t>(k_Sz));
        std::ifstream in(k_FullPath, std::ios::binary);
        if (!in)
        {
            return RegError("PKG0002", "cannot read file for packing: " + Shown(k_Rel));
        }
        if (k_Sz > 0)
        {
            std::array<char, 65536> buf{};
            size_t got = 0;
            const size_t k_Total = static_cast<size_t>(k_Sz);
            while (got < k_Total)
            {
                const size_t k_Chunk = std::min(buf.size(), k_Total - got);
                in.read(buf.data(), static_cast<std::streamsize>(k_Chunk));
                if (!in)
                {
                    return RegError("PKG0002", "failed reading file for packing: " + Shown(k_Rel));
                }
                std::memcpy(data.data() + got, buf.data(), k_Chunk);
                got += k_Chunk;
            }
        }
        packed.m_UncompressedBytes += data.size();
        packed.m_Files.push_back(k_Rel);

        treeHasher.Update(k_Rel).Update("\0", 1).Update(std::to_string(data.size())).Update("\0", 1);
        if (!data.empty())
        {
            treeHasher.Update(data.data(), data.size());
        }

        // Split path into ustar prefix + name if possible, else emit PAX 'x' header.
        std::string_view hdrName = k_Rel;
        std::string_view hdrPrefix;
        bool needPax = false;
        if (k_Rel.size() > 100)
        {
            const auto k_Slash = k_Rel.rfind('/');
            if (k_Slash != std::string::npos && k_Slash <= 155 && k_Rel.size() - k_Slash - 1 <= 100 && k_Slash > 0)
            {
                hdrPrefix = std::string_view(k_Rel).substr(0, k_Slash);
                hdrName = std::string_view(k_Rel).substr(k_Slash + 1);
            }
            else
            {
                needPax = true;
            }
        }
        if (needPax)
        {
            std::string bodyKv;
            const std::string k_Suffix = " path=" + k_Rel + "\n";
            size_t totalLen = k_Suffix.size() + 2;
            while (std::to_string(totalLen).size() + k_Suffix.size() != totalLen)
            {
                totalLen = std::to_string(totalLen).size() + k_Suffix.size();
            }
            bodyKv = std::to_string(totalLen) + k_Suffix;
            const std::string k_PaxName = "PaxHeader/" + k_Rel.substr(0, std::min<size_t>(k_Rel.size(), 80));
            AppendTarHeader(tar, k_PaxName, {}, 'x', bodyKv.size());
            tar.insert(tar.end(), bodyKv.begin(), bodyKv.end());
            const size_t k_Pad = (512 - (bodyKv.size() % 512)) % 512;
            tar.insert(tar.end(), k_Pad, 0);
            hdrName = std::string_view(k_Rel).substr(0, 100);
            hdrPrefix = {};
        }

        AppendTarHeader(tar, hdrName, hdrPrefix, '0', data.size());
        if (!data.empty())
        {
            tar.insert(tar.end(), data.begin(), data.end());
            const size_t k_Pad = (512 - (data.size() % 512)) % 512;
            tar.insert(tar.end(), k_Pad, 0);
        }
    }
    tar.insert(tar.end(), 1024, 0);

    packed.m_TreeBlake3 = treeHasher.GetHexDigest();
    packed.m_Bytes = GzipStoredDeterministic(tar);
    if (packed.m_Bytes.size() > k_MaxRegistryArchiveBytes)
    {
        return RegError("PKG0001", "compressed package archive exceeds 10 MiB limit");
    }
    const std::string k_ArchiveText(packed.m_Bytes.begin(), packed.m_Bytes.end());
    packed.m_ArchiveSha256 = Agni::Sha256Hex(k_ArchiveText);
    return packed;
}

} // namespace Agni::Project::RegistryInternal
