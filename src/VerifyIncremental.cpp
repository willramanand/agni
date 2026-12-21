#include "VerifyIncremental.hpp"

#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "support/Fingerprint.hpp"
#include "support/ToolName.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <sstream>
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
constexpr const char* k_RecordMagic = "crux-build-record-1";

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

auto SwitchedOn(const char* suffix) -> bool
{
    const auto k_Value = TryAgniEnv(suffix).value_or(std::nullopt).value_or("");
    return !k_Value.empty() && k_Value != "0";
}

struct BuildRecord
{
    struct Cgu
    {
        std::string m_Name, m_Key, m_Digest;
        bool m_Reused = false;
        Fs::path m_Object;
    };
    Fs::path m_Output;
    bool m_Noop = false;
    std::vector<Cgu> m_Cgus;
};

auto SplitTabs(const std::string& line) -> std::vector<std::string>
{
    std::vector<std::string> fields;
    size_t at = 0;
    for (;;)
    {
        const auto k_Tab = line.find('\t', at);
        fields.push_back(line.substr(at, k_Tab == std::string::npos ? std::string::npos : k_Tab - at));
        if (k_Tab == std::string::npos)
        {
            return fields;
        }
        at = k_Tab + 1;
    }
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
    std::istringstream lines(*k_Content);
    std::string line;
    if (!std::getline(lines, line) || line != k_RecordMagic)
    {
        return std::nullopt;
    }
    BuildRecord record;
    while (std::getline(lines, line))
    {
        const auto k_Fields = SplitTabs(line);
        if (k_Fields[0] == "output" && k_Fields.size() == 2)
        {
            record.m_Output = k_Fields[1];
        }
        else if (k_Fields[0] == "noop" && k_Fields.size() == 2)
        {
            record.m_Noop = k_Fields[1] == "1";
        }
        else if (k_Fields[0] == "cgu" && k_Fields.size() == 7)
        {
            record.m_Cgus.push_back({k_Fields[2], k_Fields[3], k_Fields[4], k_Fields[5] == "1", k_Fields[6]});
        }
        else
        {
            return std::nullopt;
        }
    }
    return record;
}

auto TempName() -> std::string
{
#ifdef _WIN32
    const auto k_Pid = static_cast<unsigned long long>(_getpid());
#else
    const auto k_Pid = static_cast<unsigned long long>(getpid());
#endif
    const auto k_Now = std::chrono::steady_clock::now().time_since_epoch().count();
    return "crux-verify-" + std::to_string(k_Pid) + "-" + std::to_string(k_Now);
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

// The dump a mismatch leaves for the bug report: how both builds ran, what they recorded, the
// first differing objects (and executables).
void WriteDump(const Fs::path& dir, const std::vector<std::string>& incremental, const std::vector<std::string>& clean,
               const std::vector<std::string>& arguments, const std::string& difference)
{
    std::error_code cwdEc;
    const auto k_Cwd = Fs::current_path(cwdEc);
    std::string inputs = "difference: " + difference + "\ncwd: " + (cwdEc ? "" : k_Cwd.string()) +
                         "\n\n[incremental command]\n" + CommandText(incremental) + "\n[clean command]\n" +
                         CommandText(clean) + "\n[environment]\n";
#ifdef _WIN32
    const char* const* const k_Variables = _environ;
#else
    const char* const* const k_Variables = environ;
#endif
    for (const char* const* variable = k_Variables; variable && *variable; ++variable)
    {
        const std::string_view k_Entry(*variable);
        if (k_Entry.starts_with("AGNI_") || k_Entry.starts_with("CRUX_"))
        {
            inputs += *variable;
            inputs += '\n';
        }
    }
    if (const auto k_Wrote = TryWriteWholeFile(dir / "inputs.txt", inputs); !k_Wrote)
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

auto BuildRecordHeader(const Fs::path& output, bool noop) -> std::string
{
    return std::string(k_RecordMagic) + "\noutput\t" + output.string() + "\nnoop\t" + (noop ? "1" : "0") + "\n";
}

auto BuildRecordCgu(size_t index, const std::string& name, const std::string& key, const std::string& digest,
                    bool reused, const Fs::path& object) -> std::string
{
    return "cgu\t" + std::to_string(index) + '\t' + name + '\t' + key + '\t' + digest + '\t' + (reused ? "1" : "0") +
           '\t' + object.string() + '\n';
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
    SetVariable("AGNI_VERIFY_INCREMENTAL", "");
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
    SetVariable("AGNI_INTERNAL_VERIFY_INCREMENTAL", k_KeepFastCaches ? "" : "1");
    SetVariable("AGNI_INTERNAL_DISABLE_DEV_SHARED_DEPS", "1");
    SetVariable("AGNI_INTERNAL_BUILD_RECORD", k_IncrementalRecord.string());
    // A Windows debug executable cannot be compared (D-P2.57): skip the input-manifest no-op
    // (the driver's "checked to a miss" hint), so the CGU objects are compared instead.
    if (WindowsDebugBuild(arguments))
    {
        SetVariable("AGNI_INTERNAL_NOOP_CHECKED", "miss");
    }
    const auto k_IncrementalRun = TryRunProcess(incremental);
    const int k_IncrementalCode = k_IncrementalRun ? *k_IncrementalRun : 1;
    SetVariable("AGNI_INTERNAL_NOOP_CHECKED", "");
    const auto k_IncrementalBuilt = ReadRecord(k_IncrementalRecord);

    // The shadow: a clean-equivalent build of the same request into the temp directory, at the
    // same output file name (the executable embeds it).
    const auto k_Name = k_IncrementalBuilt ? k_IncrementalBuilt->m_Output.filename() : Fs::path("out");
    std::vector<std::string> clean = incremental;
    clean.insert(clean.end(),
                 {"--no-incremental", "--cache-root", (k_Dir / "clean" / "cache").string(), "-o",
                  (k_Dir / "clean" / k_Name).string(), "--timings", (k_Dir / "clean" / "timings.json").string()});
    SetVariable("AGNI_INTERNAL_VERIFY_INCREMENTAL", "1");
    SetVariable("AGNI_INTERNAL_BUILD_RECORD", k_CleanRecord.string());
    const auto k_ShadowRes = TryCaptureProcess(clean);
    const ProcessOutput k_Shadow = k_ShadowRes ? *k_ShadowRes : ProcessOutput{1, {}, k_ShadowRes.error() + "\n"};
    SetVariable("AGNI_INTERNAL_BUILD_RECORD", "");
    SetVariable("AGNI_INTERNAL_VERIFY_INCREMENTAL", "");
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
        WriteDump(k_Dir, incremental, clean, arguments, difference);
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
