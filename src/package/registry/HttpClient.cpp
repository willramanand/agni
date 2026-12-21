#include "package/registry/HttpClient.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <aclapi.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "diagnostic_render.hpp"
#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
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

constexpr unsigned k_HttpTimeoutMs = 120 * 1000;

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

auto RegistryDirId(std::string_view canonicalUrl) -> std::string
{
    return Agni::sha256_hex(canonicalUrl).substr(0, 24);
}

auto JsonTextView(const std::vector<uint8_t>& bytes) -> std::string
{
    return std::string(bytes.begin(), bytes.end());
}

auto AllowInsecureRegistry() -> bool
{
    if (const auto k_V = TryAgniEnv("ALLOW_INSECURE_REGISTRY"); k_V && *k_V)
    {
        return **k_V == "1" || AsciiLower(**k_V) == "true";
    }
    return false;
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

auto TempDirGuard::Create(const Fs::path& parent, std::string_view tag) -> std::expected<TempDirGuard, Error>
{
    std::error_code ec;
    Fs::create_directories(parent, ec);
    std::random_device rd;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        const auto k_Nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
        Fs::path cand = parent / (std::string(tag) + "-" + std::to_string(k_Nonce));
        if (Fs::create_directory(cand, ec) && !ec)
        {
            TempDirGuard guard;
            guard.m_Dir = std::move(cand);
            return guard;
        }
    }
    return RegError("PKG0002", "cannot allocate temporary directory under " + parent.string());
}

TempDirGuard::~TempDirGuard()
{
    if (!m_Dir.empty())
    {
        std::error_code ec;
        Fs::remove_all(m_Dir, ec);
        if (ec)
        {
            std::fputs("warning: failed to remove temporary registry directory\n", stderr);
        }
    }
}

auto TempDirGuard::operator=(TempDirGuard&& other) noexcept -> TempDirGuard&
{
    if (this != &other)
    {
        if (!m_Dir.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Dir, ec);
            if (ec)
            {
                std::fputs("warning: failed to remove temporary registry directory\n", stderr);
            }
        }
        m_Dir = std::move(other.m_Dir);
        other.m_Dir.clear();
    }
    return *this;
}

auto AtomicWriteText(const Fs::path& target, std::string_view content, bool ownerOnly) -> std::expected<void, Error>
{
    std::error_code ec;
    Fs::create_directories(target.parent_path(), ec);
    if (ec)
    {
        return RegError("PKG0003", "cannot create directory for " + target.string());
    }
    std::random_device rd;
    const auto k_Nonce = (static_cast<uint64_t>(rd()) << 32U) | static_cast<uint64_t>(rd());
    Fs::path tmp = target;
    tmp += ".tmp-" + std::to_string(k_Nonce);
    {
#ifndef _WIN32
        const mode_t k_Mode = ownerOnly ? 0600U : 0644U;
        const int k_OpenFlags = static_cast<int>(static_cast<unsigned>(O_WRONLY) | static_cast<unsigned>(O_CREAT) |
                                                 static_cast<unsigned>(O_EXCL));
        const int k_Fd = ::open(tmp.c_str(), k_OpenFlags, k_Mode);
        if (k_Fd < 0)
        {
            return RegError("PKG0003", "cannot stage file " + tmp.string());
        }
        size_t written = 0;
        while (written < content.size())
        {
            const ssize_t k_N = ::write(k_Fd, content.data() + written, content.size() - written);
            if (k_N <= 0)
            {
                ::close(k_Fd);
                Fs::remove(tmp, ec);
                return RegError("PKG0003", "cannot write file " + tmp.string());
            }
            written += static_cast<size_t>(k_N);
        }
        if (ownerOnly && ::fchmod(k_Fd, 0600) != 0)
        {
            ::close(k_Fd);
            Fs::remove(tmp, ec);
            return RegError("PKG0003", "cannot restrict permissions on " + tmp.string());
        }
        if (::close(k_Fd) != 0)
        {
            Fs::remove(tmp, ec);
            return RegError("PKG0003", "cannot finalize file " + tmp.string());
        }
#else
        if (ownerOnly)
        {
            HANDLE tokenHandle = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tokenHandle))
            {
                return RegError("PKG0003", "cannot query process token for credentials ACL");
            }
            DWORD needed = 0;
            GetTokenInformation(tokenHandle, TokenUser, nullptr, 0, &needed);
            std::vector<uint8_t> tokBuf(needed);
            if (needed < sizeof(TOKEN_USER) ||
                !GetTokenInformation(tokenHandle, TokenUser, tokBuf.data(), needed, &needed))
            {
                CloseHandle(tokenHandle);
                return RegError("PKG0003", "cannot query user SID for credentials ACL");
            }
            TOKEN_USER user{};
            std::memcpy(&user, tokBuf.data(), sizeof(TOKEN_USER));
            EXPLICIT_ACCESSW ea{};
            ea.grfAccessPermissions = FILE_ALL_ACCESS;
            ea.grfAccessMode = SET_ACCESS;
            ea.grfInheritance = NO_INHERITANCE;
            ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
            ea.Trustee.ptstrName = static_cast<LPWSTR>(user.User.Sid);
            PACL newDacl = nullptr;
            if (SetEntriesInAclW(1, &ea, nullptr, &newDacl) != ERROR_SUCCESS || !newDacl)
            {
                CloseHandle(tokenHandle);
                return RegError("PKG0003", "cannot build owner-only DACL for credentials file");
            }
            SECURITY_DESCRIPTOR sd{};
            if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
                !SetSecurityDescriptorDacl(&sd, TRUE, newDacl, FALSE) ||
                !SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
            {
                LocalFree(newDacl);
                CloseHandle(tokenHandle);
                return RegError("PKG0003", "cannot initialize owner-only security descriptor");
            }
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = &sd;
            sa.bInheritHandle = FALSE;
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            LocalFree(newDacl);
            CloseHandle(tokenHandle);
            if (h == INVALID_HANDLE_VALUE)
            {
                return RegError("PKG0003", "cannot create owner-only credentials file " + tmp.string());
            }
            size_t written = 0;
            while (written < content.size())
            {
                const DWORD k_Chunk = static_cast<DWORD>(std::min<size_t>(content.size() - written, size_t{64} * 1024));
                DWORD n = 0;
                if (!WriteFile(h, content.data() + written, k_Chunk, &n, nullptr) || n == 0)
                {
                    CloseHandle(h);
                    Fs::remove(tmp, ec);
                    return RegError("PKG0003", "cannot write credentials file " + tmp.string());
                }
                written += static_cast<size_t>(n);
            }
            const bool k_Flushed = FlushFileBuffers(h) != FALSE;
            const bool k_Closed = CloseHandle(h) != FALSE;
            if (!k_Flushed || !k_Closed)
            {
                Fs::remove(tmp, ec);
                return RegError("PKG0003", "cannot flush credentials file " + tmp.string());
            }
        }
        else
        {
            std::ofstream out(tmp, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                   static_cast<unsigned>(std::ios::trunc)));
            if (!out)
            {
                return RegError("PKG0003", "cannot stage file " + tmp.string());
            }
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            out.flush();
            if (!out)
            {
                out.close();
                Fs::remove(tmp, ec);
                return RegError("PKG0003", "cannot write file " + tmp.string());
            }
            out.close();
        }
#endif
    }
    if (auto published = Agni::TryPublishFile(tmp, target); !published)
    {
        Fs::remove(tmp, ec);
        return RegError("PKG0003", published.error());
    }
    return {};
}

auto CheckCredentialsPermissions(const Fs::path& credPath) -> std::expected<void, Error>
{
#ifndef _WIN32
    struct stat st{};
    if (::lstat(credPath.c_str(), &st) == 0)
    {
        if (!S_ISREG(st.st_mode))
        {
            return RegError("PKG0003",
                            "credentials file " + credPath.string() + " must be a regular file (not a symlink)");
        }
        if (st.st_uid != ::getuid())
        {
            return RegError("PKG0003", "credentials file " + credPath.string() + " is not owned by the current user");
        }
        if ((st.st_mode & 0077U) != 0U)
        {
            return RegError("PKG0003", "credentials file " + credPath.string() +
                                           " is accessible by group/others; fix with `chmod 600`");
        }
    }
#else
    (void)credPath;
#endif
    return {};
}

auto FindCurlProgram() -> std::expected<std::string, Error>
{
    if (const auto k_Chosen = AbsAgniEnvPath("CURL"))
    {
        return k_Chosen->string();
    }
#ifdef _WIN32
    constexpr char k_Sep = ';';
    constexpr const char* k_Name = "curl.exe";
#else
    constexpr char k_Sep = ':';
    constexpr const char* k_Name = "curl";
#endif
    const auto k_PathVal = TryEnvironmentValue("PATH");
    if (!k_PathVal)
    {
        return RegError("PKG0002", k_PathVal.error());
    }
    const auto k_PathEnv = k_PathVal->value_or(std::string{});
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
        const auto k_Cand = Fs::path(k_Dir) / k_Name;
        if (k_Cand.is_absolute() && Fs::is_regular_file(k_Cand, ec))
        {
            return k_Cand.string();
        }
    }
#ifdef _WIN32
    if (const auto k_Sys = AbsEnvPath("SystemRoot"))
    {
        std::error_code ec;
        const auto k_SysCurl = *k_Sys / "System32" / "curl.exe";
        if (Fs::is_regular_file(k_SysCurl, ec))
        {
            return k_SysCurl.string();
        }
    }
#endif
    return RegError("PKG0002", "registry operations require `curl` on PATH (or an absolute AGNI_CURL)");
}

auto EscapeCurlCfg(std::string_view value) -> std::expected<std::string, Error>
{
    std::string out;
    out.reserve(value.size() + 4);
    out.push_back('"');
    for (const char k_C : value)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B < 0x20 || k_B == 0x7f)
        {
            return RegError("PKG0001", "registry request value contains illegal control characters");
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

auto HttpRequest(const std::string& method, const std::string& url,
                 const std::vector<std::pair<std::string, std::string>>& headers, const std::vector<uint8_t>* reqBody,
                 size_t maxDownload) -> std::expected<HttpResponse, Error>
{
    if (!valid_registry_url(url))
    {
        return RegError("PKG0001", "invalid registry request URL: " + Shown(url));
    }
    const auto k_CurlExe = FindCurlProgram();
    if (!k_CurlExe)
    {
        return std::unexpected(k_CurlExe.error());
    }
    const auto k_CacheRoot = try_registry_cache_root();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    auto scratch = TempDirGuard::Create(*k_CacheRoot / "tmp", "http");
    if (!scratch)
    {
        return std::unexpected(scratch.error());
    }
    const Fs::path k_HdrPath = scratch->m_Dir / "headers.txt";
    const Fs::path k_OutPath = scratch->m_Dir / "body.bin";
    const Fs::path k_ReqPath = scratch->m_Dir / "req.bin";

    const auto k_EscUrl = EscapeCurlCfg(url);
    if (!k_EscUrl)
    {
        return std::unexpected(k_EscUrl.error());
    }
    const auto k_EscMethod = EscapeCurlCfg(method);
    if (!k_EscMethod)
    {
        return std::unexpected(k_EscMethod.error());
    }
    const auto k_EscHdr = EscapeCurlCfg(k_HdrPath.string());
    if (!k_EscHdr)
    {
        return std::unexpected(k_EscHdr.error());
    }
    const auto k_EscOut = EscapeCurlCfg(k_OutPath.string());
    if (!k_EscOut)
    {
        return std::unexpected(k_EscOut.error());
    }

    std::string cfg;
    cfg += "url = " + *k_EscUrl + "\n";
    cfg += "request = " + *k_EscMethod + "\n";
    cfg += "silent\nshow-error\n";
    cfg += "connect-timeout = 15\n";
    cfg += "max-time = 120\n";
    cfg += "max-redirs = 3\n";
    if (url.starts_with("http://") && AllowInsecureRegistry())
    {
        cfg += "proto = \"=http,https\"\n";
        cfg += "proto-redir = \"=http,https\"\n";
    }
    else
    {
        cfg += "proto = \"=https\"\n";
        cfg += "proto-redir = \"=https\"\n";
    }
    cfg += "max-filesize = " + std::to_string(maxDownload) + "\n";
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
    if (reqBody != nullptr)
    {
        std::ofstream reqOut(k_ReqPath, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                        static_cast<unsigned>(std::ios::trunc)));
        if (!reqOut)
        {
            return RegError("PKG0002", "cannot stage HTTP request payload");
        }
        if (!reqBody->empty())
        {
            std::array<char, 65536> buf{};
            size_t written = 0;
            while (written < reqBody->size())
            {
                const size_t k_Chunk = std::min(buf.size(), reqBody->size() - written);
                std::memcpy(buf.data(), reqBody->data() + written, k_Chunk);
                reqOut.write(buf.data(), static_cast<std::streamsize>(k_Chunk));
                written += k_Chunk;
            }
        }
        reqOut.close();
        const auto k_EscReq = EscapeCurlCfg("@" + k_ReqPath.string());
        if (!k_EscReq)
        {
            return std::unexpected(k_EscReq.error());
        }
        cfg += "data-binary = " + *k_EscReq + "\n";
    }

    static const std::vector<std::string> k_StripEnv = {"AGNI_REGISTRY_TOKEN", "CRUX_REGISTRY_TOKEN"};
    const auto k_Res =
        TryCaptureProcess({*k_CurlExe, "--config", "-"}, size_t{64} * 1024, false, k_HttpTimeoutMs, &cfg, &k_StripEnv);
    if (!k_Res)
    {
        return RegError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res.error()));
    }
    if (k_Res->m_ExitCode != 0)
    {
        return RegError("PKG0002", "HTTP request failed for " + Shown(url) + ": " + Shown(k_Res->m_Err));
    }
    HttpResponse resp;
    const std::string k_CodeStr = TrimCopy(k_Res->m_Out);
    if (!k_CodeStr.empty())
    {
        int parsedStatus = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(k_CodeStr.data(), k_CodeStr.data() + k_CodeStr.size(), parsedStatus);
        resp.m_Status = (k_Ec == std::errc{} && k_Ptr == k_CodeStr.data() + k_CodeStr.size()) ? parsedStatus : 0;
    }
    {
        std::ifstream hf(k_HdrPath, std::ios::binary);
        std::string line;
        while (std::getline(hf, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.starts_with("HTTP/"))
            {
                resp.m_Headers.clear();
                continue;
            }
            const auto k_Colon = line.find(':');
            if (k_Colon != std::string::npos)
            {
                resp.m_Headers[AsciiLower(TrimCopy(std::string_view(line).substr(0, k_Colon)))] =
                    TrimCopy(std::string_view(line).substr(k_Colon + 1));
            }
        }
    }
    {
        std::error_code ec;
        if (Fs::is_regular_file(k_OutPath, ec))
        {
            const auto k_Sz = Fs::file_size(k_OutPath, ec);
            if (ec || k_Sz > maxDownload)
            {
                return RegError("PKG0007", "registry response exceeds size limit for " + Shown(url));
            }
            resp.m_Body.resize(static_cast<size_t>(k_Sz));
            std::ifstream bf(k_OutPath, std::ios::binary);
            if (k_Sz > 0)
            {
                std::array<char, 65536> buf{};
                size_t got = 0;
                const size_t k_Total = static_cast<size_t>(k_Sz);
                while (got < k_Total && bf)
                {
                    const size_t k_Chunk = std::min(buf.size(), k_Total - got);
                    bf.read(buf.data(), static_cast<std::streamsize>(k_Chunk));
                    const auto k_Read = static_cast<size_t>(bf.gcount());
                    if (k_Read == 0)
                    {
                        break;
                    }
                    std::memcpy(resp.m_Body.data() + got, buf.data(), k_Read);
                    got += k_Read;
                }
            }
        }
    }
    return resp;
}

auto BodyErrorHint(const HttpResponse& resp) -> std::string
{
    if (resp.m_Body.empty())
    {
        return {};
    }
    const size_t k_PreviewLen = std::min(resp.m_Body.size(), size_t{4096});
    const std::string k_Text(resp.m_Body.begin(), resp.m_Body.begin() + static_cast<std::ptrdiff_t>(k_PreviewLen));
    auto parsed = Agni::Protocol::TryParseJson(k_Text);
    if (!parsed.m_Value)
    {
        return Shown(k_Text);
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
    return Shown(k_Text);
}

auto HydrateConfigJson(RegistryConfig& cfg, bool offline, bool allowRemote, bool fillApi, bool fillIndex, bool fillDl)
    -> std::expected<void, Error>
{
    if (!fillApi && !fillIndex && !fillDl)
    {
        return {};
    }
    const auto k_CacheRoot = try_registry_cache_root();
    if (!k_CacheRoot)
    {
        return std::unexpected(k_CacheRoot.error());
    }
    const Fs::path k_CacheDir = *k_CacheRoot / RegistryDirId(cfg.canonical_url);
    const Fs::path k_CachedCfgFile = k_CacheDir / "config.json";
    std::string jsonText;

    const auto k_ApplyJson = [&](const std::string& raw) -> std::expected<bool, Error>
    {
        auto parsed = Agni::Protocol::TryParseJson(raw);
        if (!parsed.m_Value || !parsed.m_Value->IsObject())
        {
            return false;
        }
        const auto& j = *parsed.m_Value;
        if (fillApi)
        {
            if (const auto* api = j.StringAt("api"); api && !api->empty())
            {
                if (!valid_registry_url(*api))
                {
                    return RegError("PKG0001", "registry config.json contains invalid api URL");
                }
                cfg.api_url = canonical_registry_url(*api);
            }
        }
        if (fillIndex)
        {
            if (const auto* idx = j.StringAt("index"); idx && !idx->empty())
            {
                if (!valid_registry_url(*idx))
                {
                    return RegError("PKG0001", "registry config.json contains invalid index URL");
                }
                cfg.index_url = canonical_registry_url(*idx);
            }
        }
        if (fillDl)
        {
            if (const auto* dl = j.StringAt("dl"); dl && !dl->empty())
            {
                if (!valid_registry_url(*dl))
                {
                    return RegError("PKG0001", "registry config.json contains invalid dl URL");
                }
                cfg.dl_url = canonical_registry_url(*dl);
            }
        }
        return true;
    };

    if (!offline && allowRemote)
    {
        const auto k_Resp = HttpRequest("GET", cfg.canonical_url + "/config.json", {}, nullptr, size_t{256} * 1024);
        if (!k_Resp)
        {
            if (k_Resp.error().m_Code == "PKG0001")
            {
                return std::unexpected(k_Resp.error());
            }
        }
        else if (k_Resp->m_Status == 200 && !k_Resp->m_Body.empty())
        {
            jsonText = JsonTextView(k_Resp->m_Body);
            const auto k_Applied = k_ApplyJson(jsonText);
            if (!k_Applied)
            {
                return std::unexpected(k_Applied.error());
            }
            if (*k_Applied)
            {
                if (auto wrote = AtomicWriteText(k_CachedCfgFile, jsonText, false); !wrote)
                {
                    if (wrote.error().m_Code == "PKG0001")
                    {
                        return std::unexpected(wrote.error());
                    }
                }
                return {};
            }
        }
    }
    std::error_code ec;
    if (Fs::is_regular_file(k_CachedCfgFile, ec))
    {
        const std::ifstream k_F(k_CachedCfgFile, std::ios::binary);
        std::ostringstream ss;
        ss << k_F.rdbuf();
        const auto k_Applied = k_ApplyJson(ss.str());
        if (!k_Applied)
        {
            return std::unexpected(k_Applied.error());
        }
    }
    return {};
}

} // namespace Agni::Project::RegistryInternal
