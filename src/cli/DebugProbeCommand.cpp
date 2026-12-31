#include "cli/DebugProbeCommand.hpp"

#include "NativeTools.hpp"
#include "package/Discovery.hpp"
#include "package/Workspace.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Protocol::Json;

constexpr unsigned k_DefaultTimeoutMs = 15000;
constexpr unsigned k_BuildTimeoutMs = 120000;
constexpr uint32_t k_MaxMemReadLen = 65536;
constexpr size_t k_MaxDapMessageBytes = size_t{16} * 1024 * 1024;
constexpr size_t k_MaxStackFrames = 64;
constexpr size_t k_MaxRegisters = 512;

struct BreakSpec
{
    std::string m_File;
    int64_t m_Line = 0;
};

struct MemSpec
{
    std::string m_Raw;
    std::string m_Expr;
    uint32_t m_Length = 0;
};

struct ProbeOptions
{
    std::string m_Target;
    std::vector<BreakSpec> m_Breaks;
    std::vector<std::string> m_Evals;
    std::vector<MemSpec> m_MemSpecs;
    std::vector<std::string> m_ProgramArgs;
    std::string m_ManifestPath;
    std::string m_TargetTriple;
    unsigned m_TimeoutMs = k_DefaultTimeoutMs;
    bool m_WantRegs = false;
    bool m_WantStack = false;
    bool m_Json = false;
    bool m_Help = false;
};

auto ToLowerAscii(std::string_view input) -> std::string
{
    std::string out;
    out.reserve(input.size());
    for (const char k_Ch : input)
    {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(k_Ch))));
    }
    return out;
}

auto EqualsIgnoreCase(std::string_view a, std::string_view b) -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
        {
            return false;
        }
    }
    return true;
}

auto StartsWithIgnoreCase(std::string_view text, std::string_view prefix) -> bool
{
    return text.size() >= prefix.size() && EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

auto EndsWithIgnoreCase(std::string_view text, std::string_view suffix) -> bool
{
    return text.size() >= suffix.size() && EqualsIgnoreCase(text.substr(text.size() - suffix.size()), suffix);
}

auto TrimAscii(std::string_view text) -> std::string_view
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0)
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0)
    {
        text.remove_suffix(1);
    }
    return text;
}

auto PathToUtf8(const Fs::path& path) -> std::string
{
    const auto k_U8 = path.u8string();
    std::string out;
    out.reserve(k_U8.size());
    for (const char8_t k_Ch : k_U8)
    {
        out.push_back(static_cast<char>(k_Ch));
    }
    return out;
}

#ifndef _WIN32
auto PathToGenericUtf8(const Fs::path& path) -> std::string
{
    const auto k_U8 = path.generic_u8string();
    std::string out;
    out.reserve(k_U8.size());
    for (const char8_t k_Ch : k_U8)
    {
        out.push_back(static_cast<char>(k_Ch));
    }
    return out;
}
#endif

auto NormalizeSourcePath(std::string_view rawPath) -> std::string
{
    const Fs::path k_Input(rawPath);
    std::error_code ec;
    const Fs::path k_Abs = Fs::absolute(k_Input, ec);
    if (!ec)
    {
        const Fs::path k_Canon = Fs::weakly_canonical(k_Abs, ec);
        if (!ec && !k_Canon.empty())
        {
            return PathToUtf8(k_Canon);
        }
        return PathToUtf8(k_Abs);
    }
    return std::string(rawPath);
}

auto ParsePositiveU64(std::string_view text) -> std::optional<uint64_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    uint64_t value = 0;
    const char* const k_Begin = text.data();
    const char* const k_End = k_Begin + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, value);
    if (k_Ec != std::errc{} || k_Ptr != k_End || value == 0)
    {
        return std::nullopt;
    }
    return value;
}

auto ParseBreakSpec(std::string_view spec, BreakSpec& out, std::string& error) -> bool
{
    const size_t k_Colon = spec.rfind(':');
    if (k_Colon == std::string_view::npos || k_Colon == 0 || k_Colon + 1 >= spec.size())
    {
        error = "--break expects FILE:LINE (got '" + std::string(spec) + "')";
        return false;
    }
    const std::string_view k_File = spec.substr(0, k_Colon);
    const std::string_view k_LineText = spec.substr(k_Colon + 1);
    const auto k_Line = ParsePositiveU64(k_LineText);
    if (!k_Line || *k_Line > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))
    {
        error = "--break line must be a positive integer (got '" + std::string(k_LineText) + "')";
        return false;
    }
    out.m_File = NormalizeSourcePath(k_File);
    out.m_Line = static_cast<int64_t>(*k_Line);
    return true;
}

auto ParseMemSpec(std::string_view spec, MemSpec& out, std::string& error) -> bool
{
    const size_t k_Colon = spec.rfind(':');
    if (k_Colon == std::string_view::npos || k_Colon == 0 || k_Colon + 1 >= spec.size())
    {
        error = "--mem expects EXPR:LEN (got '" + std::string(spec) + "')";
        return false;
    }
    const std::string_view k_Expr = TrimAscii(spec.substr(0, k_Colon));
    const std::string_view k_LenText = spec.substr(k_Colon + 1);
    if (k_Expr.empty())
    {
        error = "--mem expression cannot be empty";
        return false;
    }
    const auto k_Len = ParsePositiveU64(k_LenText);
    if (!k_Len || *k_Len > k_MaxMemReadLen)
    {
        error = "--mem length must be in 1.." + std::to_string(k_MaxMemReadLen);
        return false;
    }
    out.m_Raw = std::string(spec);
    out.m_Expr = std::string(k_Expr);
    out.m_Length = static_cast<uint32_t>(*k_Len);
    return true;
}

void PrintUsage(std::ostream& out)
{
    out << "usage: " << Agni::k_ToolName
        << " debug-probe <target|file> [--break FILE:LINE...] [--eval EXPR...] [--regs]\n"
        << "       [--mem EXPR:LEN...] [--stack] [--timeout-ms N] [--format json|text]\n"
        << "       [--manifest-path PATH] [--target TRIPLE] [--args ... | -- <prog-args...>]\n";
}

auto ParseArgs(int argc, char* const* argv, ProbeOptions& opts, std::string& error) -> bool
{
    const auto k_NextValue = [&](int& idx, std::string_view flag) -> std::optional<std::string_view>
    {
        if (idx + 1 >= argc)
        {
            error = "missing value for " + std::string(flag);
            return std::nullopt;
        }
        ++idx;
        return std::string_view(argv[idx]);
    };

    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--")
        {
            for (int j = i + 1; j < argc; ++j)
            {
                opts.m_ProgramArgs.emplace_back(argv[j]);
            }
            break;
        }
        if (k_Arg == "--args")
        {
            for (int j = i + 1; j < argc; ++j)
            {
                opts.m_ProgramArgs.emplace_back(argv[j]);
            }
            break;
        }
        if (k_Arg == "--help" || k_Arg == "-h")
        {
            opts.m_Help = true;
            return true;
        }
        if (k_Arg == "--regs")
        {
            opts.m_WantRegs = true;
            continue;
        }
        if (k_Arg == "--stack")
        {
            opts.m_WantStack = true;
            continue;
        }
        if (k_Arg == "--break" || k_Arg.starts_with("--break="))
        {
            const auto k_Val = k_Arg == "--break" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(8));
            if (!k_Val)
            {
                return false;
            }
            BreakSpec spec;
            if (!ParseBreakSpec(*k_Val, spec, error))
            {
                return false;
            }
            opts.m_Breaks.push_back(std::move(spec));
            continue;
        }
        if (k_Arg == "--eval" || k_Arg.starts_with("--eval="))
        {
            const auto k_Val = k_Arg == "--eval" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(7));
            if (!k_Val)
            {
                return false;
            }
            if (k_Val->empty())
            {
                error = "--eval expression cannot be empty";
                return false;
            }
            opts.m_Evals.emplace_back(*k_Val);
            continue;
        }
        if (k_Arg == "--mem" || k_Arg.starts_with("--mem="))
        {
            const auto k_Val = k_Arg == "--mem" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(6));
            if (!k_Val)
            {
                return false;
            }
            MemSpec spec;
            if (!ParseMemSpec(*k_Val, spec, error))
            {
                return false;
            }
            opts.m_MemSpecs.push_back(std::move(spec));
            continue;
        }
        if (k_Arg == "--timeout-ms" || k_Arg.starts_with("--timeout-ms="))
        {
            const auto k_Val = k_Arg == "--timeout-ms" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(13));
            if (!k_Val)
            {
                return false;
            }
            const auto k_Ms = ParsePositiveU64(*k_Val);
            if (!k_Ms || *k_Ms > static_cast<uint64_t>(std::numeric_limits<unsigned>::max()))
            {
                error = "--timeout-ms must be a positive integer";
                return false;
            }
            opts.m_TimeoutMs = static_cast<unsigned>(*k_Ms);
            continue;
        }
        if (k_Arg == "--format" || k_Arg.starts_with("--format="))
        {
            const auto k_Val = k_Arg == "--format" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(9));
            if (!k_Val)
            {
                return false;
            }
            if (*k_Val == "json")
            {
                opts.m_Json = true;
            }
            else if (*k_Val == "text")
            {
                opts.m_Json = false;
            }
            else
            {
                error = "--format expects 'json' or 'text'";
                return false;
            }
            continue;
        }
        if (k_Arg == "--manifest-path" || k_Arg.starts_with("--manifest-path="))
        {
            const auto k_Val = k_Arg == "--manifest-path" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(16));
            if (!k_Val)
            {
                return false;
            }
            opts.m_ManifestPath = std::string(*k_Val);
            continue;
        }
        if (k_Arg == "--target" || k_Arg.starts_with("--target="))
        {
            const auto k_Val = k_Arg == "--target" ? k_NextValue(i, k_Arg) : std::optional(k_Arg.substr(9));
            if (!k_Val)
            {
                return false;
            }
            opts.m_TargetTriple = std::string(*k_Val);
            continue;
        }
        if (k_Arg.starts_with('-'))
        {
            error = "unknown option: " + std::string(k_Arg);
            return false;
        }
        if (!opts.m_Target.empty())
        {
            error = "unexpected extra positional argument: " + std::string(k_Arg);
            return false;
        }
        opts.m_Target = std::string(k_Arg);
    }

    if (opts.m_Target.empty())
    {
        error = "missing <target|file> argument";
        return false;
    }
    return true;
}

class TempDirGuard
{
public:
    TempDirGuard() = default;
    ~TempDirGuard()
    {
        if (!m_Path.empty())
        {
            std::error_code ec;
            Fs::remove_all(m_Path, ec);
        }
    }
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
    TempDirGuard(TempDirGuard&& other) noexcept : m_Path(std::move(other.m_Path))
    {
        other.m_Path.clear();
    }
    auto operator=(TempDirGuard&& other) noexcept -> TempDirGuard&
    {
        if (this != &other)
        {
            if (!m_Path.empty())
            {
                std::error_code ec;
                Fs::remove_all(m_Path, ec);
            }
            m_Path = std::move(other.m_Path);
            other.m_Path.clear();
        }
        return *this;
    }

    auto Create() -> bool
    {
        static std::atomic<uint64_t> counter{0};
        std::error_code ec;
        const Fs::path k_Root = Fs::temp_directory_path(ec);
        if (ec || k_Root.empty())
        {
            return false;
        }
        const uint64_t k_Seq = counter.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
        const uint64_t k_Pid = static_cast<uint64_t>(GetCurrentProcessId());
#else
        const uint64_t k_Pid = static_cast<uint64_t>(getpid());
#endif
        const uint64_t k_Stamp = static_cast<uint64_t>(Clock::now().time_since_epoch().count());
        m_Path = k_Root / ("agni-debug-probe-" + std::to_string(k_Pid) + "-" + std::to_string(k_Stamp) + "-" +
                           std::to_string(k_Seq));
        Fs::create_directories(m_Path, ec);
        return !ec && Fs::is_directory(m_Path, ec);
    }

    [[nodiscard]]
    auto Path() const noexcept -> const Fs::path&
    {
        return m_Path;
    }

private:
    Fs::path m_Path;
};

#ifndef _WIN32
auto FindLldbFormatterScript() -> std::optional<Fs::path>
{
    std::error_code ec;
    if (const auto k_Exe = Agni::TryExecutablePath(); k_Exe && k_Exe->has_parent_path())
    {
        const Fs::path k_ExeDir = k_Exe->parent_path();
        const std::array<Fs::path, 3> k_Candidates = {
            k_ExeDir / ".." / "share" / "agni" / "debug" / "agni_lldb.py",
            k_ExeDir / "debug" / "agni_lldb.py",
            k_ExeDir / "agni_lldb.py",
        };
        for (const auto& candidate : k_Candidates)
        {
            if (Fs::is_regular_file(candidate, ec))
            {
                const Fs::path k_Canon = Fs::canonical(candidate, ec);
                return ec ? candidate : k_Canon;
            }
        }
        Fs::path cur = k_ExeDir;
        for (int depth = 0; depth < 5; ++depth)
        {
            const Fs::path k_Probe = cur / "runtime" / "debug" / "agni_lldb.py";
            if (Fs::is_regular_file(k_Probe, ec))
            {
                const Fs::path k_Canon = Fs::canonical(k_Probe, ec);
                return ec ? k_Probe : k_Canon;
            }
            if (!cur.has_parent_path() || cur.parent_path() == cur)
            {
                break;
            }
            cur = cur.parent_path();
        }
    }
    const Fs::path k_CwdProbe = Fs::current_path(ec) / "runtime" / "debug" / "agni_lldb.py";
    if (!ec && Fs::is_regular_file(k_CwdProbe, ec))
    {
        const Fs::path k_Canon = Fs::canonical(k_CwdProbe, ec);
        return ec ? k_CwdProbe : k_Canon;
    }
    return std::nullopt;
}
#endif

auto IsExistingExecutable(const Fs::path& path) -> bool
{
    std::error_code ec;
    if (!Fs::is_regular_file(path, ec))
    {
        return false;
    }
    const std::string k_Name = PathToUtf8(path.filename());
    if (EndsWithIgnoreCase(k_Name, ".agni") || EqualsIgnoreCase(k_Name, "agni.toml"))
    {
        return false;
    }
#ifdef _WIN32
    return EndsWithIgnoreCase(k_Name, ".exe");
#else
    const auto k_Perms = Fs::status(path, ec).permissions();
    if (ec)
    {
        return false;
    }
    constexpr auto k_ExecMask = Fs::perms::owner_exec | Fs::perms::group_exec | Fs::perms::others_exec;
    return (k_Perms & k_ExecMask) != Fs::perms::none;
#endif
}

auto MakeEmptyResultJson(const std::string& target, const std::string& stopReason) -> Json
{
    auto root = Json::Object();
    root.Set("schema_version", Json::String("1.0"));
    root.Set("target", Json::String(target));
    root.Set("stop_reason", Json::String(stopReason));
    auto loc = Json::Object();
    loc.Set("file", Json::String(""));
    loc.Set("line", Json::Number(0));
    loc.Set("function", Json::String(""));
    root.Set("location", std::move(loc));
    root.Set("locals", Json::Array());
    root.Set("eval", Json::Array());
    root.Set("registers", Json::Array());
    root.Set("memory", Json::Array());
    root.Set("stack", Json::Array());
    return root;
}

void EmitError(const ProbeOptions& opts, const std::string& message, const std::string& buildOutput = {})
{
    if (opts.m_Json)
    {
        auto root = MakeEmptyResultJson(opts.m_Target, "error");
        root.Set("error", Json::String(message));
        if (!buildOutput.empty())
        {
            root.Set("build_output", Json::String(buildOutput));
        }
        std::cout << root.Dump() << '\n';
        return;
    }
    std::cerr << Agni::k_ToolName << ": error: " << message << '\n';
    if (!buildOutput.empty())
    {
        std::cerr << buildOutput << '\n';
    }
}

void EmitTextResult(const Json& result)
{
    const std::string* const k_Target = result.StringAt("target");
    const std::string* const k_Reason = result.StringAt("stop_reason");
    std::cout << "target: " << (k_Target ? *k_Target : "") << '\n';
    std::cout << "stop_reason: " << (k_Reason ? *k_Reason : "") << '\n';
    if (const Json* const k_Loc = result.Get("location"); k_Loc && k_Loc->IsObject())
    {
        const std::string* const k_File = k_Loc->StringAt("file");
        const auto k_Line = k_Loc->IntegerAt("line").value_or(0);
        const std::string* const k_Func = k_Loc->StringAt("function");
        std::cout << "location: " << (k_File ? *k_File : "") << ':' << k_Line << " (" << (k_Func ? *k_Func : "")
                  << ")\n";
    }
    if (const Json* const k_Locals = result.Get("locals");
        k_Locals && k_Locals->IsArray() && !k_Locals->Items().empty())
    {
        std::cout << "locals:\n";
        for (const auto& item : k_Locals->Items())
        {
            const std::string* const k_Name = item.StringAt("name");
            const std::string* const k_Type = item.StringAt("type");
            const std::string* const k_Val = item.StringAt("value");
            std::cout << "  " << (k_Name ? *k_Name : "") << ": " << (k_Type ? *k_Type : "") << " = "
                      << (k_Val ? *k_Val : "") << '\n';
        }
    }
    if (const Json* const k_Eval = result.Get("eval"); k_Eval && k_Eval->IsArray() && !k_Eval->Items().empty())
    {
        std::cout << "eval:\n";
        for (const auto& item : k_Eval->Items())
        {
            const std::string* const k_Expr = item.StringAt("expr");
            const std::string* const k_Val = item.StringAt("value");
            const std::string* const k_Err = item.StringAt("error");
            if (k_Err)
            {
                std::cout << "  " << (k_Expr ? *k_Expr : "") << " => error: " << *k_Err << '\n';
            }
            else
            {
                std::cout << "  " << (k_Expr ? *k_Expr : "") << " = " << (k_Val ? *k_Val : "") << '\n';
            }
        }
    }
    if (const Json* const k_Regs = result.Get("registers"); k_Regs && k_Regs->IsArray() && !k_Regs->Items().empty())
    {
        std::cout << "registers:\n";
        for (const auto& item : k_Regs->Items())
        {
            const std::string* const k_Name = item.StringAt("name");
            const std::string* const k_Val = item.StringAt("value");
            std::cout << "  " << (k_Name ? *k_Name : "") << " = " << (k_Val ? *k_Val : "") << '\n';
        }
    }
    if (const Json* const k_Mem = result.Get("memory"); k_Mem && k_Mem->IsArray() && !k_Mem->Items().empty())
    {
        std::cout << "memory:\n";
        for (const auto& item : k_Mem->Items())
        {
            const std::string* const k_Expr = item.StringAt("expr");
            const std::string* const k_Addr = item.StringAt("address");
            const std::string* const k_Hex = item.StringAt("hex");
            std::cout << "  " << (k_Expr ? *k_Expr : "") << " @ " << (k_Addr ? *k_Addr : "") << ": "
                      << (k_Hex ? *k_Hex : "") << '\n';
        }
    }
    if (const Json* const k_Stack = result.Get("stack"); k_Stack && k_Stack->IsArray() && !k_Stack->Items().empty())
    {
        std::cout << "stack:\n";
        for (const auto& item : k_Stack->Items())
        {
            const auto k_Idx = item.IntegerAt("index").value_or(0);
            const std::string* const k_Func = item.StringAt("function");
            const std::string* const k_File = item.StringAt("file");
            const auto k_Line = item.IntegerAt("line").value_or(0);
            std::cout << "  #" << k_Idx << ' ' << (k_Func ? *k_Func : "") << " at " << (k_File ? *k_File : "") << ':'
                      << k_Line << '\n';
        }
    }
}

auto DecodeBase64(std::string_view input) -> std::vector<uint8_t>
{
    const auto k_Val = [](unsigned char c) -> int
    {
        if (c >= 'A' && c <= 'Z')
        {
            return c - 'A';
        }
        if (c >= 'a' && c <= 'z')
        {
            return c - 'a' + 26;
        }
        if (c >= '0' && c <= '9')
        {
            return c - '0' + 52;
        }
        if (c == '+')
        {
            return 62;
        }
        if (c == '/')
        {
            return 63;
        }
        return -1;
    };

    std::vector<uint8_t> out;
    out.reserve((input.size() * 3) / 4);
    uint32_t acc = 0;
    int bits = -8;
    for (const char k_Ch : input)
    {
        if (k_Ch == '=')
        {
            break;
        }
        const int k_Digit = k_Val(static_cast<unsigned char>(k_Ch));
        if (k_Digit < 0)
        {
            continue;
        }
        acc = (acc << 6U) | static_cast<uint32_t>(k_Digit);
        bits += 6;
        if (bits >= 0)
        {
            out.push_back(static_cast<uint8_t>((acc >> static_cast<unsigned>(bits)) & 0xFFU));
            bits -= 8;
        }
    }
    return out;
}

auto BytesToHex(const std::vector<uint8_t>& bytes) -> std::string
{
    static constexpr char k_Hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const uint8_t k_B : bytes)
    {
        out.push_back(k_Hex[(static_cast<unsigned>(k_B) >> 4U) & 0x0FU]);
        out.push_back(k_Hex[static_cast<unsigned>(k_B) & 0x0FU]);
    }
    return out;
}

auto ResolveManifestForTarget(const ProbeOptions& opts, Fs::path& outManifest, std::string& error) -> bool
{
    std::error_code ec;
    const Fs::path k_TargetPath(opts.m_Target);
    const Fs::path k_Cwd = Fs::current_path(ec);
    const bool k_IsDir = Fs::is_directory(k_TargetPath, ec);
    const bool k_IsManifestFile =
        EqualsIgnoreCase(PathToUtf8(k_TargetPath.filename()), "agni.toml") && Fs::is_regular_file(k_TargetPath, ec);

    const auto k_MatchWorkspaceMember = [&](const Fs::path& startPath, std::string_view pkgName,
                                            Fs::path& matched) -> bool
    {
        const auto k_Root = Agni::Project::TryDiscover(startPath);
        if (!k_Root)
        {
            return false;
        }
        const auto k_Scope = Agni::Project::Internal::FindLockScope(*k_Root);
        if (k_Scope)
        {
            for (const auto& member : k_Scope->m_Members)
            {
                const auto k_Name = Agni::Project::TryManifestPackageName(member);
                if ((k_Name && *k_Name == pkgName) || PathToUtf8(member.filename()) == pkgName)
                {
                    if (const auto k_File = Agni::Project::FindManifestFile(member))
                    {
                        matched = *k_File;
                        return true;
                    }
                }
            }
        }
        const auto k_RootName = Agni::Project::TryManifestPackageName(*k_Root);
        if ((k_RootName && *k_RootName == pkgName) || PathToUtf8(k_Root->filename()) == pkgName)
        {
            if (const auto k_File = Agni::Project::FindManifestFile(*k_Root))
            {
                matched = *k_File;
                return true;
            }
        }
        return false;
    };

    if (!opts.m_ManifestPath.empty())
    {
        const Fs::path k_Explicit(opts.m_ManifestPath);
        if (Fs::is_directory(k_Explicit, ec))
        {
            if (!k_IsDir && !k_IsManifestFile && opts.m_Target != "." &&
                k_MatchWorkspaceMember(k_Explicit, opts.m_Target, outManifest))
            {
                return true;
            }
            if (const auto k_File = Agni::Project::FindManifestFile(k_Explicit))
            {
                outManifest = *k_File;
                return true;
            }
            outManifest = k_Explicit / "agni.toml";
            return true;
        }
        if (!k_IsDir && !k_IsManifestFile && opts.m_Target != "." &&
            k_MatchWorkspaceMember(k_Explicit, opts.m_Target, outManifest))
        {
            return true;
        }
        outManifest = k_Explicit;
        return true;
    }

    if (k_IsManifestFile)
    {
        outManifest = k_TargetPath;
        return true;
    }
    if (k_IsDir)
    {
        if (const auto k_File = Agni::Project::FindManifestFile(k_TargetPath))
        {
            outManifest = *k_File;
            return true;
        }
        outManifest = k_TargetPath / "agni.toml";
        return true;
    }

    // Package target name: check local subdir first, then workspace/project manifest.
    if (!k_Cwd.empty())
    {
        const Fs::path k_Subdir = k_Cwd / k_TargetPath;
        if (Fs::is_directory(k_Subdir, ec))
        {
            if (const auto k_File = Agni::Project::FindManifestFile(k_Subdir))
            {
                outManifest = *k_File;
                return true;
            }
        }
        if (k_MatchWorkspaceMember(k_Cwd, opts.m_Target, outManifest))
        {
            return true;
        }
    }

    error = "could not resolve target '" + opts.m_Target +
            "' (not an .agni file, executable, directory, or project/workspace package)";
    return false;
}

auto BuildTargetBinary(const ProbeOptions& opts, TempDirGuard& tempDir, Fs::path& outBinary, std::string& error,
                       std::string& buildOutput) -> bool
{
    const Fs::path k_TargetPath(opts.m_Target);
    std::error_code ec;

    if (IsExistingExecutable(k_TargetPath))
    {
        const Fs::path k_Abs = Fs::absolute(k_TargetPath, ec);
        outBinary = ec ? k_TargetPath : k_Abs;
        const Fs::path k_Canon = Fs::weakly_canonical(outBinary, ec);
        if (!ec && !k_Canon.empty())
        {
            outBinary = k_Canon;
        }
        return true;
    }

    const auto k_SelfExe = Agni::TryExecutablePath();
    if (!k_SelfExe || k_SelfExe->empty())
    {
        error = "failed to resolve current agni executable path";
        return false;
    }

    const bool k_IsAgniFile = EndsWithIgnoreCase(opts.m_Target, ".agni") && Fs::is_regular_file(k_TargetPath, ec);
    Fs::path manifestPath;
    if (!k_IsAgniFile && !ResolveManifestForTarget(opts, manifestPath, error))
    {
        return false;
    }

    if (!tempDir.Create())
    {
        error = "failed to create temporary directory for debug build";
        return false;
    }

#ifdef _WIN32
    outBinary = tempDir.Path() / "debug_probe_target.exe";
#else
    outBinary = tempDir.Path() / "debug_probe_target";
#endif

    std::vector<std::string> buildArgs;
    buildArgs.push_back(PathToUtf8(*k_SelfExe));
    buildArgs.emplace_back("build");
    if (k_IsAgniFile)
    {
        buildArgs.push_back(PathToUtf8(k_TargetPath));
    }
    else
    {
        buildArgs.emplace_back("--manifest-path");
        buildArgs.push_back(PathToUtf8(manifestPath));
    }

    buildArgs.emplace_back("--debug=full");
    if (!opts.m_TargetTriple.empty())
    {
        buildArgs.emplace_back("--target");
        buildArgs.push_back(opts.m_TargetTriple);
    }
    buildArgs.emplace_back("-o");
    buildArgs.push_back(PathToUtf8(outBinary));

    const auto k_BuildRes = Agni::TryCaptureProcess(buildArgs, size_t{1} << 20U, false, k_BuildTimeoutMs);
    if (!k_BuildRes)
    {
        error = "failed to invoke agni build: " + k_BuildRes.error();
        return false;
    }
    if (k_BuildRes->m_ExitCode != 0)
    {
        buildOutput = k_BuildRes->m_Err;
        if (!k_BuildRes->m_Out.empty())
        {
            if (!buildOutput.empty() && buildOutput.back() != '\n')
            {
                buildOutput.push_back('\n');
            }
            buildOutput += k_BuildRes->m_Out;
        }
        error = "debug build failed with exit code " + std::to_string(k_BuildRes->m_ExitCode);
        return false;
    }
    if (!Fs::is_regular_file(outBinary, ec))
    {
        error = "debug build did not produce executable: " + PathToUtf8(outBinary);
        return false;
    }
    const Fs::path k_Canon = Fs::weakly_canonical(outBinary, ec);
    if (!ec && !k_Canon.empty())
    {
        outBinary = k_Canon;
    }
    return true;
}

enum class ReadStatus
{
    Ok,
    Eof,
    Timeout,
};

#ifdef _WIN32
auto QuoteWinArg(std::wstring_view arg) -> std::wstring
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos)
    {
        return std::wstring(arg);
    }
    std::wstring out;
    out.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t k_Ch : arg)
    {
        if (k_Ch == L'\\')
        {
            ++backslashes;
        }
        else if (k_Ch == L'"')
        {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        }
        else
        {
            out.append(backslashes, L'\\');
            out.push_back(k_Ch);
            backslashes = 0;
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

auto WinGetEnv(const wchar_t* name) -> std::wstring
{
    const DWORD k_Needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (k_Needed == 0)
    {
        return {};
    }
    std::wstring buf(k_Needed, L'\0');
    const DWORD k_Got = GetEnvironmentVariableW(name, buf.data(), k_Needed);
    if (k_Got == 0 || k_Got >= k_Needed)
    {
        return {};
    }
    buf.resize(k_Got);
    return buf;
}

auto DirHasPython3Dll(const Fs::path& dir) -> bool
{
    if (dir.empty())
    {
        return false;
    }
    std::error_code ec;
    return Fs::is_regular_file(dir / L"python3.dll", ec);
}

auto FindWindowsPythonDir(const Fs::path& lldbDapPath) -> Fs::path
{
    for (const wchar_t* var : {L"AGNI_PYTHON_HOME", L"PYTHONHOME"})
    {
        const std::wstring k_Val = WinGetEnv(var);
        if (!k_Val.empty() && DirHasPython3Dll(Fs::path(k_Val)))
        {
            return Fs::path(k_Val);
        }
    }
    if (lldbDapPath.has_parent_path() && DirHasPython3Dll(lldbDapPath.parent_path()))
    {
        return lldbDapPath.parent_path();
    }
    const std::wstring k_PathEnv = WinGetEnv(L"PATH");
    size_t pos = 0;
    while (pos <= k_PathEnv.size())
    {
        const size_t k_Semi = k_PathEnv.find(L';', pos);
        const std::wstring_view k_Part = k_Semi == std::wstring::npos
                                             ? std::wstring_view(k_PathEnv).substr(pos)
                                             : std::wstring_view(k_PathEnv).substr(pos, k_Semi - pos);
        if (!k_Part.empty() && DirHasPython3Dll(Fs::path(k_Part)))
        {
            return Fs::path(k_Part);
        }
        if (k_Semi == std::wstring::npos)
        {
            break;
        }
        pos = k_Semi + 1;
    }

    std::error_code ec;
    const auto k_ScanParent = [&](const Fs::path& parent) -> Fs::path
    {
        if (parent.empty() || !Fs::is_directory(parent, ec))
        {
            return {};
        }
        Fs::path best;
        for (const auto& entry : Fs::directory_iterator(parent, ec))
        {
            if (ec || !entry.is_directory(ec))
            {
                continue;
            }
            const std::string k_Name = ToLowerAscii(PathToUtf8(entry.path().filename()));
            if (k_Name.starts_with("python3") && DirHasPython3Dll(entry.path()))
            {
                if (best.empty() || entry.path() > best)
                {
                    best = entry.path();
                }
            }
        }
        return best;
    };

    const std::wstring k_LocalAppData = WinGetEnv(L"LOCALAPPDATA");
    if (!k_LocalAppData.empty())
    {
        if (auto found = k_ScanParent(Fs::path(k_LocalAppData) / L"Programs" / L"Python"); !found.empty())
        {
            return found;
        }
    }
    const std::wstring k_ProgramFiles = WinGetEnv(L"ProgramFiles");
    if (!k_ProgramFiles.empty())
    {
        if (auto found = k_ScanParent(Fs::path(k_ProgramFiles)); !found.empty())
        {
            return found;
        }
    }
    if (auto found = k_ScanParent(Fs::path(L"C:\\")); !found.empty())
    {
        return found;
    }

    // Fallback handles Windows Store Python, pyenv, conda, uv, etc.
    const std::vector<std::string> k_Query = {"python", "-c", "import sys; print(sys.base_prefix)"};
    if (const auto k_Res = Agni::TryCaptureProcess(k_Query, 4096, false, 2000); k_Res && k_Res->m_ExitCode == 0)
    {
        const std::string_view k_Dir = TrimAscii(k_Res->m_Out);
        if (!k_Dir.empty())
        {
            const Fs::path k_Candidate(k_Dir);
            if (DirHasPython3Dll(k_Candidate))
            {
                return k_Candidate;
            }
        }
    }
    return {};
}

auto ToLowerWide(std::wstring_view text) -> std::wstring
{
    std::wstring out;
    out.reserve(text.size());
    for (const wchar_t k_Ch : text)
    {
        out.push_back(static_cast<wchar_t>(std::towlower(static_cast<std::wint_t>(k_Ch))));
    }
    return out;
}

auto BuildLldbDapEnvironment(const Fs::path& lldbDapPath) -> std::optional<std::vector<wchar_t>>
{
    const Fs::path k_PyDir = FindWindowsPythonDir(lldbDapPath);
    if (k_PyDir.empty())
    {
        return std::nullopt;
    }
    LPWCH rawEnv = GetEnvironmentStringsW();
    if (rawEnv == nullptr)
    {
        return std::nullopt;
    }

    std::vector<std::pair<std::wstring, std::wstring>> vars;
    for (const wchar_t* ptr = rawEnv; *ptr != L'\0';)
    {
        const std::wstring_view k_Entry(ptr);
        ptr += k_Entry.size() + 1;
        const size_t k_Eq = k_Entry.find(L'=');
        if (k_Eq == std::wstring_view::npos || k_Eq == 0)
        {
            continue;
        }
        vars.emplace_back(k_Entry.substr(0, k_Eq), k_Entry.substr(k_Eq + 1));
    }
    FreeEnvironmentStringsW(rawEnv);

    const std::wstring k_PyWide = k_PyDir.wstring();
    bool hasPath = false;
    bool hasPythonHome = false;
    for (auto& [key, val] : vars)
    {
        const std::wstring k_Lower = ToLowerWide(key);
        if (k_Lower == L"path")
        {
            hasPath = true;
            if (ToLowerWide(val).find(ToLowerWide(k_PyWide)) == std::wstring::npos)
            {
                std::wstring combined;
                combined.reserve(k_PyWide.size() + 1 + val.size());
                combined.append(k_PyWide);
                combined.push_back(L';');
                combined.append(val);
                val = std::move(combined);
            }
        }
        else if (k_Lower == L"pythonhome")
        {
            hasPythonHome = true;
        }
    }
    if (!hasPath)
    {
        vars.emplace_back(L"PATH", k_PyWide);
    }
    std::error_code ec;
    if (!hasPythonHome && Fs::is_directory(k_PyDir / L"Lib", ec))
    {
        vars.emplace_back(L"PYTHONHOME", k_PyWide);
    }

    std::sort(vars.begin(), vars.end(),
              [](const auto& a, const auto& b)
              {
                  return ToLowerWide(a.first) < ToLowerWide(b.first);
              });

    std::vector<wchar_t> block;
    for (const auto& [k_Key, k_Val] : vars)
    {
        block.insert(block.end(), k_Key.begin(), k_Key.end());
        block.push_back(L'=');
        block.insert(block.end(), k_Val.begin(), k_Val.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}
#endif

// Managed DAP subprocess with guaranteed zero-orphan cleanup via Windows Job
// Object (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) or POSIX process group kill.
class DapProcess
{
public:
    DapProcess() = default;
    ~DapProcess()
    {
        TerminateAndClose();
    }
    DapProcess(const DapProcess&) = delete;
    auto operator=(const DapProcess&) -> DapProcess& = delete;

    auto Start(const Fs::path& exePath, std::string& error, const std::vector<std::string>& extraArgs = {}) -> bool
    {
#ifdef _WIN32
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job == nullptr)
        {
            error = "CreateJobObjectW failed";
            return false;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limitInfo{};
        limitInfo.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limitInfo, sizeof(limitInfo)))
        {
            CloseHandle(job);
            error = "SetInformationJobObject failed";
            return false;
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = nullptr;
        sa.bInheritHandle = TRUE;

        HANDLE stdinRead = nullptr;
        HANDLE stdinWrite = nullptr;
        HANDLE stdoutRead = nullptr;
        HANDLE stdoutWrite = nullptr;
        if (!CreatePipe(&stdinRead, &stdinWrite, &sa, 0) || !CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0))
        {
            if (stdinRead)
            {
                CloseHandle(stdinRead);
            }
            if (stdinWrite)
            {
                CloseHandle(stdinWrite);
            }
            if (stdoutRead)
            {
                CloseHandle(stdoutRead);
            }
            if (stdoutWrite)
            {
                CloseHandle(stdoutWrite);
            }
            CloseHandle(job);
            error = "CreatePipe failed";
            return false;
        }
        SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);

        HANDLE nulWrite = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        if (nulWrite == INVALID_HANDLE_VALUE)
        {
            nulWrite = stdoutWrite;
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = stdinRead;
        si.hStdOutput = stdoutWrite;
        si.hStdError = nulWrite;

        PROCESS_INFORMATION pi{};
        std::wstring cmdLine = QuoteWinArg(exePath.wstring());
        for (const auto& arg : extraArgs)
        {
            cmdLine.push_back(L' ');
            const int k_Need = MultiByteToWideChar(CP_UTF8, 0, arg.data(), static_cast<int>(arg.size()), nullptr, 0);
            std::wstring wideArg;
            if (k_Need > 0)
            {
                wideArg.resize(static_cast<size_t>(k_Need));
                MultiByteToWideChar(CP_UTF8, 0, arg.data(), static_cast<int>(arg.size()), wideArg.data(), k_Need);
            }
            cmdLine += QuoteWinArg(wideArg);
        }
        auto envBlock = BuildLldbDapEnvironment(exePath);
        const DWORD k_Flags =
            CREATE_SUSPENDED | CREATE_NO_WINDOW | (envBlock.has_value() ? CREATE_UNICODE_ENVIRONMENT : 0);
        void* const k_EnvPtr = envBlock.has_value() ? static_cast<void*>(envBlock->data()) : nullptr;
        const BOOL k_Created = CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, TRUE, k_Flags,
                                              k_EnvPtr, nullptr, &si, &pi);

        CloseHandle(stdinRead);
        if (nulWrite != stdoutWrite)
        {
            CloseHandle(nulWrite);
        }
        CloseHandle(stdoutWrite);

        if (!k_Created)
        {
            CloseHandle(stdinWrite);
            CloseHandle(stdoutRead);
            CloseHandle(job);
            error = "CreateProcessW failed for " + PathToUtf8(exePath);
            return false;
        }

        if (!AssignProcessToJobObject(job, pi.hProcess))
        {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseHandle(stdinWrite);
            CloseHandle(stdoutRead);
            CloseHandle(job);
            error = "AssignProcessToJobObject failed";
            return false;
        }
        ResumeThread(pi.hThread);

        m_Job = job;
        m_Process = pi.hProcess;
        m_Thread = pi.hThread;
        m_StdinWrite = stdinWrite;
        m_StdoutRead = stdoutRead;
        return true;
#else
        int inPipe[2] = {-1, -1};
        int outPipe[2] = {-1, -1};
        if (pipe(inPipe) != 0)
        {
            error = "pipe(stdin) failed";
            return false;
        }
        if (pipe(outPipe) != 0)
        {
            close(inPipe[0]);
            close(inPipe[1]);
            error = "pipe(stdout) failed";
            return false;
        }

        std::vector<std::string> argvStorage;
        argvStorage.reserve(extraArgs.size() + 1);
        argvStorage.push_back(PathToUtf8(exePath));
        for (const auto& arg : extraArgs)
        {
            argvStorage.push_back(arg);
        }
        std::vector<char*> argvPtrs;
        argvPtrs.reserve(argvStorage.size() + 1);
        for (auto& arg : argvStorage)
        {
            argvPtrs.push_back(arg.data());
        }
        argvPtrs.push_back(nullptr);

        const pid_t k_Pid = fork();
        if (k_Pid < 0)
        {
            close(inPipe[0]);
            close(inPipe[1]);
            close(outPipe[0]);
            close(outPipe[1]);
            error = "fork failed";
            return false;
        }
        if (k_Pid == 0)
        {
            setpgid(0, 0);
            dup2(inPipe[0], STDIN_FILENO);
            dup2(outPipe[1], STDOUT_FILENO);
            const int k_DevNull = open("/dev/null", O_WRONLY);
            if (k_DevNull >= 0)
            {
                dup2(k_DevNull, STDERR_FILENO);
                if (k_DevNull > 2)
                {
                    close(k_DevNull);
                }
            }
            close(inPipe[0]);
            close(inPipe[1]);
            close(outPipe[0]);
            close(outPipe[1]);
            execv(argvStorage[0].c_str(), argvPtrs.data());
            _exit(127);
        }

        // Set PGID in parent too so TerminateAndClose cannot race child setpgid.
        setpgid(k_Pid, k_Pid);
        close(inPipe[0]);
        close(outPipe[1]);
        m_Pid = k_Pid;
        m_StdinWrite = inPipe[1];
        m_StdoutRead = outPipe[0];
        return true;
#endif
    }

    auto WriteAll(std::string_view data) -> bool
    {
#ifdef _WIN32
        if (m_StdinWrite == nullptr)
        {
            return false;
        }
        size_t offset = 0;
        while (offset < data.size())
        {
            const size_t k_Remaining = data.size() - offset;
            const DWORD k_Chunk = static_cast<DWORD>(std::min<size_t>(k_Remaining, 65536));
            DWORD written = 0;
            if (!WriteFile(m_StdinWrite, data.data() + offset, k_Chunk, &written, nullptr) || written == 0)
            {
                return false;
            }
            offset += static_cast<size_t>(written);
        }
        return true;
#else
        if (m_StdinWrite < 0)
        {
            return false;
        }
        struct sigaction ignoreAct{};
        struct sigaction prevAct{};
        ignoreAct.sa_handler = SIG_IGN;
        sigemptyset(&ignoreAct.sa_mask);
        const bool k_SavedSigpipe = (sigaction(SIGPIPE, &ignoreAct, &prevAct) == 0);

        size_t offset = 0;
        bool ok = true;
        while (offset < data.size())
        {
            const ssize_t k_W = write(m_StdinWrite, data.data() + offset, data.size() - offset);
            if (k_W < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                ok = false;
                break;
            }
            if (k_W == 0)
            {
                ok = false;
                break;
            }
            offset += static_cast<size_t>(k_W);
        }

        if (k_SavedSigpipe)
        {
            sigaction(SIGPIPE, &prevAct, nullptr);
        }
        return ok;
#endif
    }

    auto ReadChunk(std::string& outBuf, Clock::time_point deadline) -> ReadStatus
    {
        std::array<char, 8192> chunk{};
#ifdef _WIN32
        if (m_StdoutRead == nullptr)
        {
            return ReadStatus::Eof;
        }
        for (;;)
        {
            DWORD avail = 0;
            if (!PeekNamedPipe(m_StdoutRead, nullptr, 0, nullptr, &avail, nullptr))
            {
                return ReadStatus::Eof;
            }
            if (avail > 0)
            {
                const DWORD k_Want = std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
                DWORD got = 0;
                if (!ReadFile(m_StdoutRead, chunk.data(), k_Want, &got, nullptr) || got == 0)
                {
                    return ReadStatus::Eof;
                }
                outBuf.append(chunk.data(), static_cast<size_t>(got));
                return ReadStatus::Ok;
            }
            if (m_Process != nullptr && WaitForSingleObject(m_Process, 0) == WAIT_OBJECT_0)
            {
                if (!PeekNamedPipe(m_StdoutRead, nullptr, 0, nullptr, &avail, nullptr) || avail == 0)
                {
                    return ReadStatus::Eof;
                }
                continue;
            }
            if (Clock::now() >= deadline)
            {
                return ReadStatus::Timeout;
            }
            Sleep(5);
        }
#else
        if (m_StdoutRead < 0)
        {
            return ReadStatus::Eof;
        }
        for (;;)
        {
            const auto k_Now = Clock::now();
            if (k_Now >= deadline)
            {
                return ReadStatus::Timeout;
            }
            const auto k_RemMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - k_Now).count();
            const int k_WaitMs = static_cast<int>(std::clamp<int64_t>(k_RemMs, 1, 50));
            struct pollfd pfd{};
            pfd.fd = m_StdoutRead;
            pfd.events = POLLIN;
            const int k_Poll = poll(&pfd, 1, k_WaitMs);
            if (k_Poll < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return ReadStatus::Eof;
            }
            if (k_Poll == 0)
            {
                continue;
            }
            const ssize_t k_Got = read(m_StdoutRead, chunk.data(), chunk.size());
            if (k_Got < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return ReadStatus::Eof;
            }
            if (k_Got == 0)
            {
                return ReadStatus::Eof;
            }
            outBuf.append(chunk.data(), static_cast<size_t>(k_Got));
            return ReadStatus::Ok;
        }
#endif
    }

    void CloseStdin()
    {
#ifdef _WIN32
        if (m_StdinWrite != nullptr)
        {
            CloseHandle(m_StdinWrite);
            m_StdinWrite = nullptr;
        }
#else
        if (m_StdinWrite >= 0)
        {
            close(m_StdinWrite);
            m_StdinWrite = -1;
        }
#endif
    }

    void TerminateAndClose()
    {
        CloseStdin();
#ifdef _WIN32
        if (m_Process != nullptr)
        {
            WaitForSingleObject(m_Process, 250);
        }
        if (m_Job != nullptr)
        {
            TerminateJobObject(m_Job, 1);
            if (m_Process != nullptr)
            {
                WaitForSingleObject(m_Process, 5000);
            }
            CloseHandle(m_Job);
            m_Job = nullptr;
        }
        if (m_StdoutRead != nullptr)
        {
            CloseHandle(m_StdoutRead);
            m_StdoutRead = nullptr;
        }
        if (m_Thread != nullptr)
        {
            CloseHandle(m_Thread);
            m_Thread = nullptr;
        }
        if (m_Process != nullptr)
        {
            CloseHandle(m_Process);
            m_Process = nullptr;
        }
#else
        if (m_StdoutRead >= 0)
        {
            close(m_StdoutRead);
            m_StdoutRead = -1;
        }
        if (m_Pid > 0)
        {
            const auto k_GraceDeadline = Clock::now() + std::chrono::milliseconds(250);
            bool exited = false;
            while (Clock::now() < k_GraceDeadline)
            {
                // WNOWAIT checks leader exit without reaping, keeping PGID owned until kill(-m_Pid).
                siginfo_t si{};
                const int k_Wid = waitid(P_PID, static_cast<id_t>(m_Pid), &si, WEXITED | WNOHANG | WNOWAIT);
                if (k_Wid == 0 && si.si_pid == m_Pid)
                {
                    exited = true;
                    break;
                }
                if (k_Wid < 0 && errno == ECHILD)
                {
                    exited = true;
                    break;
                }
                struct pollfd dummy{};
                poll(&dummy, 0, 10);
            }
            // Kill the entire process group BEFORE reaping m_Pid so PGID cannot be recycled.
            (void)exited;
            kill(-m_Pid, SIGKILL);
            int status = 0;
            while (waitpid(m_Pid, &status, 0) < 0 && errno == EINTR)
            {
            }
            m_Pid = -1;
        }
#endif
    }

private:
#ifdef _WIN32
    HANDLE m_Job = nullptr;
    HANDLE m_Process = nullptr;
    HANDLE m_Thread = nullptr;
    HANDLE m_StdinWrite = nullptr;
    HANDLE m_StdoutRead = nullptr;
#else
    pid_t m_Pid = -1;
    int m_StdinWrite = -1;
    int m_StdoutRead = -1;
#endif
};

auto ResponseSucceeded(const std::optional<Json>& resp) -> bool
{
    if (!resp)
    {
        return false;
    }
    const Json* const k_Ok = resp->Get("success");
    return k_Ok != nullptr && k_Ok->IsBoolean() && k_Ok->AsBoolean();
}

class DapClient
{
public:
    explicit DapClient(DapProcess& proc) : m_Proc(proc)
    {
    }

    auto SendRequestAsync(std::string_view command, Json arguments) -> std::optional<int64_t>
    {
        const int64_t k_Seq = m_NextSeq++;
        auto req = Json::Object();
        req.Set("seq", Json::Number(k_Seq));
        req.Set("type", Json::String("request"));
        req.Set("command", Json::String(std::string(command)));
        req.Set("arguments", std::move(arguments));
        if (!WriteMessage(req))
        {
            return std::nullopt;
        }
        return k_Seq;
    }

    auto TakeBufferedResponse(int64_t seq) -> std::optional<Json>
    {
        const auto k_It = m_Responses.find(seq);
        if (k_It == m_Responses.end())
        {
            return std::nullopt;
        }
        Json resp = std::move(k_It->second);
        m_Responses.erase(k_It);
        return resp;
    }

    auto SendRequest(std::string_view command, Json arguments, Clock::time_point deadline) -> std::optional<Json>
    {
        const auto k_Seq = SendRequestAsync(command, std::move(arguments));
        if (!k_Seq)
        {
            return std::nullopt;
        }
        return WaitForResponse(*k_Seq, deadline);
    }

    auto WaitForResponse(int64_t seq, Clock::time_point deadline) -> std::optional<Json>
    {
        if (auto buffered = TakeBufferedResponse(seq))
        {
            return buffered;
        }
        for (;;)
        {
            auto msg = ReadMessage(deadline);
            if (!msg)
            {
                return std::nullopt;
            }
            const std::string* const k_Type = msg->StringAt("type");
            if (k_Type && *k_Type == "event")
            {
                if (const std::string* const k_Event = msg->StringAt("event"); k_Event && *k_Event == "initialized")
                {
                    m_SawInitialized = true;
                }
                m_Events.push_back(std::move(*msg));
                continue;
            }
            if (k_Type && *k_Type == "response")
            {
                const auto k_ReqSeq = msg->IntegerAt("request_seq");
                if (k_ReqSeq == seq)
                {
                    return msg;
                }
                if (k_ReqSeq)
                {
                    m_Responses.insert_or_assign(*k_ReqSeq, std::move(*msg));
                }
            }
        }
    }

    auto NextEvent(Clock::time_point deadline, ReadStatus& status) -> std::optional<Json>
    {
        if (!m_Events.empty())
        {
            Json ev = std::move(m_Events.front());
            m_Events.pop_front();
            status = ReadStatus::Ok;
            return ev;
        }
        for (;;)
        {
            auto msg = ReadMessageImpl(deadline, status);
            if (!msg)
            {
                return std::nullopt;
            }
            const std::string* const k_Type = msg->StringAt("type");
            if (k_Type && *k_Type == "event")
            {
                if (const std::string* const k_Event = msg->StringAt("event"); k_Event && *k_Event == "initialized")
                {
                    m_SawInitialized = true;
                }
                status = ReadStatus::Ok;
                return msg;
            }
            if (k_Type && *k_Type == "response")
            {
                if (const auto k_ReqSeq = msg->IntegerAt("request_seq"))
                {
                    m_Responses.insert_or_assign(*k_ReqSeq, std::move(*msg));
                }
            }
        }
    }

    [[nodiscard]]
    auto SawInitialized() const noexcept -> bool
    {
        return m_SawInitialized;
    }

    void WaitForInitialized(Clock::time_point deadline, int64_t launchSeq, bool& launchDone,
                            std::optional<Json>& launchResp)
    {
        while (!m_SawInitialized)
        {
            if (!launchDone)
            {
                if (auto early = TakeBufferedResponse(launchSeq))
                {
                    launchDone = true;
                    launchResp = std::move(early);
                    if (!ResponseSucceeded(launchResp))
                    {
                        break;
                    }
                }
            }
            ReadStatus status = ReadStatus::Ok;
            auto ev = NextEvent(deadline, status);
            if (!ev)
            {
                if (!launchDone)
                {
                    if (auto early = TakeBufferedResponse(launchSeq))
                    {
                        launchDone = true;
                        launchResp = std::move(early);
                    }
                }
                break;
            }
            if (const std::string* const k_Name = ev->StringAt("event"); k_Name && *k_Name == "initialized")
            {
                m_SawInitialized = true;
                break;
            }
            m_DeferredEvents.push_back(std::move(*ev));
        }
        while (!m_DeferredEvents.empty())
        {
            m_Events.push_front(std::move(m_DeferredEvents.back()));
            m_DeferredEvents.pop_back();
        }
    }

private:
    auto WriteMessage(const Json& msg) -> bool
    {
        const std::string k_Payload = msg.Dump();
        const std::string k_Frame = "Content-Length: " + std::to_string(k_Payload.size()) + "\r\n\r\n" + k_Payload;
        return m_Proc.WriteAll(k_Frame);
    }

    auto ReadMessage(Clock::time_point deadline) -> std::optional<Json>
    {
        ReadStatus status = ReadStatus::Ok;
        return ReadMessageImpl(deadline, status);
    }

    auto ReadMessageImpl(Clock::time_point deadline, ReadStatus& status) -> std::optional<Json>
    {
        for (;;)
        {
            size_t headerEnd = m_ReadBuf.find("\r\n\r\n");
            size_t sepLen = 4;
            if (headerEnd == std::string::npos)
            {
                headerEnd = m_ReadBuf.find("\n\n");
                sepLen = 2;
            }
            if (headerEnd != std::string::npos)
            {
                const std::string_view k_Headers(m_ReadBuf.data(), headerEnd);
                size_t contentLen = 0;
                bool hasLen = false;
                size_t pos = 0;
                while (pos < k_Headers.size())
                {
                    size_t lineEnd = k_Headers.find('\n', pos);
                    if (lineEnd == std::string_view::npos)
                    {
                        lineEnd = k_Headers.size();
                    }
                    std::string_view line = k_Headers.substr(pos, lineEnd - pos);
                    if (!line.empty() && line.back() == '\r')
                    {
                        line.remove_suffix(1);
                    }
                    if (StartsWithIgnoreCase(line, "content-length:"))
                    {
                        const std::string_view k_Num = TrimAscii(line.substr(15));
                        uint64_t parsed = 0;
                        const auto [k_Ptr, k_Ec] = std::from_chars(k_Num.data(), k_Num.data() + k_Num.size(), parsed);
                        if (k_Ec == std::errc{} && k_Ptr == k_Num.data() + k_Num.size() &&
                            parsed <= k_MaxDapMessageBytes)
                        {
                            contentLen = static_cast<size_t>(parsed);
                            hasLen = true;
                        }
                    }
                    pos = lineEnd + 1;
                }
                if (!hasLen)
                {
                    m_ReadBuf.erase(0, headerEnd + sepLen);
                    continue;
                }
                const size_t k_Total = headerEnd + sepLen + contentLen;
                if (m_ReadBuf.size() >= k_Total)
                {
                    const std::string_view k_Body(m_ReadBuf.data() + headerEnd + sepLen, contentLen);
                    auto parsed = Protocol::TryParseJson(k_Body);
                    m_ReadBuf.erase(0, k_Total);
                    if (parsed.m_Value && parsed.m_Value->IsObject())
                    {
                        status = ReadStatus::Ok;
                        return std::move(parsed.m_Value);
                    }
                    continue;
                }
            }
            const ReadStatus k_Rs = m_Proc.ReadChunk(m_ReadBuf, deadline);
            if (k_Rs != ReadStatus::Ok)
            {
                status = k_Rs;
                return std::nullopt;
            }
        }
    }

    DapProcess& m_Proc;
    std::string m_ReadBuf;
    std::deque<Json> m_Events;
    std::deque<Json> m_DeferredEvents;
    std::map<int64_t, Json> m_Responses;
    int64_t m_NextSeq = 1;
    bool m_SawInitialized = false;
};

auto IsPanicFunction(std::string_view name) -> bool
{
    return name.find("agni_panic") != std::string_view::npos;
}

auto GetVariables(DapClient& client, int64_t variablesReference, Clock::time_point deadline) -> std::vector<Json>
{
    if (variablesReference <= 0)
    {
        return {};
    }
    auto args = Json::Object();
    args.Set("variablesReference", Json::Number(variablesReference));
    const auto k_Resp = client.SendRequest("variables", std::move(args), deadline);
    if (!k_Resp || !ResponseSucceeded(k_Resp))
    {
        return {};
    }
    const Json* const k_Body = k_Resp->Get("body");
    const Json* const k_Vars = k_Body ? k_Body->Get("variables") : nullptr;
    if (!k_Vars || !k_Vars->IsArray())
    {
        return {};
    }
    return k_Vars->Items();
}

auto EvaluateExpr(DapClient& client, const std::string& expr, int64_t frameId, Clock::time_point deadline)
    -> std::optional<Json>
{
    auto args = Json::Object();
    args.Set("expression", Json::String(expr));
    if (frameId >= 0)
    {
        args.Set("frameId", Json::Number(frameId));
    }
    args.Set("context", Json::String("watch"));
    return client.SendRequest("evaluate", std::move(args), deadline);
}

auto LooksLikeHexAddress(std::string_view text) -> bool
{
    text = TrimAscii(text);
    if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X'))
    {
        return false;
    }
    for (size_t i = 2; i < text.size(); ++i)
    {
        if (std::isxdigit(static_cast<unsigned char>(text[i])) == 0)
        {
            return false;
        }
    }
    return true;
}

auto RunDapSession(const ProbeOptions& opts, const Fs::path& binaryPath, const Fs::path& lldbDapPath, Json& outResult,
                   std::string& error) -> bool
{
    outResult = MakeEmptyResultJson(opts.m_Target, "timeout");
    const auto k_Deadline = Clock::now() + std::chrono::milliseconds(opts.m_TimeoutMs);

    DapProcess proc;
    if (!proc.Start(lldbDapPath, error))
    {
        return false;
    }

    DapClient client(proc);

    // 1. initialize
    auto initArgs = Json::Object();
    initArgs.Set("adapterID", Json::String("agni-debug-probe"));
    initArgs.Set("clientID", Json::String("agni"));
    initArgs.Set("clientName", Json::String("agni debug-probe"));
    initArgs.Set("linesStartAt1", Json::Boolean(true));
    initArgs.Set("columnsStartAt1", Json::Boolean(true));
    initArgs.Set("pathFormat", Json::String("path"));
    initArgs.Set("supportsMemoryReferences", Json::Boolean(true));
    initArgs.Set("supportsVariableType", Json::Boolean(true));
    if (!ResponseSucceeded(client.SendRequest("initialize", std::move(initArgs), k_Deadline)))
    {
        error = "lldb-dap initialize request failed";
        return false;
    }

    // 2. launch
    auto launchArgs = Json::Object();
    launchArgs.Set("program", Json::String(PathToUtf8(binaryPath)));
    auto progArgs = Json::Array();
    for (const auto& arg : opts.m_ProgramArgs)
    {
        progArgs.Push(Json::String(arg));
    }
    launchArgs.Set("args", std::move(progArgs));
    std::error_code ec;
    const Fs::path k_Cwd = Fs::current_path(ec);
    if (!ec && !k_Cwd.empty())
    {
        launchArgs.Set("cwd", Json::String(PathToUtf8(k_Cwd)));
    }
    launchArgs.Set("stopOnEntry", Json::Boolean(false));
#ifndef _WIN32
    if (const auto k_Formatter = FindLldbFormatterScript())
    {
        auto initCmds = Json::Array();
        initCmds.Push(Json::String("command script import \"" + PathToGenericUtf8(*k_Formatter) + "\""));
        launchArgs.Set("initCommands", std::move(initCmds));
    }
#endif
    // 2. Send launch asynchronously per DAP spec: lldb-dap may defer the launch
    // response until after initialized + setBreakpoints + configurationDone.
    const auto k_LaunchSeq = client.SendRequestAsync("launch", std::move(launchArgs));
    if (!k_LaunchSeq)
    {
        error = "failed to send lldb-dap launch request";
        return false;
    }

    bool launchDone = false;
    std::optional<Json> launchResp;
    if (!client.SawInitialized())
    {
        client.WaitForInitialized(k_Deadline, *k_LaunchSeq, launchDone, launchResp);
    }
    if (!launchDone)
    {
        if (auto early = client.TakeBufferedResponse(*k_LaunchSeq))
        {
            launchDone = true;
            launchResp = std::move(early);
        }
    }
    if (launchDone && !ResponseSucceeded(launchResp))
    {
        if (launchResp)
        {
            if (const std::string* const k_Msg = launchResp->StringAt("message"))
            {
                error = "lldb-dap launch failed: " + *k_Msg;
                return false;
            }
        }
        error = "lldb-dap launch failed";
        return false;
    }

    // 3. setBreakpoints (grouped by normalized source path)
    std::map<std::string, std::vector<int64_t>> groupedBreaks;
    for (const auto& bp : opts.m_Breaks)
    {
        groupedBreaks[bp.m_File].push_back(bp.m_Line);
    }
    for (const auto& [k_File, k_Lines] : groupedBreaks)
    {
        auto bpArgs = Json::Object();
        auto source = Json::Object();
        source.Set("path", Json::String(k_File));
        bpArgs.Set("source", std::move(source));
        auto bpList = Json::Array();
        for (const int64_t k_Line : k_Lines)
        {
            auto entry = Json::Object();
            entry.Set("line", Json::Number(k_Line));
            bpList.Push(std::move(entry));
        }
        bpArgs.Set("breakpoints", std::move(bpList));
        (void)client.SendRequest("setBreakpoints", std::move(bpArgs), k_Deadline);
    }

    // Also break on Agni panic entrypoints so panics stop with full context.
    {
        auto fnArgs = Json::Object();
        auto fnList = Json::Array();
        for (const char* name : {"agni_panic", "agni_panic_at", "agni_panic_msg"})
        {
            auto entry = Json::Object();
            entry.Set("name", Json::String(name));
            fnList.Push(std::move(entry));
        }
        fnArgs.Set("breakpoints", std::move(fnList));
        (void)client.SendRequest("setFunctionBreakpoints", std::move(fnArgs), k_Deadline);
    }

    // 4. configurationDone
    (void)client.SendRequest("configurationDone", Json::Object(), k_Deadline);

    // Collect deferred launch response now that configurationDone has been sent.
    if (!launchDone)
    {
        launchResp = client.WaitForResponse(*k_LaunchSeq, k_Deadline);
    }
    if (!ResponseSucceeded(launchResp))
    {
        if (launchResp)
        {
            if (const std::string* const k_Msg = launchResp->StringAt("message"))
            {
                error = "lldb-dap launch failed: " + *k_Msg;
                return false;
            }
        }
        auto discArgs = Json::Object();
        discArgs.Set("terminateDebuggee", Json::Boolean(true));
        (void)client.SendRequest("disconnect", std::move(discArgs), Clock::now() + std::chrono::milliseconds(500));
        error = "lldb-dap launch failed";
        return false;
    }

    // 5. Wait for stopped / terminated / exited event
    bool stopped = false;
    bool terminated = false;
    int64_t stoppedThreadId = -1;
    std::string rawStopReason;
    for (;;)
    {
        ReadStatus status = ReadStatus::Ok;
        auto ev = client.NextEvent(k_Deadline, status);
        if (!ev)
        {
            if (status == ReadStatus::Timeout)
            {
                auto discArgs = Json::Object();
                discArgs.Set("terminateDebuggee", Json::Boolean(true));
                (void)client.SendRequest("disconnect", std::move(discArgs),
                                         Clock::now() + std::chrono::milliseconds(500));
                outResult.Set("stop_reason", Json::String("timeout"));
                return true;
            }
            outResult.Set("stop_reason", Json::String("exited"));
            return true;
        }
        const std::string* const k_Name = ev->StringAt("event");
        if (!k_Name)
        {
            continue;
        }
        if (*k_Name == "stopped")
        {
            stopped = true;
            if (const Json* const k_Body = ev->Get("body"); k_Body && k_Body->IsObject())
            {
                if (const auto k_Tid = k_Body->IntegerAt("threadId"))
                {
                    stoppedThreadId = *k_Tid;
                }
                if (const std::string* const k_Reason = k_Body->StringAt("reason"))
                {
                    rawStopReason = ToLowerAscii(*k_Reason);
                }
            }
            break;
        }
        if (*k_Name == "terminated" || *k_Name == "exited")
        {
            terminated = true;
            break;
        }
    }

    if (terminated && !stopped)
    {
        outResult.Set("stop_reason", Json::String("exited"));
        auto discArgs = Json::Object();
        discArgs.Set("terminateDebuggee", Json::Boolean(false));
        const auto k_ShortDeadline = std::min(k_Deadline, Clock::now() + std::chrono::milliseconds(250));
        (void)client.SendRequest("disconnect", std::move(discArgs), k_ShortDeadline);
        return true;
    }

    // 6. Inspect stopped thread, stack, locals, eval, regs, memory.
    const auto k_InspectDeadline = std::max(k_Deadline, Clock::now() + std::chrono::milliseconds(2000));
    if (stoppedThreadId < 0)
    {
        const auto k_ThreadsResp = client.SendRequest("threads", Json::Object(), k_InspectDeadline);
        if (ResponseSucceeded(k_ThreadsResp))
        {
            const Json* const k_Body = k_ThreadsResp->Get("body");
            const Json* const k_Threads = k_Body ? k_Body->Get("threads") : nullptr;
            if (k_Threads && k_Threads->IsArray() && !k_Threads->Items().empty())
            {
                stoppedThreadId = k_Threads->Items().front().IntegerAt("id").value_or(-1);
            }
        }
    }

    int64_t topFrameId = -1;
    std::string topFunc;
    auto stackOut = Json::Array();
    auto locOut = Json::Object();
    locOut.Set("file", Json::String(""));
    locOut.Set("line", Json::Number(0));
    locOut.Set("function", Json::String(""));

    if (stoppedThreadId >= 0)
    {
        auto stArgs = Json::Object();
        stArgs.Set("threadId", Json::Number(stoppedThreadId));
        stArgs.Set("startFrame", Json::Number(0));
        stArgs.Set("levels", Json::Number(opts.m_WantStack ? static_cast<int64_t>(k_MaxStackFrames) : 1));
        const auto k_StResp = client.SendRequest("stackTrace", std::move(stArgs), k_InspectDeadline);
        if (ResponseSucceeded(k_StResp))
        {
            const Json* const k_Body = k_StResp->Get("body");
            const Json* const k_Frames = k_Body ? k_Body->Get("stackFrames") : nullptr;
            if (k_Frames && k_Frames->IsArray())
            {
                const auto& frames = k_Frames->Items();
                for (size_t i = 0; i < frames.size() && i < k_MaxStackFrames; ++i)
                {
                    const auto& frame = frames[i];
                    const std::string k_Fn = frame.StringAt("name") ? *frame.StringAt("name") : "";
                    const int64_t k_Line = frame.IntegerAt("line").value_or(0);
                    const std::string k_Addr = frame.StringAt("instructionPointerReference")
                                                   ? *frame.StringAt("instructionPointerReference")
                                                   : "";
                    std::string file;
                    if (const Json* const k_Src = frame.Get("source"); k_Src && k_Src->IsObject())
                    {
                        if (const std::string* const k_Path = k_Src->StringAt("path"))
                        {
                            file = *k_Path;
                        }
                    }
                    if (i == 0)
                    {
                        topFrameId = frame.IntegerAt("id").value_or(-1);
                        topFunc = k_Fn;
                        locOut.Set("file", Json::String(file));
                        locOut.Set("line", Json::Number(k_Line));
                        locOut.Set("function", Json::String(k_Fn));
                    }
                    if (opts.m_WantStack)
                    {
                        auto entry = Json::Object();
                        entry.Set("index", Json::Number(static_cast<int64_t>(i)));
                        entry.Set("function", Json::String(k_Fn));
                        entry.Set("file", Json::String(file));
                        entry.Set("line", Json::Number(k_Line));
                        entry.Set("address", Json::String(k_Addr));
                        stackOut.Push(std::move(entry));
                    }
                }
            }
        }
    }

    std::string finalStopReason = "breakpoint";
    if (IsPanicFunction(topFunc))
    {
        finalStopReason = "panic";
    }
    else if (rawStopReason == "exception" || rawStopReason == "signal")
    {
        finalStopReason = "exception";
    }
    outResult.Set("stop_reason", Json::String(finalStopReason));
    outResult.Set("location", std::move(locOut));
    outResult.Set("stack", std::move(stackOut));

    auto localsOut = Json::Array();
    auto regsOut = Json::Array();
    if (topFrameId >= 0)
    {
        auto scArgs = Json::Object();
        scArgs.Set("frameId", Json::Number(topFrameId));
        const auto k_ScResp = client.SendRequest("scopes", std::move(scArgs), k_InspectDeadline);
        if (ResponseSucceeded(k_ScResp))
        {
            const Json* const k_Body = k_ScResp->Get("body");
            const Json* const k_Scopes = k_Body ? k_Body->Get("scopes") : nullptr;
            if (k_Scopes && k_Scopes->IsArray())
            {
                for (const auto& scope : k_Scopes->Items())
                {
                    const std::string* const k_Name = scope.StringAt("name");
                    const int64_t k_Ref = scope.IntegerAt("variablesReference").value_or(0);
                    if (!k_Name || k_Ref <= 0)
                    {
                        continue;
                    }
                    if (EqualsIgnoreCase(*k_Name, "Locals"))
                    {
                        for (const auto& var : GetVariables(client, k_Ref, k_InspectDeadline))
                        {
                            auto item = Json::Object();
                            item.Set("name", Json::String(var.StringAt("name") ? *var.StringAt("name") : ""));
                            item.Set("type", Json::String(var.StringAt("type") ? *var.StringAt("type") : ""));
                            item.Set("value", Json::String(var.StringAt("value") ? *var.StringAt("value") : ""));
                            localsOut.Push(std::move(item));
                        }
                    }
                    else if (opts.m_WantRegs && EqualsIgnoreCase(*k_Name, "Registers"))
                    {
                        size_t regCount = 0;
                        for (const auto& entry : GetVariables(client, k_Ref, k_InspectDeadline))
                        {
                            if (regCount >= k_MaxRegisters)
                            {
                                break;
                            }
                            const int64_t k_ChildRef = entry.IntegerAt("variablesReference").value_or(0);
                            if (k_ChildRef > 0)
                            {
                                for (const auto& reg : GetVariables(client, k_ChildRef, k_InspectDeadline))
                                {
                                    if (regCount >= k_MaxRegisters)
                                    {
                                        break;
                                    }
                                    auto item = Json::Object();
                                    item.Set("name", Json::String(reg.StringAt("name") ? *reg.StringAt("name") : ""));
                                    item.Set("value",
                                             Json::String(reg.StringAt("value") ? *reg.StringAt("value") : ""));
                                    regsOut.Push(std::move(item));
                                    ++regCount;
                                }
                            }
                            else
                            {
                                auto item = Json::Object();
                                item.Set("name", Json::String(entry.StringAt("name") ? *entry.StringAt("name") : ""));
                                item.Set("value",
                                         Json::String(entry.StringAt("value") ? *entry.StringAt("value") : ""));
                                regsOut.Push(std::move(item));
                                ++regCount;
                            }
                        }
                    }
                }
            }
        }
    }
    outResult.Set("locals", std::move(localsOut));
    outResult.Set("registers", std::move(regsOut));

    auto evalOut = Json::Array();
    for (const auto& expr : opts.m_Evals)
    {
        auto item = Json::Object();
        item.Set("expr", Json::String(expr));
        const auto k_Resp = EvaluateExpr(client, expr, topFrameId, k_InspectDeadline);
        if (ResponseSucceeded(k_Resp))
        {
            const Json* const k_Body = k_Resp->Get("body");
            item.Set("type", Json::String((k_Body && k_Body->StringAt("type")) ? *k_Body->StringAt("type") : ""));
            item.Set("value", Json::String((k_Body && k_Body->StringAt("result")) ? *k_Body->StringAt("result") : ""));
            item.Set("error", Json());
        }
        else
        {
            std::string errMsg = "evaluation failed";
            if (k_Resp)
            {
                if (const std::string* const k_Msg = k_Resp->StringAt("message"))
                {
                    errMsg = *k_Msg;
                }
            }
            item.Set("type", Json::String(""));
            item.Set("value", Json::String(""));
            item.Set("error", Json::String(errMsg));
        }
        evalOut.Push(std::move(item));
    }
    outResult.Set("eval", std::move(evalOut));

    auto memOut = Json::Array();
    for (const auto& spec : opts.m_MemSpecs)
    {
        std::string memRef;
        auto evalResp = EvaluateExpr(client, spec.m_Expr, topFrameId, k_InspectDeadline);
        if (ResponseSucceeded(evalResp))
        {
            if (const Json* const k_Body = evalResp->Get("body"); k_Body && k_Body->IsObject())
            {
                if (const std::string* const k_Ref = k_Body->StringAt("memoryReference"); k_Ref && !k_Ref->empty())
                {
                    memRef = *k_Ref;
                }
                else if (const std::string* const k_Res = k_Body->StringAt("result");
                         k_Res && LooksLikeHexAddress(*k_Res))
                {
                    memRef = std::string(TrimAscii(*k_Res));
                }
            }
        }
        if (memRef.empty())
        {
            auto addrResp = EvaluateExpr(client, "&(" + spec.m_Expr + ")", topFrameId, k_InspectDeadline);
            if (ResponseSucceeded(addrResp))
            {
                if (const Json* const k_Body = addrResp->Get("body"); k_Body && k_Body->IsObject())
                {
                    if (const std::string* const k_Ref = k_Body->StringAt("memoryReference"); k_Ref && !k_Ref->empty())
                    {
                        memRef = *k_Ref;
                    }
                    else if (const std::string* const k_Res = k_Body->StringAt("result");
                             k_Res && LooksLikeHexAddress(*k_Res))
                    {
                        memRef = std::string(TrimAscii(*k_Res));
                    }
                }
            }
        }

        auto item = Json::Object();
        item.Set("expr", Json::String(spec.m_Raw));
        item.Set("address", Json::String(memRef));
        item.Set("length", Json::Number(0));
        item.Set("hex", Json::String(""));
        if (!memRef.empty())
        {
            auto readArgs = Json::Object();
            readArgs.Set("memoryReference", Json::String(memRef));
            readArgs.Set("count", Json::Number(static_cast<int64_t>(spec.m_Length)));
            const auto k_ReadResp = client.SendRequest("readMemory", std::move(readArgs), k_InspectDeadline);
            if (ResponseSucceeded(k_ReadResp))
            {
                if (const Json* const k_Body = k_ReadResp->Get("body"); k_Body && k_Body->IsObject())
                {
                    if (const std::string* const k_Addr = k_Body->StringAt("address"))
                    {
                        item.Set("address", Json::String(*k_Addr));
                    }
                    if (const std::string* const k_Data = k_Body->StringAt("data"))
                    {
                        const auto k_Bytes = DecodeBase64(*k_Data);
                        item.Set("length", Json::Number(static_cast<int64_t>(k_Bytes.size())));
                        item.Set("hex", Json::String(BytesToHex(k_Bytes)));
                    }
                }
            }
        }
        memOut.Push(std::move(item));
    }
    outResult.Set("memory", std::move(memOut));

    // 7. Disconnect cleanly (Job Object / process group guarantees no orphans).
    auto discArgs = Json::Object();
    discArgs.Set("terminateDebuggee", Json::Boolean(true));
    (void)client.SendRequest("disconnect", std::move(discArgs), Clock::now() + std::chrono::milliseconds(500));
    return true;
}

auto EscapeLldbDoubleQuoted(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size() + 8);
    for (const char k_Ch : text)
    {
        if (k_Ch == '\\' || k_Ch == '"')
        {
            out.push_back('\\');
        }
        out.push_back(k_Ch);
    }
    return out;
}

auto ParseLldbTypedBinding(std::string_view line, std::string& outType, std::string& outName, std::string& outValue)
    -> bool
{
    const std::string_view k_Trim = TrimAscii(line);
    if (k_Trim.size() < 5 || k_Trim.front() != '(')
    {
        return false;
    }
    int depth = 0;
    size_t closePos = std::string_view::npos;
    for (size_t i = 0; i < k_Trim.size(); ++i)
    {
        if (k_Trim[i] == '(')
        {
            ++depth;
        }
        else if (k_Trim[i] == ')')
        {
            --depth;
            if (depth == 0)
            {
                closePos = i;
                break;
            }
        }
    }
    if (closePos == std::string_view::npos || closePos + 2 >= k_Trim.size())
    {
        return false;
    }
    const std::string_view k_Rest = TrimAscii(k_Trim.substr(closePos + 1));
    const size_t k_Eq = k_Rest.find(" = ");
    if (k_Eq == std::string_view::npos || k_Eq == 0)
    {
        return false;
    }
    outType = std::string(TrimAscii(k_Trim.substr(1, closePos - 1)));
    outName = std::string(TrimAscii(k_Rest.substr(0, k_Eq)));
    outValue = std::string(TrimAscii(k_Rest.substr(k_Eq + 3)));
    return !outName.empty();
}

auto ParseLldbFrameLine(std::string_view line, int64_t& outIdx, std::string& outAddr, std::string& outFn,
                        std::string& outFile, int64_t& outLine) -> bool
{
    const size_t k_FramePos = line.find("frame #");
    if (k_FramePos == std::string_view::npos)
    {
        return false;
    }
    std::string_view rest = line.substr(k_FramePos + 7);
    const size_t k_Colon = rest.find(':');
    if (k_Colon == std::string_view::npos)
    {
        return false;
    }
    int64_t idx = 0;
    const std::string_view k_IdxStr = TrimAscii(rest.substr(0, k_Colon));
    const auto [k_Ptr, k_Ec] = std::from_chars(k_IdxStr.data(), k_IdxStr.data() + k_IdxStr.size(), idx);
    if (k_Ec != std::errc{} || k_Ptr != k_IdxStr.data() + k_IdxStr.size())
    {
        return false;
    }
    rest = TrimAscii(rest.substr(k_Colon + 1));
    const size_t k_Space = rest.find(' ');
    if (k_Space == std::string_view::npos)
    {
        return false;
    }
    outIdx = idx;
    outAddr = std::string(rest.substr(0, k_Space));
    rest = TrimAscii(rest.substr(k_Space + 1));
    outFile.clear();
    outLine = 0;

    std::string_view fnPart = rest;
    const size_t k_AtPos = rest.rfind(" at ");
    if (k_AtPos != std::string_view::npos)
    {
        fnPart = TrimAscii(rest.substr(0, k_AtPos));
        std::string_view locPart = TrimAscii(rest.substr(k_AtPos + 4));
        if (const size_t k_Opt = locPart.find(" ["); k_Opt != std::string_view::npos)
        {
            locPart = TrimAscii(locPart.substr(0, k_Opt));
        }
        // Strip optional trailing :col and :line from the right (preserves Windows drive colon).
        const auto k_PopInt = [](std::string_view& sv, int64_t& val) -> bool
        {
            const size_t k_C = sv.rfind(':');
            if (k_C == std::string_view::npos || k_C + 1 >= sv.size())
            {
                return false;
            }
            const std::string_view k_Tail = sv.substr(k_C + 1);
            int64_t num = 0;
            const auto [k_P, k_E] = std::from_chars(k_Tail.data(), k_Tail.data() + k_Tail.size(), num);
            if (k_E != std::errc{} || k_P != k_Tail.data() + k_Tail.size())
            {
                return false;
            }
            sv = sv.substr(0, k_C);
            val = num;
            return true;
        };
        int64_t firstNum = 0;
        int64_t secondNum = 0;
        if (k_PopInt(locPart, firstNum))
        {
            if (k_PopInt(locPart, secondNum))
            {
                outLine = secondNum;
            }
            else
            {
                outLine = firstNum;
            }
        }
        outFile = std::string(locPart);
    }
    if (const size_t k_Plus = fnPart.find(" + "); k_Plus != std::string_view::npos)
    {
        fnPart = TrimAscii(fnPart.substr(0, k_Plus));
    }
    if (const size_t k_Tick = fnPart.find('`'); k_Tick != std::string_view::npos)
    {
        fnPart = fnPart.substr(k_Tick + 1);
    }
    outFn = std::string(fnPart);
    return true;
}

auto RunLldbBatchSession(const ProbeOptions& opts, const Fs::path& binaryPath, const Fs::path& lldbPath,
                         TempDirGuard& tempDir, Json& outResult, std::string& error) -> bool
{
    outResult = Json::Object();
    outResult.Set("schema_version", Json::String("1.0"));
    outResult.Set("target", Json::String(PathToUtf8(binaryPath)));
    outResult.Set("stop_reason", Json::String("exited"));
    auto emptyLoc = Json::Object();
    emptyLoc.Set("file", Json::String(""));
    emptyLoc.Set("line", Json::Number(0));
    emptyLoc.Set("function", Json::String(""));
    outResult.Set("location", std::move(emptyLoc));
    outResult.Set("locals", Json::Array());
    outResult.Set("eval", Json::Array());
    outResult.Set("registers", Json::Array());
    outResult.Set("memory", Json::Array());
    outResult.Set("stack", Json::Array());

    if (tempDir.Path().empty() && !tempDir.Create())
    {
        error = "failed to create temporary directory for lldb batch script";
        return false;
    }

    std::string inspectScript;
    inspectScript += "thread info\n";
    inspectScript += "thread backtrace -c " + std::to_string(opts.m_WantStack ? k_MaxStackFrames : size_t{1}) + "\n";
    inspectScript += "frame variable\n";
    for (const auto& expr : opts.m_Evals)
    {
        inspectScript += "expression -- " + expr + "\n";
    }
    if (opts.m_WantRegs)
    {
        inspectScript += "register read\n";
    }
    for (const auto& spec : opts.m_MemSpecs)
    {
        inspectScript += "memory read --format bytes --size 1 --count " + std::to_string(spec.m_Length) + " -- " +
                         spec.m_Expr + "\n";
    }
    inspectScript += "process kill\n";
    inspectScript += "quit\n";

    std::string probeScript;
    probeScript += "settings set auto-confirm true\n";
    probeScript += "settings set stop-line-count-before 0\n";
    probeScript += "settings set stop-line-count-after 0\n";
    probeScript += "target create \"" + EscapeLldbDoubleQuoted(PathToUtf8(binaryPath)) + "\"\n";
    for (const auto& bp : opts.m_Breaks)
    {
        probeScript += "breakpoint set --file \"" + EscapeLldbDoubleQuoted(bp.m_File) + "\" --line " +
                       std::to_string(bp.m_Line) + "\n";
    }
    for (const char* name : {"agni_panic", "agni_panic_at", "agni_panic_msg"})
    {
        probeScript += std::string("breakpoint set --name ") + name + "\n";
    }
    probeScript += "process launch";
    if (!opts.m_ProgramArgs.empty())
    {
        probeScript += " --";
        for (const auto& arg : opts.m_ProgramArgs)
        {
            probeScript += " \"" + EscapeLldbDoubleQuoted(arg) + "\"";
        }
    }
    probeScript += '\n';

    const Fs::path k_InspectPath = tempDir.Path() / "probe_inspect.lldb";
    const Fs::path k_ProbePath = tempDir.Path() / "probe_run.lldb";
    probeScript += "command source \"" + EscapeLldbDoubleQuoted(PathToUtf8(k_InspectPath)) + "\"\n";

    if (const auto k_W = Agni::TryWriteWholeFile(k_InspectPath, inspectScript); !k_W)
    {
        error = "failed to write lldb inspect script: " + k_W.error();
        return false;
    }
    if (const auto k_W = Agni::TryWriteWholeFile(k_ProbePath, probeScript); !k_W)
    {
        error = "failed to write lldb probe script: " + k_W.error();
        return false;
    }

    const std::vector<std::string> k_Args = {"--batch", "--no-lldbinit",          "-s", PathToUtf8(k_ProbePath),
                                             "-K",      PathToUtf8(k_InspectPath)};
    DapProcess proc;
    if (!proc.Start(lldbPath, error, k_Args))
    {
        return false;
    }
    proc.CloseStdin();

    const auto k_Deadline = Clock::now() + std::chrono::milliseconds(opts.m_TimeoutMs);
    std::string rawOut;
    for (;;)
    {
        const ReadStatus k_Rs = proc.ReadChunk(rawOut, k_Deadline);
        if (k_Rs == ReadStatus::Timeout)
        {
            proc.TerminateAndClose();
            outResult.Set("stop_reason", Json::String("timeout"));
            return true;
        }
        if (k_Rs == ReadStatus::Eof)
        {
            break;
        }
    }
    proc.TerminateAndClose();

    // Split output by echoed "(lldb) <cmd>" prompt lines.
    struct Section
    {
        std::string m_Cmd;
        std::vector<std::string> m_Lines;
    };
    std::vector<Section> sections;
    size_t pos = 0;
    while (pos <= rawOut.size())
    {
        size_t nl = rawOut.find('\n', pos);
        const bool k_Last = (nl == std::string::npos);
        if (k_Last)
        {
            nl = rawOut.size();
        }
        std::string line = rawOut.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        constexpr std::string_view k_Prompt = "(lldb) ";
        if (line.starts_with(k_Prompt))
        {
            sections.push_back(Section{std::string(TrimAscii(std::string_view(line).substr(k_Prompt.size()))), {}});
        }
        else if (!sections.empty())
        {
            sections.back().m_Lines.push_back(std::move(line));
        }
        if (k_Last)
        {
            break;
        }
        pos = nl + 1;
    }

    bool sawStopped = false;
    bool sawExited = false;
    std::string rawStopReason;
    std::string topFunc;
    auto stackOut = Json::Array();
    auto locOut = Json::Object();
    locOut.Set("file", Json::String(""));
    locOut.Set("line", Json::Number(0));
    locOut.Set("function", Json::String(""));

    auto localsOut = Json::Array();
    struct LocalEntry
    {
        std::string m_Name;
        std::string m_Type;
        std::string m_Value;
    };
    std::vector<LocalEntry> parsedLocals;
    auto regsOut = Json::Array();
    std::vector<std::vector<std::string>> evalSections;
    std::vector<std::vector<std::string>> memSections;

    for (const auto& sec : sections)
    {
        if (sec.m_Cmd.starts_with("process launch") || sec.m_Cmd == "thread info")
        {
            for (const auto& line : sec.m_Lines)
            {
                if (line.find("stopped") != std::string::npos || line.find("stop reason =") != std::string::npos)
                {
                    sawStopped = true;
                }
                if (line.find("exited with status =") != std::string::npos)
                {
                    sawExited = true;
                }
                if (const size_t k_Sr = line.find("stop reason = "); k_Sr != std::string::npos)
                {
                    rawStopReason = ToLowerAscii(std::string_view(line).substr(k_Sr + 14));
                }
            }
        }
        else if (sec.m_Cmd.starts_with("thread backtrace"))
        {
            for (const auto& line : sec.m_Lines)
            {
                int64_t idx = 0;
                std::string addr;
                std::string fn;
                std::string file;
                int64_t lineNo = 0;
                if (!ParseLldbFrameLine(line, idx, addr, fn, file, lineNo))
                {
                    continue;
                }
                sawStopped = true;
                if (topFunc.empty() && idx == 0)
                {
                    topFunc = fn;
                    locOut.Set("file", Json::String(file));
                    locOut.Set("line", Json::Number(lineNo));
                    locOut.Set("function", Json::String(fn));
                }
                if (opts.m_WantStack && stackOut.Items().size() < k_MaxStackFrames)
                {
                    auto entry = Json::Object();
                    entry.Set("index", Json::Number(idx));
                    entry.Set("function", Json::String(fn));
                    entry.Set("file", Json::String(file));
                    entry.Set("line", Json::Number(lineNo));
                    entry.Set("address", Json::String(addr));
                    stackOut.Push(std::move(entry));
                }
            }
        }
        else if (sec.m_Cmd == "frame variable")
        {
            for (const auto& line : sec.m_Lines)
            {
                std::string ty;
                std::string name;
                std::string val;
                if (ParseLldbTypedBinding(line, ty, name, val))
                {
                    auto item = Json::Object();
                    item.Set("name", Json::String(name));
                    item.Set("type", Json::String(ty));
                    item.Set("value", Json::String(val));
                    localsOut.Push(std::move(item));
                    parsedLocals.push_back(LocalEntry{std::move(name), std::move(ty), std::move(val)});
                }
            }
        }
        else if (sec.m_Cmd.starts_with("expression -- "))
        {
            evalSections.push_back(sec.m_Lines);
        }
        else if (sec.m_Cmd == "register read" && opts.m_WantRegs)
        {
            for (const auto& line : sec.m_Lines)
            {
                if (regsOut.Items().size() >= k_MaxRegisters)
                {
                    break;
                }
                const std::string_view k_Trim = TrimAscii(line);
                const size_t k_Eq = k_Trim.find(" = ");
                if (k_Eq == std::string_view::npos || k_Eq == 0)
                {
                    continue;
                }
                const std::string_view k_Name = TrimAscii(k_Trim.substr(0, k_Eq));
                const std::string_view k_Val = TrimAscii(k_Trim.substr(k_Eq + 3));
                if (k_Name.empty() || k_Name.find(' ') != std::string_view::npos)
                {
                    continue;
                }
                auto item = Json::Object();
                item.Set("name", Json::String(std::string(k_Name)));
                item.Set("value", Json::String(std::string(k_Val)));
                regsOut.Push(std::move(item));
            }
        }
        else if (sec.m_Cmd.starts_with("memory read "))
        {
            memSections.push_back(sec.m_Lines);
        }
    }

    if (sawExited && !sawStopped)
    {
        outResult.Set("stop_reason", Json::String("exited"));
        return true;
    }

    std::string finalStopReason = "breakpoint";
    if (IsPanicFunction(topFunc))
    {
        finalStopReason = "panic";
    }
    else if (rawStopReason.find("signal") != std::string::npos || rawStopReason.find("exception") != std::string::npos)
    {
        finalStopReason = "exception";
    }
    outResult.Set("stop_reason", Json::String(finalStopReason));
    outResult.Set("location", std::move(locOut));
    outResult.Set("stack", std::move(stackOut));
    outResult.Set("locals", std::move(localsOut));
    outResult.Set("registers", std::move(regsOut));

    auto evalOut = Json::Array();
    for (size_t i = 0; i < opts.m_Evals.size(); ++i)
    {
        const std::string& expr = opts.m_Evals[i];
        auto item = Json::Object();
        item.Set("expr", Json::String(expr));
        bool ok = false;
        std::string errMsg;
        if (i < evalSections.size())
        {
            for (const auto& line : evalSections[i])
            {
                std::string ty;
                std::string lhs;
                std::string val;
                if (ParseLldbTypedBinding(line, ty, lhs, val))
                {
                    item.Set("type", Json::String(ty));
                    item.Set("value", Json::String(val));
                    item.Set("error", Json());
                    ok = true;
                    break;
                }
                const std::string_view k_Trim = TrimAscii(line);
                if (errMsg.empty() && k_Trim.starts_with("error:"))
                {
                    errMsg = std::string(k_Trim);
                }
            }
        }
        if (!ok)
        {
            for (const auto& loc : parsedLocals)
            {
                if (loc.m_Name == expr)
                {
                    item.Set("type", Json::String(loc.m_Type));
                    item.Set("value", Json::String(loc.m_Value));
                    item.Set("error", Json());
                    ok = true;
                    break;
                }
            }
        }
        if (!ok)
        {
            item.Set("type", Json::String(""));
            item.Set("value", Json::String(""));
            item.Set("error", Json::String(errMsg.empty() ? "evaluation failed" : errMsg));
        }
        evalOut.Push(std::move(item));
    }
    outResult.Set("eval", std::move(evalOut));

    auto memOut = Json::Array();
    for (size_t i = 0; i < opts.m_MemSpecs.size(); ++i)
    {
        const auto& spec = opts.m_MemSpecs[i];
        std::string addr;
        std::vector<uint8_t> bytes;
        if (i < memSections.size())
        {
            for (const auto& line : memSections[i])
            {
                const std::string_view k_Trim = TrimAscii(line);
                const size_t k_Colon = k_Trim.find(": ");
                if (k_Colon == std::string_view::npos || !k_Trim.starts_with("0x"))
                {
                    continue;
                }
                if (addr.empty())
                {
                    addr = std::string(k_Trim.substr(0, k_Colon));
                }
                std::string_view rest = k_Trim.substr(k_Colon + 2);
                while (!rest.empty())
                {
                    rest = TrimAscii(rest);
                    const size_t k_Sp = rest.find(' ');
                    const std::string_view k_Tok = (k_Sp == std::string_view::npos) ? rest : rest.substr(0, k_Sp);
                    if (k_Tok.size() == 2 && std::isxdigit(static_cast<unsigned char>(k_Tok[0])) != 0 &&
                        std::isxdigit(static_cast<unsigned char>(k_Tok[1])) != 0)
                    {
                        uint32_t byteVal = 0;
                        const auto [k_P, k_E] = std::from_chars(k_Tok.data(), k_Tok.data() + k_Tok.size(), byteVal, 16);
                        if (k_E == std::errc{} && k_P == k_Tok.data() + k_Tok.size())
                        {
                            bytes.push_back(static_cast<uint8_t>(byteVal));
                        }
                    }
                    else
                    {
                        break;
                    }
                    if (k_Sp == std::string_view::npos)
                    {
                        break;
                    }
                    rest.remove_prefix(k_Sp + 1);
                }
            }
        }
        auto item = Json::Object();
        item.Set("expr", Json::String(spec.m_Raw));
        item.Set("address", Json::String(addr));
        item.Set("length", Json::Number(static_cast<int64_t>(bytes.size())));
        item.Set("hex", Json::String(BytesToHex(bytes)));
        memOut.Push(std::move(item));
    }
    outResult.Set("memory", std::move(memOut));
    return true;
}
} // namespace

auto RunDebugProbeCommand(int argc, char* const* argv) -> int
{
    ProbeOptions opts;
    std::string error;
    if (!ParseArgs(argc, argv, opts, error))
    {
        EmitError(opts, error);
        if (!opts.m_Json)
        {
            PrintUsage(std::cerr);
        }
        return 2;
    }
    if (opts.m_Help)
    {
        PrintUsage(std::cout);
        return 0;
    }

    const Fs::path k_LldbDap = Agni::NativeTools::LldbDap();
    const Fs::path k_Lldb = k_LldbDap.empty() ? Agni::NativeTools::Lldb() : Fs::path{};
    if (k_LldbDap.empty() && k_Lldb.empty())
    {
        EmitError(opts, "lldb-dap and lldb not found (set AGNI_LLDB_DAP or AGNI_LLDB, or install LLVM)");
        return 1;
    }

    TempDirGuard tempDir;
    Fs::path binaryPath;
    std::string buildOutput;
    if (!BuildTargetBinary(opts, tempDir, binaryPath, error, buildOutput))
    {
        EmitError(opts, error, buildOutput);
        return 1;
    }

    Json result;
    const bool k_Ok = !k_LldbDap.empty() ? RunDapSession(opts, binaryPath, k_LldbDap, result, error)
                                         : RunLldbBatchSession(opts, binaryPath, k_Lldb, tempDir, result, error);
    if (!k_Ok)
    {
        EmitError(opts, error);
        return 1;
    }

    if (opts.m_Json)
    {
        std::cout << result.Dump() << '\n';
    }
    else
    {
        EmitTextResult(result);
    }

    const std::string* const k_Reason = result.StringAt("stop_reason");
    return (k_Reason && *k_Reason == "timeout") ? 1 : 0;
}
} // namespace Agni::Cli
