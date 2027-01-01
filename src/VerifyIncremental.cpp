#include "VerifyIncremental.hpp"

#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "support/Fingerprint.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
#include <stdlib.h>
#else
#include <unistd.h>
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- POSIX standard external environ.
extern char** environ;
#endif

namespace Fs = std::filesystem;

namespace Agni
{
namespace
{
constexpr const char* k_RecordMagic = "agni-build-record-2";

using EnvSnapshot = std::vector<std::pair<std::string, std::string>>;

void SetVariable(const char* name, const std::string& value)
{
#ifdef _WIN32
    _putenv_s(name, value.c_str()); // an empty value removes it
#else
    if (value.empty())
    {
        ::unsetenv(name);
    }
    else
    {
        ::setenv(name, value.c_str(), 1);
    }
#endif
}

class ScopedEnvGuard
{
public:
    ScopedEnvGuard() = default;
    ScopedEnvGuard(const ScopedEnvGuard&) = delete;
    auto operator=(const ScopedEnvGuard&) -> ScopedEnvGuard& = delete;
    ~ScopedEnvGuard()
    {
        for (auto it = m_Saved.rbegin(); it != m_Saved.rend(); ++it)
        {
            SetVariable(it->first.c_str(), it->second);
        }
    }

    void Save(const char* name)
    {
        for (const auto& entry : m_Saved)
        {
            if (entry.first == name)
            {
                return;
            }
        }
        const auto k_Val = TryEnvironmentValue(name).value_or(std::nullopt).value_or("");
        m_Saved.emplace_back(name, k_Val);
    }

    void Set(const char* name, const std::string& value)
    {
        Save(name);
        SetVariable(name, value);
    }

private:
    std::vector<std::pair<std::string, std::string>> m_Saved;
};

auto SwitchedOn(const char* suffix) -> bool
{
    const auto k_Value = TryAgniEnv(suffix).value_or(std::nullopt).value_or("");
    return !k_Value.empty() && k_Value != "0";
}

#ifdef _WIN32
auto AsciiLower(char c) -> char
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}
#endif

auto EnvKeysEqual(std::string_view a, std::string_view b) -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
#ifdef _WIN32
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (AsciiLower(a[i]) != AsciiLower(b[i]))
        {
            return false;
        }
    }
    return true;
#else
    return a == b;
#endif
}

auto CanonicalEnvKey(std::string_view key) -> std::string
{
    std::string out(key);
#ifdef _WIN32
    for (char& c : out)
    {
        c = AsciiLower(c);
    }
#endif
    return out;
}

// Explicit allowlist of compiler, cache, and verification settings that affect a build leg.
// Deliberately excludes tokens, credentials, and unrelated ambient process variables.
auto IsAllowlistedBuildLegEnv(std::string_view key) -> bool
{
    static constexpr std::string_view k_Allowed[] = {
        "AGNI_BACKEND",
        "AGNI_BUILD_DIR",
        "AGNI_CACHE_DIR",
        "AGNI_DAEMON",
        "AGNI_DEV_SHARED_DEPS",
        "AGNI_FRONTEND_THREADS",
        "AGNI_INSTANCE_VERDICT_CACHE",
        "AGNI_JOBS",
        "AGNI_MAX_GLOBAL_JOBS",
        "AGNI_NO_INCREMENTAL",
        "AGNI_PARALLEL_BODIES",
        "AGNI_PARTITION_CACHE",
        "AGNI_STD_CACHE",
        "AGNI_STD_CACHE_MAX_MIB",
        "AGNI_STD_SAFETY_LINT",
        "AGNI_STD_SNAPSHOT",
        "AGNI_VERIFY_INCREMENTAL",
        "AGNI_INTERNAL_BUILD_FN_REUSE",
        "AGNI_INTERNAL_BUILD_RECORD",
        "AGNI_INTERNAL_CHECK_CACHE",
        "AGNI_INTERNAL_CHECK_CACHE_CHECKED",
        "AGNI_INTERNAL_DISABLE_DEV_SHARED_DEPS",
        "AGNI_INTERNAL_FN_REUSE",
        "AGNI_INTERNAL_GENERIC_BODY_SHARING",
        "AGNI_INTERNAL_INSTANCE_VERDICT_CACHE",
        "AGNI_INTERNAL_NO_STAT_CACHE",
        "AGNI_INTERNAL_NOOP",
        "AGNI_INTERNAL_NOOP_CHECKED",
        "AGNI_INTERNAL_O1_PIPELINE",
        "AGNI_INTERNAL_O2_CGUS",
        "AGNI_INTERNAL_PARTITION_MEMO",
        "AGNI_INTERNAL_QUERY_INDEX",
        "AGNI_INTERNAL_STD_BUNDLE",
        "AGNI_INTERNAL_STD_SNAPSHOT_STRICT",
        "AGNI_INTERNAL_SUMMARIES",
        "AGNI_INTERNAL_TIMINGS_DETAIL",
        "AGNI_INTERNAL_TIMINGS_ORIGIN",
        "AGNI_INTERNAL_VERIFY_INCREMENTAL",
        "AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES",
    };
    for (const std::string_view k_Entry : k_Allowed)
    {
        if (EnvKeysEqual(key, k_Entry))
        {
            return true;
        }
    }
    return false;
}

auto CaptureAllowlistedBuildLegEnv() -> EnvSnapshot
{
#ifdef _WIN32
    const char* const* const k_Variables = _environ;
#else
    const char* const* const k_Variables = environ;
#endif
    std::map<std::string, std::pair<std::string, std::string>> sorted;
    for (const char* const* variable = k_Variables; variable && *variable; ++variable)
    {
        const std::string_view k_Entry(*variable);
        const size_t k_Eq = k_Entry.find('=');
        if (k_Eq == std::string_view::npos || k_Eq == 0)
        {
            continue;
        }
        const std::string_view k_Key = k_Entry.substr(0, k_Eq);
        if (!IsAllowlistedBuildLegEnv(k_Key))
        {
            continue;
        }
        sorted.insert_or_assign(CanonicalEnvKey(k_Key),
                                std::make_pair(std::string(k_Key), std::string(k_Entry.substr(k_Eq + 1))));
    }
    EnvSnapshot out;
    out.reserve(sorted.size());
    for (auto& entry : sorted)
    {
        out.push_back(std::move(entry.second));
    }
    return out;
}

auto PathToUtf8(const Fs::path& path) -> std::string
{
#ifdef _WIN32
    const auto k_U8 = path.u8string();
    std::string out;
    out.reserve(k_U8.size());
    for (const char8_t k_Ch : k_U8)
    {
        out.push_back(static_cast<char>(k_Ch));
    }
    return out;
#else
    return path.string();
#endif
}

auto PathFromUtf8(std::string_view text) -> Fs::path
{
#ifdef _WIN32
    std::u8string u8;
    u8.reserve(text.size());
    for (const char k_Ch : text)
    {
        u8.push_back(static_cast<char8_t>(k_Ch));
    }
    return Fs::path(u8);
#else
    return Fs::path(text);
#endif
}

auto HexDigit(unsigned value) -> char
{
    static constexpr char k_Digits[] = "0123456789abcdef";
    return k_Digits[value & 0x0FU];
}

auto FromHexDigit(char c) -> std::optional<unsigned>
{
    if (c >= '0' && c <= '9')
    {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f')
    {
        return static_cast<unsigned>(c - 'a' + 10);
    }
    if (c >= 'A' && c <= 'F')
    {
        return static_cast<unsigned>(c - 'A' + 10);
    }
    return std::nullopt;
}

auto SplitTabs(std::string_view line) -> std::vector<std::string_view>
{
    std::vector<std::string_view> fields;
    size_t at = 0;
    for (;;)
    {
        const auto k_Tab = line.find('\t', at);
        fields.push_back(line.substr(at, k_Tab == std::string_view::npos ? std::string_view::npos : k_Tab - at));
        if (k_Tab == std::string_view::npos)
        {
            return fields;
        }
        at = k_Tab + 1;
    }
}

auto ParseStrictIndex(std::string_view text) -> std::optional<size_t>
{
    if (text.empty())
    {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (k_Ec != std::errc{} || k_Ptr != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

auto ParseBoolField(std::string_view text) -> std::optional<bool>
{
    if (text == "0")
    {
        return false;
    }
    if (text == "1")
    {
        return true;
    }
    return std::nullopt;
}

// The record a child wrote, or nothing (it failed before writing one, or the file is not one).
auto ReadRecord(const Fs::path& file) -> std::optional<BuildRecord>
{
    std::error_code error;
    if (!Fs::is_regular_file(file, error))
    {
        return std::nullopt;
    }
    const auto k_Content = TryReadWholeFile(file);
    if (!k_Content)
    {
        return std::nullopt;
    }
    return ParseBuildRecord(*k_Content);
}

auto TempName() -> std::string
{
#ifdef _WIN32
    const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
    const auto k_Pid = static_cast<unsigned long long>(getpid());
#endif
    const auto k_Now = std::chrono::steady_clock::now().time_since_epoch().count();
    return "agni-verify-" + std::to_string(k_Pid) + "-" + std::to_string(k_Now);
}

auto HasArgument(const std::vector<std::string>& arguments, const std::string& name) -> bool
{
    for (const auto& argument : arguments)
    {
        if (argument == name)
        {
            return true;
        }
    }
    return false;
}

// The value of the last `name VALUE` pair (the compiler's parser keeps the last one).
auto LastValue(const std::vector<std::string>& arguments, const std::string& name) -> std::optional<std::string>
{
    std::optional<std::string> found;
    for (size_t i = 0; i + 1 < arguments.size(); ++i)
    {
        if (arguments[i] == name)
        {
            found = arguments[i + 1];
        }
    }
    return found;
}

auto WindowsDebugBuild(const std::vector<std::string>& arguments) -> bool
{
#ifdef _WIN32
    bool debug = false;
    for (const auto& argument : arguments)
    {
        if (argument.starts_with("--debug="))
        {
            debug = argument != "--debug=none"; // the last one wins, as in the parser
        }
    }
    return debug;
#else
    (void)arguments;
    return false;
#endif
}

auto CommandText(const std::vector<std::string>& command) -> std::string
{
    std::string text;
    for (const auto& argument : command)
    {
        text += argument;
        text += '\n';
    }
    return text;
}

void CopyIfPresent(const Fs::path& from, const Fs::path& to)
{
    std::error_code error;
    if (!from.empty() && Fs::is_regular_file(from, error))
    {
        Fs::copy_file(from, to, Fs::copy_options::overwrite_existing, error);
    }
}

auto FormatEnvSection(const EnvSnapshot& env) -> std::string
{
    std::string text;
    for (const auto& entry : env)
    {
        text += entry.first;
        text += '=';
        text += EncodeBuildRecordField(entry.second);
        text += '\n';
    }
    return text;
}

auto FormatEnvDiffSection(const EnvSnapshot& incrementalEnv, const EnvSnapshot& cleanEnv) -> std::string
{
    std::map<std::string, std::pair<std::string, std::optional<std::string>>> incMap;
    for (const auto& entry : incrementalEnv)
    {
        incMap.insert_or_assign(CanonicalEnvKey(entry.first),
                                std::make_pair(entry.first, std::optional<std::string>(entry.second)));
    }
    std::map<std::string, std::pair<std::string, std::optional<std::string>>> cleanMap;
    for (const auto& entry : cleanEnv)
    {
        cleanMap.insert_or_assign(CanonicalEnvKey(entry.first),
                                  std::make_pair(entry.first, std::optional<std::string>(entry.second)));
    }
    std::map<std::string, std::string> allKeys;
    for (const auto& entry : incMap)
    {
        allKeys.emplace(entry.first, entry.second.first);
    }
    for (const auto& entry : cleanMap)
    {
        allKeys.emplace(entry.first, entry.second.first);
    }
    std::string text;
    for (const auto& entry : allKeys)
    {
        const auto k_IncIt = incMap.find(entry.first);
        const auto k_CleanIt = cleanMap.find(entry.first);
        const std::optional<std::string> k_IncVal =
            k_IncIt != incMap.end() ? k_IncIt->second.second : std::optional<std::string>{};
        const std::optional<std::string> k_CleanVal =
            k_CleanIt != cleanMap.end() ? k_CleanIt->second.second : std::optional<std::string>{};
        if (k_IncVal == k_CleanVal)
        {
            continue;
        }
        text += entry.second;
        text += ": incremental=";
        text += k_IncVal ? EncodeBuildRecordField(*k_IncVal) : std::string("<unset>");
        text += " | clean=";
        text += k_CleanVal ? EncodeBuildRecordField(*k_CleanVal) : std::string("<unset>");
        text += '\n';
    }
    return text;
}

// The dump a mismatch leaves for the bug report: how both builds ran, each leg's effective
// allowlisted environment, their differences, and the differing objects/executables.
void WriteDump(const Fs::path& dir, const std::vector<std::string>& incremental, const EnvSnapshot& incrementalEnv,
               const std::vector<std::string>& clean, const EnvSnapshot& cleanEnv,
               const std::vector<std::string>& arguments, const std::string& difference)
{
    std::error_code cwdEc;
    const auto k_Cwd = Fs::current_path(cwdEc);
    const std::string k_Inputs =
        "difference: " + difference + "\ncwd: " + (cwdEc ? "" : k_Cwd.string()) + "\n\n[incremental command]\n" +
        CommandText(incremental) + "\n[incremental environment]\n" + FormatEnvSection(incrementalEnv) +
        "\n[clean command]\n" + CommandText(clean) + "\n[clean environment]\n" + FormatEnvSection(cleanEnv) +
        "\n[environment differences]\n" + FormatEnvDiffSection(incrementalEnv, cleanEnv);
    if (const auto k_Wrote = TryWriteWholeFile(dir / "inputs.txt", k_Inputs); !k_Wrote)
    {
        std::fprintf(stderr, "warning: cannot write %s: %s\n", (dir / "inputs.txt").string().c_str(),
                     k_Wrote.error().c_str());
    }
    if (const auto k_Plan = LastValue(arguments, "--source-plan"))
    {
        CopyIfPresent(*k_Plan, dir / "inputs.toml"); // crux removes its plan file after the build
    }
}
} // namespace

auto EncodeBuildRecordField(std::string_view value) -> std::string
{
    std::string out;
    out.reserve(value.size());
    for (const char k_Ch : value)
    {
        const unsigned char k_Byte = static_cast<unsigned char>(k_Ch);
        switch (k_Ch)
        {
        case '\\':
            out += "\\\\";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '|':
            out += "\\|";
            break;
        default:
            if (k_Byte < 0x20U || k_Byte == 0x7FU)
            {
                out += "\\x";
                out.push_back(HexDigit(k_Byte >> 4U));
                out.push_back(HexDigit(k_Byte & 0x0FU));
            }
            else
            {
                out.push_back(k_Ch);
            }
            break;
        }
    }
    return out;
}

auto DecodeBuildRecordField(std::string_view encoded) -> std::optional<std::string>
{
    std::string out;
    out.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i)
    {
        const char k_Ch = encoded[i];
        const unsigned char k_Byte = static_cast<unsigned char>(k_Ch);
        if (k_Ch == '\t' || k_Ch == '\n' || k_Ch == '\r' || k_Ch == '|' || k_Byte < 0x20U || k_Byte == 0x7FU)
        {
            return std::nullopt;
        }
        if (k_Ch != '\\')
        {
            out.push_back(k_Ch);
            continue;
        }
        if (i + 1 >= encoded.size())
        {
            return std::nullopt;
        }
        const char k_Esc = encoded[++i];
        switch (k_Esc)
        {
        case '\\':
            out.push_back('\\');
            break;
        case 't':
            out.push_back('\t');
            break;
        case 'n':
            out.push_back('\n');
            break;
        case 'r':
            out.push_back('\r');
            break;
        case '|':
            out.push_back('|');
            break;
        case 'x':
        {
            if (i + 2 >= encoded.size())
            {
                return std::nullopt;
            }
            const auto k_Hi = FromHexDigit(encoded[i + 1]);
            const auto k_Lo = FromHexDigit(encoded[i + 2]);
            if (!k_Hi || !k_Lo)
            {
                return std::nullopt;
            }
            out.push_back(static_cast<char>((*k_Hi << 4U) | *k_Lo));
            i += 2;
            break;
        }
        default:
            return std::nullopt;
        }
    }
    return out;
}

auto ParseBuildRecord(std::string_view content) -> std::optional<BuildRecord>
{
    if (content.empty() || content.back() != '\n')
    {
        return std::nullopt;
    }
    size_t pos = 0;
    const size_t k_HeaderEnd = content.find('\n', pos);
    if (k_HeaderEnd == std::string_view::npos || content.substr(pos, k_HeaderEnd - pos) != k_RecordMagic)
    {
        return std::nullopt;
    }
    pos = k_HeaderEnd + 1;

    BuildRecord record;
    bool hasOutput = false;
    bool hasNoop = false;
    while (pos < content.size())
    {
        const size_t k_LineEnd = content.find('\n', pos);
        if (k_LineEnd == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Line = content.substr(pos, k_LineEnd - pos);
        pos = k_LineEnd + 1;
        if (k_Line.empty())
        {
            return std::nullopt;
        }
        const auto k_Fields = SplitTabs(k_Line);
        if (k_Fields[0] == "output" && k_Fields.size() == 2 && !hasOutput)
        {
            const auto k_Decoded = DecodeBuildRecordField(k_Fields[1]);
            if (!k_Decoded)
            {
                return std::nullopt;
            }
            record.m_Output = PathFromUtf8(*k_Decoded);
            hasOutput = true;
        }
        else if (k_Fields[0] == "noop" && k_Fields.size() == 2 && !hasNoop)
        {
            const auto k_Noop = ParseBoolField(k_Fields[1]);
            if (!k_Noop)
            {
                return std::nullopt;
            }
            record.m_Noop = *k_Noop;
            hasNoop = true;
        }
        else if (k_Fields[0] == "cgu" && k_Fields.size() == 7)
        {
            const auto k_Idx = ParseStrictIndex(k_Fields[1]);
            const auto k_Name = DecodeBuildRecordField(k_Fields[2]);
            const auto k_Key = DecodeBuildRecordField(k_Fields[3]);
            const auto k_Digest = DecodeBuildRecordField(k_Fields[4]);
            const auto k_Reused = ParseBoolField(k_Fields[5]);
            const auto k_Object = DecodeBuildRecordField(k_Fields[6]);
            if (!k_Idx || *k_Idx != record.m_Cgus.size() || !k_Name || !k_Key || !k_Digest || !k_Reused || !k_Object)
            {
                return std::nullopt;
            }
            record.m_Cgus.push_back({*k_Idx, *k_Name, *k_Key, *k_Digest, *k_Reused, PathFromUtf8(*k_Object)});
        }
        else
        {
            return std::nullopt;
        }
    }
    if (!hasOutput || !hasNoop || (record.m_Noop && !record.m_Cgus.empty()))
    {
        return std::nullopt;
    }
    return record;
}

auto BuildRecordHeader(const Fs::path& output, bool noop) -> std::string
{
    return std::string(k_RecordMagic) + "\noutput\t" + EncodeBuildRecordField(PathToUtf8(output)) + "\nnoop\t" +
           (noop ? "1" : "0") + "\n";
}

auto BuildRecordCgu(size_t index, const std::string& name, const std::string& key, const std::string& digest,
                    bool reused, const Fs::path& object) -> std::string
{
    return "cgu\t" + std::to_string(index) + '\t' + EncodeBuildRecordField(name) + '\t' + EncodeBuildRecordField(key) +
           '\t' + EncodeBuildRecordField(digest) + '\t' + (reused ? "1" : "0") + '\t' +
           EncodeBuildRecordField(PathToUtf8(object)) + '\n';
}

auto VerifyIncrementalArguments(int argc, const char* const* argv) -> std::optional<std::vector<std::string>>
{
    if (argc < 2 || std::string_view(argv[1]) != "build")
    {
        return std::nullopt;
    }
    bool requested = SwitchedOn("VERIFY_INCREMENTAL");
    std::vector<std::string> arguments;
    for (int i = 1; i < argc; ++i)
    {
        if (std::string_view(argv[i]) == "--verify-incremental")
        {
            requested = true;
        }
        else
        {
            arguments.emplace_back(argv[i]);
        }
    }
    if (!requested)
    {
        return std::nullopt;
    }
    return arguments;
}

auto VerifyIncremental(const std::vector<std::string>& arguments) -> int
{
    // The children must not verify again (nor take this process's kill switch: the first one
    // is the incremental build under test).
    ScopedEnvGuard envGuard;
    envGuard.Set("AGNI_VERIFY_INCREMENTAL", "");
    const std::string k_Brand(k_ToolName);
    for (const char* refused : {"--emit-obj", "--emit-llvm", "--no-incremental"})
    {
        if (HasArgument(arguments, refused))
        {
            std::fprintf(stderr, "%s: error: --verify-incremental does not combine with %s\n", k_Brand.c_str(),
                         refused);
            return 1;
        }
    }
    if (SwitchedOn("NO_INCREMENTAL"))
    {
        std::fprintf(stderr,
                     "%s: error: --verify-incremental with AGNI_NO_INCREMENTAL "
                     "set compares two clean builds; unset it\n",
                     k_Brand.c_str());
        return 1;
    }
    const auto k_SelfRes = TryExecutablePath();
    if (!k_SelfRes)
    {
        std::fprintf(stderr, "%s: error: %s\n", k_Brand.c_str(), k_SelfRes.error().c_str());
        return 1;
    }
    const auto k_Self = k_SelfRes->string();
    std::error_code dirEc;
    const auto k_SysTmp = Fs::temp_directory_path(dirEc);
    if (dirEc || k_SysTmp.empty())
    {
        std::fprintf(stderr, "%s: error: cannot locate temporary directory: %s\n", k_Brand.c_str(),
                     dirEc.message().c_str());
        return 1;
    }
    const auto k_Dir = k_SysTmp / TempName();
    Fs::create_directories(k_Dir / "clean", dirEc);
    if (dirEc)
    {
        std::fprintf(stderr, "%s: error: cannot create temporary directory %s: %s\n", k_Brand.c_str(),
                     (k_Dir / "clean").string().c_str(), dirEc.message().c_str());
        return 1;
    }
    const auto k_IncrementalRecord = k_Dir / "incremental.record";
    const auto k_CleanRecord = k_Dir / "clean.record";

    std::vector<std::string> incremental{k_Self};
    incremental.insert(incremental.end(), arguments.begin(), arguments.end());
    // Phase 3A: disable global stdlib cache and stat-index under --verify-incremental by default
    // so verification validates full fresh hashing and compilation cleanly. Setting
    // `AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES=1` keeps both fast caches enabled on the incremental
    // leg while still comparing byte-for-byte against the pure clean shadow build.
    const bool k_KeepFastCaches = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES").value_or(std::nullopt) ==
                                  std::optional<std::string>("1");
    envGuard.Set("AGNI_INTERNAL_VERIFY_INCREMENTAL", k_KeepFastCaches ? "" : "1");
    envGuard.Set("AGNI_INTERNAL_DISABLE_DEV_SHARED_DEPS", "1");
    envGuard.Set("AGNI_INTERNAL_BUILD_RECORD", k_IncrementalRecord.string());
    // A Windows debug executable cannot be compared (D-P2.57): skip the input-manifest no-op
    // (the driver's "checked to a miss" hint), so the CGU objects are compared instead.
    if (WindowsDebugBuild(arguments))
    {
        envGuard.Set("AGNI_INTERNAL_NOOP_CHECKED", "miss");
    }
    const EnvSnapshot k_IncrementalEnv = CaptureAllowlistedBuildLegEnv();
    const auto k_IncrementalRun = TryRunProcess(incremental);
    const int k_IncrementalCode = k_IncrementalRun ? *k_IncrementalRun : 1;
    envGuard.Set("AGNI_INTERNAL_NOOP_CHECKED", "");
    const auto k_IncrementalBuilt = ReadRecord(k_IncrementalRecord);

    // The shadow: a clean-equivalent build of the same request into the temp directory, at the
    // same output file name (the executable embeds it).
    const auto k_Name = k_IncrementalBuilt ? k_IncrementalBuilt->m_Output.filename() : Fs::path("out");
    std::vector<std::string> clean = incremental;
    clean.insert(clean.end(),
                 {"--no-incremental", "--cache-root", (k_Dir / "clean" / "cache").string(), "-o",
                  (k_Dir / "clean" / k_Name).string(), "--timings", (k_Dir / "clean" / "timings.json").string()});
    envGuard.Set("AGNI_INTERNAL_VERIFY_INCREMENTAL", "1");
    envGuard.Set("AGNI_INTERNAL_BUILD_RECORD", k_CleanRecord.string());
    const EnvSnapshot k_CleanEnv = CaptureAllowlistedBuildLegEnv();
    const auto k_ShadowRes = TryCaptureProcess(clean);
    const ProcessOutput k_Shadow = k_ShadowRes ? *k_ShadowRes : ProcessOutput{1, {}, k_ShadowRes.error() + "\n"};
    SetVariable("AGNI_INTERNAL_BUILD_RECORD", "");
    SetVariable("AGNI_INTERNAL_VERIFY_INCREMENTAL", "");
    SetVariable("AGNI_INTERNAL_DISABLE_DEV_SHARED_DEPS", "");
    if (const auto k_Wrote = TryWriteWholeFile(k_Dir / "clean" / "output.txt", k_Shadow.m_Out + k_Shadow.m_Err);
        !k_Wrote)
    {
        std::fprintf(stderr, "warning: cannot write %s: %s\n", (k_Dir / "clean" / "output.txt").string().c_str(),
                     k_Wrote.error().c_str());
    }
    const auto k_CleanBuilt = ReadRecord(k_CleanRecord);

    std::string difference;
    std::vector<std::pair<Fs::path, Fs::path>> evidence; // (incremental, clean) files to keep
    if (k_IncrementalCode != k_Shadow.m_ExitCode)
    {
        difference = "the incremental build exited " + std::to_string(k_IncrementalCode) + ", a clean build " +
                     std::to_string(k_Shadow.m_ExitCode) + " (clean output in clean/output.txt)";
    }
    else if (k_IncrementalCode == 0)
    {
        if (!k_IncrementalBuilt || !k_CleanBuilt)
        {
            difference = "a build wrote no build record (internal error)";
        }
        else
        {
            const auto& a = *k_IncrementalBuilt;
            const auto& b = *k_CleanBuilt;
            if (!a.m_Noop)
            { // a no-op hit links nothing: only its executable is compared
                if (a.m_Cgus.size() != b.m_Cgus.size())
                {
                    difference = "the incremental build has " + std::to_string(a.m_Cgus.size()) +
                                 " CGUs, a clean build " + std::to_string(b.m_Cgus.size());
                }
                for (size_t i = 0; difference.empty() && i < a.m_Cgus.size(); ++i)
                {
                    if (a.m_Cgus[i].m_Name != b.m_Cgus[i].m_Name)
                    {
                        difference = "CGU " + std::to_string(i) + " is `" + a.m_Cgus[i].m_Name + "` incrementally, `" +
                                     b.m_Cgus[i].m_Name + "` clean";
                    }
                    else if (a.m_Cgus[i].m_Digest != b.m_Cgus[i].m_Digest)
                    {
                        difference = "CGU " + std::to_string(i) + " (module `" + a.m_Cgus[i].m_Name +
                                     "`) object differs" +
                                     (a.m_Cgus[i].m_Reused ? " (the incremental build reused a cached object)"
                                                           : " (both built)") +
                                     "; incremental key " + a.m_Cgus[i].m_Key + ", clean key " + b.m_Cgus[i].m_Key;
                        evidence.emplace_back(a.m_Cgus[i].m_Object, b.m_Cgus[i].m_Object);
                    }
                }
            }
            if (difference.empty() && !WindowsDebugBuild(arguments))
            {
                std::error_code error;
                const bool k_Both = Fs::is_regular_file(a.m_Output, error) && Fs::is_regular_file(b.m_Output, error);
                bool match = false;
                if (k_Both)
                {
                    const auto k_AFp = TryFileFingerprint(a.m_Output);
                    const auto k_BFp = TryFileFingerprint(b.m_Output);
                    match = k_AFp && k_BFp && *k_AFp == *k_BFp;
                }
                if (!match)
                {
                    difference = "the executable " + a.m_Output.string() + " differs from a clean build's" +
                                 (a.m_Noop ? " (incremental: a no-op hit)" : "");
                    evidence.emplace_back(a.m_Output, b.m_Output);
                }
            }
        }
    }
    if (!difference.empty())
    {
        WriteDump(k_Dir, incremental, k_IncrementalEnv, clean, k_CleanEnv, arguments, difference);
        for (auto const& i : evidence)
        {
            const auto k_Ext = i.first.extension().string();
            CopyIfPresent(i.first, k_Dir / ("incremental" + k_Ext));
            CopyIfPresent(i.second, k_Dir / ("clean" + k_Ext));
        }
        std::fprintf(stderr,
                     "%s: error: --verify-incremental: the incremental build differs from a "
                     "clean build: %s\n"
                     "%s: note: repro dump kept in %s (inputs.txt, incremental.record + "
                     "clean.record with keys, both objects); please report\n",
                     k_Brand.c_str(), difference.c_str(), k_Brand.c_str(), k_Dir.string().c_str());
        return 1;
    }
    std::error_code ignored;
    Fs::remove_all(k_Dir, ignored);
    if (k_IncrementalCode == 0 && k_IncrementalBuilt)
    {
        const auto k_What = k_IncrementalBuilt->m_Noop ? std::string("no-op hit: executable")
                                                       : std::to_string(k_IncrementalBuilt->m_Cgus.size()) + " CGUs" +
                                                             (WindowsDebugBuild(arguments) ? "" : " + executable");
        std::fprintf(stderr, "%s: --verify-incremental: matches a clean build (%s)\n", k_Brand.c_str(), k_What.c_str());
    }
    return k_IncrementalCode;
}
} // namespace Agni
