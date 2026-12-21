#include <stdio.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "agni_fmt.h"
#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "format/Formatter.hpp"
#include "LintPolicy.hpp"
#include "model/LanguageMode.hpp"
#include "package/Discovery.hpp"
#include "package/SourceWalk.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/SourceLimits.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "support/ToolName.hpp"
#include "syntax/Parser.hpp"
#include "TomlInclude.hpp"
#include "Utf8.h"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h> // IWYU pragma: keep
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
// Shell declarations require the types and macros from windows.h.
#include <shellapi.h>
#else
#include <csignal>
#endif

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
struct FileEdit
{
    Fs::path m_Logical, m_Target, m_Config;
    std::string m_Original, m_Formatted;
    bool m_Written = false;
    [[nodiscard]]
    auto Changed() const -> bool
    {
        return m_Original != m_Formatted;
    }
};
// Source reads are bounded by the bytes read, not the stat size, which a
// growing file or a /proc-style file (size 0) understates.
auto SourceText(const FileEdit& edit) -> std::expected<std::string, FormatError>
{
    auto source = ReadBounded(edit.m_Target, SourceSizeLimit());
    if (source.m_Status == BoundedRead::Status::TooLarge)
    {
        return std::unexpected(
            FormatError("FMT0001", "source exceeds " + SourceSizeLimitText() + ": " + edit.m_Logical.string()));
    }
    if (source.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected(FormatError("FMT0002", "cannot read source: " + edit.m_Logical.string()));
    }
    return std::move(source.m_Text);
}
// The target still holds exactly the bytes that were formatted (no larger read
// than that).
auto Unchanged(const FileEdit& edit) -> bool
{
    const auto k_Current = ReadBounded(edit.m_Target, edit.m_Original.size());
    return k_Current.m_Status == BoundedRead::Status::Ok && k_Current.m_Text == edit.m_Original;
}
auto Replace(FileEdit& edit) -> std::expected<void, FormatError>
{
    Fs::path directory;
    Fs::path temporary;
    std::random_device random;
    for (size_t attempt = 0; attempt < 16; ++attempt)
    {
        auto candidate =
            edit.m_Target.parent_path() / (".agni-fmt-" + std::to_string(random()) + '-' + std::to_string(random()));
        std::error_code ec;
        if (Fs::create_directory(candidate, ec) && !ec)
        {
            directory = std::move(candidate);
            temporary = directory / "source";
            break;
        }
    }
    if (directory.empty())
    {
        return std::unexpected(
            FormatError("FMT0002", "cannot prepare an atomic source replacement: " + edit.m_Logical.string()));
    }
    struct TempCleanup
    {
        Fs::path m_Temporary;
        Fs::path m_Directory;
        bool m_Active = true;
        ~TempCleanup()
        {
            if (!m_Active)
            {
                return;
            }
            std::error_code error;
            if (!m_Temporary.empty())
            {
                Fs::remove(m_Temporary, error);
            }
            Fs::remove(m_Directory, error);
        }
    } cleanup{temporary, directory};
    if (const auto k_Written = TryWriteWholeFile(temporary, edit.m_Formatted); !k_Written)
    {
        return std::unexpected(
            FormatError("FMT0002", "cannot completely write formatted source: " + edit.m_Logical.string()));
    }
    std::error_code ec;
    const auto k_Status = Fs::status(edit.m_Target, ec);
    if (ec)
    {
        return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    Fs::permissions(temporary, k_Status.permissions(), ec);
    if (ec)
    {
        return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    if (!Unchanged(edit))
    {
        return std::unexpected(
            FormatError("FMT0002", "source changed during formatting; retry: " + edit.m_Logical.string()));
    }
    if (const auto k_Published = TryPublishFile(temporary, edit.m_Target); !k_Published)
    {
        return std::unexpected(FormatError("FMT0002", k_Published.error()));
    }
    edit.m_Written = true;
    cleanup.m_Active = false;
    std::error_code cleanupError;
    Fs::remove(directory, cleanupError);
    return {};
}
// The executable owns the argument vector, stdin and engine selection.
// No pointer passed to Agni outlives this call. Windows OsString uses WTF-8,
// including unpaired UTF-16 surrogates. Narrow CRT argv would lose them.
auto BytesToString(const uint8_t* data, size_t len) -> std::string
{
    std::string out;
    if (data == nullptr || len == 0)
    {
        return out;
    }
    out.resize(len);
    std::memcpy(out.data(), data, len);
    return out;
}
#ifdef _WIN32
void AppendWindowsArg(std::vector<uint8_t>& packed, const wchar_t* arg)
{
    for (; *arg; ++arg)
    {
        uint32_t c = *arg;
        if (c >= 0xd800u && c <= 0xdbffu && arg[1] >= 0xdc00u && arg[1] <= 0xdfffu)
        {
            c = 0x10000u + ((c - 0xd800u) << 10u) + (arg[1] - 0xdc00u);
            ++arg;
        }
        if (c < 0x80u)
        {
            packed.push_back(static_cast<uint8_t>(c));
            continue;
        }
        if (c < 0x800u)
        {
            packed.push_back(static_cast<uint8_t>(0xc0u | (c >> 6u)));
        }
        else
        {
            if (c < 0x10000u)
            {
                packed.push_back(static_cast<uint8_t>(0xe0u | (c >> 12u)));
            }
            else
            {
                packed.push_back(static_cast<uint8_t>(0xf0u | (c >> 18u)));
                packed.push_back(static_cast<uint8_t>(0x80u | ((c >> 12u) & 63u)));
            }
            packed.push_back(static_cast<uint8_t>(0x80u | ((c >> 6u) & 63u)));
        }
        packed.push_back(static_cast<uint8_t>(0x80u | (c & 63u)));
    }
    packed.push_back(0);
}
#endif

auto RunAgniFormatter(int argc, const char* const* argv, const std::string* standardInput)
    -> std::expected<int, FormatError>
{
    std::vector<uint8_t> packed;
#ifdef _WIN32
    int count = 0;
    auto* args = CommandLineToArgvW(GetCommandLineW(), &count);
    const auto k_FreeArgs = [](wchar_t** p)
    {
        LocalFree(static_cast<HLOCAL>(p));
    };
    const std::unique_ptr<wchar_t*, decltype(k_FreeArgs)> k_Release(args, k_FreeArgs);
    if (!args || count != argc + 1 || std::wstring_view(args[1]) != L"fmt")
    {
        return std::unexpected(FormatError("FMT0002", "cannot read native formatter arguments"));
    }
    for (int i = 1; i < count; ++i)
    {
        AppendWindowsArg(packed, args[i]);
    }
    (void)argv;
#else
    // The Agni library has no executable startup hook to turn SIGPIPE into EPIPE.
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR)
    {
        return std::unexpected(FormatError("FMT0002", "cannot configure output stream"));
    }
    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg{argv[i]};
        for (const char k_Ch : k_Arg)
        {
            packed.push_back(static_cast<uint8_t>(static_cast<unsigned char>(k_Ch)));
        }
        packed.push_back(0);
    }
#endif
    std::vector<uint8_t> inputBytes;
    const uint8_t* data = nullptr;
    size_t inputSize = 0;
    if (standardInput != nullptr)
    {
        inputSize = standardInput->size();
        if (inputSize > 0)
        {
            inputBytes.resize(inputSize);
            std::memcpy(inputBytes.data(), standardInput->data(), inputSize);
            data = inputBytes.data();
        }
        else
        {
            static constexpr uint8_t k_Empty = 0;
            data = &k_Empty;
        }
    }
    return fmt_bridge_run(packed.data(), packed.size(), data, inputSize);
}

auto Input() -> std::expected<std::string, FormatError>
{
    std::string text;
    std::array<char, 8192> buffer{};
    while (std::cin)
    {
        std::cin.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        text.append(buffer.data(), static_cast<size_t>(std::cin.gcount()));
        if (text.size() > SourceSizeLimit())
        {
            return std::unexpected(FormatError("FMT0001", "standard input exceeds " + SourceSizeLimitText()));
        }
    }
    if (std::cin.bad() || !std::cin.eof())
    {
        return std::unexpected(FormatError("FMT0002", "cannot completely read standard input"));
    }
    return text;
}
// `@LIST` operands: one path per line (relative to the current directory), so
// any number of files fits regardless of the host's command-line length. A
// UTF-8 BOM, CR line endings and blank lines are ignored; lines are not trimmed
// or nested. The list is untrusted metadata, bounded like manifests
// (MetadataSizeLimit). Each path must be UTF-8 without NUL bytes (a NUL would
// silently cut the path at the OS boundary; invalid UTF-8 has no portable path
// spelling): such a line is refused as FMT0001 naming `@LIST:LINE`.
auto ResponseFile(const std::string& name) -> std::expected<std::vector<Fs::path>, FormatError>
{
    if (name.empty())
    {
        return std::unexpected(FormatError("FMT0001", "@ must be followed by a path list file"));
    }
    const auto k_List = ReadBounded(name, MetadataSizeLimit());
    if (k_List.m_Status == BoundedRead::Status::TooLarge)
    {
        return std::unexpected(FormatError("FMT0001", "path list exceeds " + MetadataSizeLimitText() + ": " + name));
    }
    if (k_List.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected(FormatError("FMT0002", "cannot read path list: @" + name));
    }
    std::string_view text = k_List.m_Text;
    if (text.starts_with("\xEF\xBB\xBF"))
    {
        text.remove_prefix(3);
    }
    std::vector<Fs::path> paths;
    std::vector<unsigned char> lineBytes;
    for (size_t number = 1; !text.empty(); ++number)
    {
        const auto k_End = text.find('\n');
        auto line = text.substr(0, k_End);
        text.remove_prefix(k_End == std::string_view::npos ? text.size() : k_End + 1);
        if (line.ends_with('\r'))
        {
            line.remove_suffix(1);
        }
        if (line.empty())
        {
            continue;
        }
        const auto k_Where = "@" + name + ":" + std::to_string(number) + ": ";
        if (line.find('\0') != std::string_view::npos)
        {
            return std::unexpected(FormatError("FMT0001", k_Where + "path contains a NUL byte"));
        }
        lineBytes.resize(line.size());
        std::memcpy(lineBytes.data(), line.data(), line.size());
        if (!agni_utf8_validate(lineBytes.data(), lineBytes.size()).valid)
        {
            return std::unexpected(FormatError("FMT0001", k_Where + "path is not valid UTF-8"));
        }
        paths.emplace_back(std::u8string(line.begin(), line.end()));
    }
    return paths;
}
struct DetectedLanguageMode
{
    LanguageMode m_Mode = k_DefaultLanguageMode;
    bool m_Explicit = false;
};
auto DetectPackageLanguageMode(const Fs::path& path, std::map<Fs::path, DetectedLanguageMode>& cache)
    -> std::expected<DetectedLanguageMode, FormatError>
{
    std::error_code ec;
    const auto k_Abs = Fs::absolute(path, ec);
    if (ec)
    {
        return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    auto directory = k_Abs.lexically_normal();
    const bool k_IsDir = Fs::is_directory(directory, ec);
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
    {
        return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    if (!k_IsDir)
    {
        directory = directory.parent_path();
    }
    for (;;)
    {
        const auto k_Cached = cache.find(directory);
        if (k_Cached != cache.end())
        {
            return k_Cached->second;
        }
        if (const auto k_Manifest = Project::FindManifestFile(directory))
        {
            const auto k_PathText = DisplayFormatPath(*k_Manifest);
            if (!k_PathText)
            {
                return std::unexpected(k_PathText.error());
            }
            const auto k_Input = ReadBounded(*k_Manifest, MetadataSizeLimit());
            if (k_Input.m_Status != BoundedRead::Status::Ok)
            {
                const DetectedLanguageMode k_Result{k_DefaultLanguageMode, false};
                cache.emplace(directory, k_Result);
                return k_Result;
            }
            auto parsed = TryParseToml(k_Input.m_Text, *k_PathText);
            if (!parsed)
            {
                const DetectedLanguageMode k_Result{k_DefaultLanguageMode, false};
                cache.emplace(directory, k_Result);
                return k_Result;
            }
            DetectedLanguageMode result{k_DefaultLanguageMode, false};
            if (const auto* pkg = (*parsed)["package"].as_table(); pkg && pkg->contains("language"))
            {
                const auto* lang = (*pkg)["language"].as_string();
                const auto k_Mode = lang ? ParseLanguageMode(lang->get()) : std::nullopt;
                if (!k_Mode)
                {
                    return std::unexpected(
                        FormatError("FMT0001", "[package] language must be \"legacy\" or \"2026\" in " + *k_PathText));
                }
                result = {*k_Mode, true};
            }
            cache.emplace(directory, result);
            return result;
        }
        const auto k_Parent = directory.parent_path();
        if (k_Parent == directory)
        {
            break;
        }
        directory = k_Parent;
    }
    return DetectedLanguageMode{k_DefaultLanguageMode, false};
}
void Report(int code, bool check, const std::vector<FileEdit>& files, const std::string& diagnostic = {},
            const std::string& message = {}, const std::vector<Diagnostic>& syntaxDiagnostics = {},
            bool stdinMode = false)
{
    std::cout << "{\"schema_version\":\"1.0\",\"component\":" << Agni::Support::JsonString(k_ToolName)
              << ",\"tool_version\":"
                 "\"" AGNI_COMPILER_VERSION "\",\"command\":\"fmt\",\"status\":"
              << Agni::Support::JsonString(code == 0   ? "success"
                                           : code == 1 ? "needs_formatting"
                                                       : "error")
              << ",\"exit_code\":" << code << ",\"check\":" << (check ? "true" : "false")
              << ",\"phases\":[],\"packages\":[],\"files\":[";
    for (size_t i = 0; i < files.size(); ++i)
    {
        const auto& file = files[i];
        std::cout << (i ? "," : "") << "{\"path\":" << Agni::Support::JsonString(file.m_Logical.string())
                  << ",\"changed\":" << (file.Changed() ? "true" : "false")
                  << ",\"written\":" << (file.m_Written ? "true" : "false") << ",\"config\":"
                  << (file.m_Config.empty() ? "null" : Agni::Support::JsonString(file.m_Config.string())) << '}';
    }
    std::cout << ']';
    if (stdinMode && !check && code == 0 && files.size() == 1)
    {
        std::cout << ",\"formatted_source\":" << Agni::Support::JsonString(files[0].m_Formatted);
    }
    std::cout << ",\"diagnostics\":[";
    bool first = true;
    if (!diagnostic.empty())
    {
        std::cout << "{\"code\":" << Agni::Support::JsonString(diagnostic)
                  << ",\"message\":" << Agni::Support::JsonString(message) << '}';
        first = false;
    }
    for (const auto& item : syntaxDiagnostics)
    {
        std::cout << (first ? "" : ",") << "{\"code\":" << Agni::Support::JsonString(item.m_Code)
                  << ",\"message\":" << Agni::Support::JsonString(item.m_Message);
        if (item.m_Location)
        {
            const auto& location = *item.m_Location;
            std::cout << ",\"file\":" << Agni::Support::JsonString(location.m_File)
                      << ",\"start_byte\":" << location.m_Bytes.m_Start << ",\"end_byte\":" << location.m_Bytes.m_End
                      << ",\"line\":" << location.m_Start.first << ",\"column\":" << location.m_Start.second;
        }
        std::cout << '}';
        first = false;
    }
    std::cout << "]}\n";
}
} // namespace
// Called synchronously before any edit. Reuse the parser's locations on the
// exact rejected bytes. Do not reopen the file, re-read stdin or apply edits.
// NOLINTNEXTLINE(readability-identifier-naming) -- Exported C ABI callback for bootstrapped agni_fmt.
extern "C" void fmt_bridge_refused(const uint8_t* name, size_t nameLen, const uint8_t* data, size_t len,
                                   uint32_t reason) noexcept
{
    std::cerr << "FMT0003: source cannot be formatted safely; no edits applied\n";
    const std::string k_Path = name ? BytesToString(name, nameLen) : std::string("<input>");
    if (reason == 5)
    {
        std::cerr << k_Path << ":1:1: E0002: formatter interpolation nesting limit exceeded\n";
        return;
    }
    if (reason == 3)
    {
        std::cerr << k_Path << ":1:1: F0001: formatter nesting limit exceeded\n";
        return;
    }
    if (reason == 7)
    {
        std::cerr << k_Path << ":1:1: E0005: invalid formatter options\n";
        return;
    }
    if (reason == 1)
    {
        Source source{k_Path, data ? BytesToString(data, len) : std::string(), {}};
        Module unused;
        if (!TryValidateLexParse(source, nullptr, {}, unused) && source.m_Diagnostics.empty())
        {
            // A parser stop should always leave a diagnostic on the source.
            std::cerr << k_Path << ":1:1: F0001: parsing stopped; source unchanged\n";
            return;
        }
        for (const auto& diagnostic : source.m_Diagnostics)
        {
            if (diagnostic.m_Location)
            {
                const auto& loc = *diagnostic.m_Location;
                std::cerr << loc.m_File << ':' << loc.m_Start.first << ':' << loc.m_Start.second << ": "
                          << diagnostic.m_Code << ": " << diagnostic.m_Message << '\n';
            }
            else
            {
                std::cerr << k_Path << ": " << diagnostic.m_Code << ": " << diagnostic.m_Message << '\n';
            }
        }
        if (!source.m_Diagnostics.empty())
        {
            return;
        }
    }
    std::cerr << k_Path
              << ":1:1: F0001: formatter cannot safely preserve this syntax; "
                 "source unchanged\n";
}

auto RunFormatter(int argc, char** argv) -> int
{
    bool json = false;
    bool check = false;
    bool stdinMode = false;
    Fs::path stdinPath;
    Fs::path config;
    std::optional<LanguageMode> explicitLanguage;
    std::map<Fs::path, DetectedLanguageMode> languageCache;
    // Explicit lists remain operands even when they contain no paths.
    // Only an omitted operand selects the current package.
    bool hasOperand = false;
    std::vector<Fs::path> operands;
    std::vector<FileEdit> edits;
    std::vector<Diagnostic> diagnostics;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::string_view(argv[i]) == "--format" && std::string_view(argv[i + 1]) == "json")
        {
            json = true;
        }
    }
    const auto k_Fail = [&](const FormatError& error) -> int
    {
        if (json)
        {
            Report(2, check, edits, error.m_Code, error.m_Message, diagnostics);
        }
        else
        {
            std::cerr << error.m_Code << ": " << error.m_Message << '\n';
            for (const auto& diagnostic : diagnostics)
            {
                if (diagnostic.m_Location)
                {
                    const auto& location = *diagnostic.m_Location;
                    std::cerr << location.m_File << ':' << location.m_Start.first << ':' << location.m_Start.second
                              << ": " << diagnostic.m_Code << ": " << diagnostic.m_Message << '\n';
                }
            }
        }
        return 2;
    };
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
    {
        return k_Fail(FormatError("FMT0002", "cannot enable byte-preserving standard streams"));
    }
#endif
    for (int i = 1; i < argc; ++i)
    {
        const std::string k_Argument = argv[i];
        const auto k_Value = [&]() -> std::expected<std::string, FormatError>
        {
            if (i + 1 == argc)
            {
                return std::unexpected(FormatError("FMT0001", "missing value after " + k_Argument));
            }
            return std::string(argv[++i]);
        };
        if (k_Argument == "--check")
        {
            check = true;
        }
        else if (k_Argument == "--stdin" || k_Argument == "-")
        {
            stdinMode = true;
        }
        else if (k_Argument == "--stdin-filepath")
        {
            const auto k_Next = k_Value();
            if (!k_Next)
            {
                return k_Fail(k_Next.error());
            }
            stdinPath = *k_Next;
        }
        else if (k_Argument == "--config")
        {
            const auto k_Next = k_Value();
            if (!k_Next)
            {
                return k_Fail(k_Next.error());
            }
            config = *k_Next;
        }
        else if (k_Argument == "--format")
        {
            const auto k_Format = k_Value();
            if (!k_Format)
            {
                return k_Fail(k_Format.error());
            }
            if (*k_Format != "human" && *k_Format != "json")
            {
                return k_Fail(FormatError("FMT0001", "format must be human or json"));
            }
            json = *k_Format == "json";
        }
        else if (k_Argument == "--language" || k_Argument.starts_with("--language="))
        {
            std::string raw;
            if (k_Argument == "--language")
            {
                const auto k_Next = k_Value();
                if (!k_Next)
                {
                    return k_Fail(k_Next.error());
                }
                raw = *k_Next;
            }
            else
            {
                raw = k_Argument.substr(std::string_view("--language=").size());
            }
            const auto k_Parsed = ParseLanguageMode(raw);
            if (!k_Parsed)
            {
                return k_Fail(FormatError("FMT0001", "language must be legacy or 2026: " + raw));
            }
            explicitLanguage = *k_Parsed;
        }
        else if (k_Argument == "--help" || k_Argument == "-h")
        {
            constexpr std::string_view k_Cli = "agni";
            std::cout << k_Cli
                      << " fmt [FILE|DIR|@LIST]... [--check] [--config PATH] "
                         "[--format human|json] [--language legacy|2026]\n"
                      << k_Cli
                      << " fmt --stdin --stdin-filepath PATH [--check] [--config PATH] "
                         "[--language legacy|2026]\n"
                         "No operand: every .agni source of the package around the "
                         "current directory.\n"
                         "DIR: every .agni file below it (links skipped). @LIST: one "
                         "UTF-8 path per "
                         "line, relative to the current directory.\n"
                         "Files are replaced only after all inputs pass "
                         "syntax/preservation checks.\n"
                         "Exit: 0 success, 1 needs formatting in check mode, 2 error.\n"
                         "Syntax/configuration errors apply no edits; replacements are "
                         "atomic per "
                         "file.\n";
            return 0;
        }
        else if (k_Argument.starts_with('-'))
        {
            return k_Fail(FormatError("FMT0001", "unknown formatter option: " + k_Argument));
        }
        else if (k_Argument.starts_with('@'))
        {
            hasOperand = true;
            auto listed = ResponseFile(k_Argument.substr(1));
            if (!listed)
            {
                return k_Fail(listed.error());
            }
            for (auto& path : *listed)
            {
                operands.push_back(std::move(path));
            }
        }
        else
        {
            hasOperand = true;
            operands.emplace_back(k_Argument);
        }
    }
    if ((stdinMode && (hasOperand || stdinPath.empty())) || (!stdinMode && !stdinPath.empty()))
    {
        return k_Fail(FormatError("FMT0001", "provide files, directories or @FILE lists, or --stdin "
                                             "--stdin-filepath PATH without file arguments"));
    }
    std::optional<std::string> standardInput;
    if (stdinMode)
    {
        auto input = Input();
        if (!input)
        {
            return k_Fail(input.error());
        }
        standardInput = std::move(*input);
    }
    // D-C261: the C++ engine owns JSON and no-operand package discovery.
    // An explicit differential oracle never changes the default route.
    const auto k_EngineEnv = TryAgniEnv("FMT_ENGINE");
    if (!k_EngineEnv)
    {
        return k_Fail(FormatError("FMT0001", k_EngineEnv.error()));
    }
    const std::string k_Engine = k_EngineEnv->value_or("");
    if (!k_Engine.empty() && k_Engine != "agni" && k_Engine != "cxx")
    {
        return k_Fail(FormatError("FMT0001", "AGNI_FMT_ENGINE must be agni or cxx"));
    }
    bool useCxxForLanguage = explicitLanguage.has_value();
    if (!useCxxForLanguage && !explicitLanguage && !json && (stdinMode || hasOperand) && k_Engine.empty())
    {
        if (stdinMode)
        {
            auto detected = DetectPackageLanguageMode(stdinPath, languageCache);
            if (!detected)
            {
                return k_Fail(detected.error());
            }
            useCxxForLanguage = detected->m_Explicit && detected->m_Mode == LanguageMode::Legacy;
        }
        else
        {
            for (const auto& operand : operands)
            {
                auto detected = DetectPackageLanguageMode(operand, languageCache);
                if (!detected)
                {
                    return k_Fail(detected.error());
                }
                if (detected->m_Explicit && detected->m_Mode == LanguageMode::Legacy)
                {
                    useCxxForLanguage = true;
                    break;
                }
                std::error_code dirEc;
                if (Fs::is_directory(operand, dirEc) && !dirEc)
                {
                    auto sources = Project::TryDirectorySources(operand);
                    if (!sources)
                    {
                        return k_Fail(FormatError("FMT0002", sources.error()));
                    }
                    for (const auto& sourcePath : *sources)
                    {
                        auto sourceMode = DetectPackageLanguageMode(sourcePath, languageCache);
                        if (!sourceMode)
                        {
                            return k_Fail(sourceMode.error());
                        }
                        if (sourceMode->m_Explicit && sourceMode->m_Mode == LanguageMode::Legacy)
                        {
                            useCxxForLanguage = true;
                            break;
                        }
                    }
                    if (useCxxForLanguage)
                    {
                        break;
                    }
                }
                else if (dirEc && dirEc != std::errc::no_such_file_or_directory && dirEc != std::errc::not_a_directory)
                {
                    return k_Fail(FormatError("FMT0002", dirEc.message()));
                }
            }
        }
    }
    if (!json && (stdinMode || hasOperand) && k_Engine != "cxx" && !useCxxForLanguage)
    {
        const auto k_Result = RunAgniFormatter(argc, argv, standardInput ? &*standardInput : nullptr);
        if (!k_Result)
        {
            return k_Fail(k_Result.error());
        }
        return *k_Result;
    }
    // Operands: a file is formatted as given (twice is an error); a directory,
    // or no operand at all (the current package), expands to its .agni sources,
    // which may overlap others.
    std::vector<std::pair<Fs::path, bool>> paths;
    if (stdinMode)
    {
        paths.emplace_back(stdinPath, true);
    }
    else if (!hasOperand)
    {
        std::error_code ec;
        const auto k_Cwd = Fs::current_path(ec);
        if (ec)
        {
            return k_Fail(FormatError("FMT0002", ec.message()));
        }
        auto sources = Project::TryDiscoverPackageSources(k_Cwd);
        if (!sources)
        {
            if (sources.error().m_IsProjectError)
            {
                return k_Fail(FormatError("FMT0001", sources.error().m_Message +
                                                         "; outside a package, name files, directories "
                                                         "or @FILE lists"));
            }
            return k_Fail(FormatError("FMT0002", sources.error().m_Message));
        }
        LintResolver policies({}, Project::k_GeneratedSourceTree);
        for (auto& source : *sources)
        {
            // An implicit package-wide write must preserve generated receipts.
            const auto k_Policy = policies.TryResolve(source);
            if (!k_Policy)
            {
                return k_Fail(FormatError("FMT0002", k_Policy.error()));
            }
            if (!(*k_Policy)->m_Generated)
            {
                paths.emplace_back(std::move(source), false);
            }
        }
    }
    else
    {
        for (const auto& operand : operands)
        {
            std::error_code ec;
            if (Fs::is_directory(operand, ec) && !ec)
            {
                auto sources = Project::TryDirectorySources(operand);
                if (!sources)
                {
                    return k_Fail(FormatError("FMT0002", sources.error()));
                }
                for (auto& source : *sources)
                {
                    paths.emplace_back(std::move(source), false);
                }
            }
            else if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            {
                return k_Fail(FormatError("FMT0002", ec.message()));
            }
            else
            {
                paths.emplace_back(operand, true);
            }
        }
    }
    std::map<Fs::path, bool> targets; // canonical target -> named as a file operand
    for (const auto& [k_Path, k_ExplicitFile] : paths)
    {
        FileEdit edit;
        std::error_code ec;
        const auto k_Abs = Fs::absolute(k_Path, ec);
        if (ec)
        {
            return k_Fail(FormatError("FMT0002", ec.message()));
        }
        edit.m_Logical = k_Abs.lexically_normal();
        const auto k_LogicalText = DisplayFormatPath(edit.m_Logical);
        if (!k_LogicalText)
        {
            return k_Fail(k_LogicalText.error());
        }
        if (!stdinMode)
        {
            const bool k_IsFile = Fs::is_regular_file(edit.m_Logical, ec);
            if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
            {
                return k_Fail(FormatError("FMT0002", ec.message()));
            }
            if (!k_IsFile)
            {
                return k_Fail(FormatError("FMT0002", "source is not a file: " + *k_LogicalText));
            }
            edit.m_Target = Fs::canonical(edit.m_Logical, ec);
            if (ec)
            {
                return k_Fail(FormatError("FMT0002", ec.message()));
            }
            const auto [k_Seen, k_Added] = targets.emplace(edit.m_Target, k_ExplicitFile);
            if (!k_Added)
            {
                if (k_ExplicitFile && k_Seen->second)
                {
                    return k_Fail(FormatError("FMT0001", "duplicate formatter target: " + edit.m_Logical.string()));
                }
                k_Seen->second = k_Seen->second || k_ExplicitFile;
                continue;
            }
        }
        auto configuration = ReadFormatConfiguration(edit.m_Logical, config);
        if (!configuration)
        {
            return k_Fail(configuration.error());
        }
        if (explicitLanguage)
        {
            configuration->m_Options.m_LanguageMode = *explicitLanguage;
        }
        else
        {
            auto detected = DetectPackageLanguageMode(edit.m_Logical, languageCache);
            if (!detected)
            {
                return k_Fail(detected.error());
            }
            configuration->m_Options.m_LanguageMode = detected->m_Mode;
        }
        edit.m_Config = configuration->m_Path;
        if (const auto k_ConfigText = DisplayFormatPath(edit.m_Config); !k_ConfigText)
        {
            return k_Fail(k_ConfigText.error());
        }
        if (stdinMode)
        {
            edit.m_Original = *standardInput;
        }
        else
        {
            auto original = SourceText(edit);
            if (!original)
            {
                return k_Fail(original.error());
            }
            edit.m_Original = std::move(*original);
        }
        Source source{edit.m_Logical.string(), edit.m_Original, {}};
        auto formatted = FormatSource(source, configuration->m_Options);
        if (!formatted)
        {
            if (formatted.error().m_Code == "FMT0003")
            {
                diagnostics = std::move(source.m_Diagnostics);
            }
            return k_Fail(formatted.error());
        }
        edit.m_Formatted = std::move(*formatted);
        edits.push_back(std::move(edit));
    }
    const bool k_Changed = std::any_of(edits.begin(), edits.end(),
                                       [](const auto& edit)
                                       {
                                           return edit.Changed();
                                       });
    const int k_Code = check && k_Changed ? 1 : 0;
    if (!check && !stdinMode)
    {
        for (const auto& edit : edits)
        {
            if (!Unchanged(edit))
            {
                return k_Fail(
                    FormatError("FMT0002", "source changed during formatting; retry: " + edit.m_Logical.string()));
            }
        }
        for (auto& edit : edits)
        {
            if (edit.Changed())
            {
                if (const auto k_Replaced = Replace(edit); !k_Replaced)
                {
                    return k_Fail(k_Replaced.error());
                }
            }
        }
    }
    if (json)
    {
        Report(k_Code, check, edits, {}, {}, {}, stdinMode);
    }
    else if (stdinMode && !check)
    {
        std::cout << edits[0].m_Formatted;
    }
    else if (check && k_Changed)
    {
        for (const auto& edit : edits)
        {
            if (edit.Changed())
            {
                std::cerr << "needs formatting: " << edit.m_Logical.string() << '\n';
            }
        }
    }
    return k_Code;
}
} // namespace Agni
