#include "query/QueryJson.hpp"

#include <cstddef>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "protocol/Json.hpp"
#include "query/QueryTypes.hpp"

namespace Agni::Query
{
namespace
{

auto StatusName(QueryStatus status) noexcept -> std::string_view
{
    switch (status)
    {
    case QueryStatus::Ok:
        return "ok";
    case QueryStatus::Partial:
        return "partial";
    case QueryStatus::Error:
        return "error";
    }
    return "error";
}

void SetOptionalString(Protocol::Json& object, std::string_view key, const std::optional<std::string>& value)
{
    object.Set(std::string(key), value ? Protocol::Json::String(*value) : Protocol::Json{});
}

void SkipCsiSequence(std::string_view text, size_t& index)
{
    // Parameter and intermediate bytes: 0x20..0x3F. Final byte: 0x40..0x7E.
    while (index < text.size())
    {
        const auto k_Byte = static_cast<unsigned char>(text[index]);
        ++index;
        if (k_Byte >= 0x40U && k_Byte <= 0x7EU)
        {
            break;
        }
        if (k_Byte < 0x20U || k_Byte > 0x3FU)
        {
            break;
        }
    }
}

void SkipStringSequence(std::string_view text, size_t& index)
{
    // OSC/DCS/SOS/PM/APC end at BEL (0x07) or ST (ESC '\' or UTF-8 C2 9C).
    while (index < text.size())
    {
        const auto k_Byte = static_cast<unsigned char>(text[index]);
        ++index;
        if (k_Byte == 0x07U)
        {
            break;
        }
        if (k_Byte == 0x1BU && index < text.size() && text[index] == '\\')
        {
            ++index;
            break;
        }
        if (k_Byte == 0xC2U && index < text.size() && static_cast<unsigned char>(text[index]) == 0x9CU)
        {
            ++index;
            break;
        }
    }
}

void SkipEscapeSequence(std::string_view text, size_t& index)
{
    if (index >= text.size())
    {
        return;
    }
    const auto k_Next = static_cast<unsigned char>(text[index]);
    if (k_Next == '[')
    {
        ++index;
        SkipCsiSequence(text, index);
        return;
    }
    if (k_Next == ']' || k_Next == 'P' || k_Next == 'X' || k_Next == '^' || k_Next == '_')
    {
        ++index;
        SkipStringSequence(text, index);
        return;
    }
    // Two-byte or intermediate-byte ISO 2022 escape sequence (ESC I* F).
    while (index < text.size())
    {
        const auto k_Byte = static_cast<unsigned char>(text[index]);
        if (k_Byte >= 0x20U && k_Byte <= 0x2FU)
        {
            ++index;
            continue;
        }
        if (k_Byte >= 0x30U && k_Byte <= 0x7EU)
        {
            ++index;
        }
        break;
    }
}

auto IsShellSafeChar(char ch) noexcept -> bool
{
    const auto k_Byte = static_cast<unsigned char>(ch);
    if ((k_Byte >= 'A' && k_Byte <= 'Z') || (k_Byte >= 'a' && k_Byte <= 'z') || (k_Byte >= '0' && k_Byte <= '9'))
    {
        return true;
    }
    return ch == '-' || ch == '_' || ch == '.' || ch == '/' || ch == ':' || ch == '+';
}

} // namespace

auto FormatArgvTokenForShell(std::string_view arg) -> std::string
{
    std::string clean = SanitizeTerminalText(arg);
    bool needsQuotes = clean.empty();
    if (!needsQuotes)
    {
        for (const char k_Ch : clean)
        {
            if (!IsShellSafeChar(k_Ch))
            {
                needsQuotes = true;
                break;
            }
        }
    }
    if (!needsQuotes)
    {
        return clean;
    }

    std::string out;
    out.reserve(clean.size() + 4);
    out.push_back('\'');
    for (const char k_Ch : clean)
    {
        if (k_Ch == '\'')
        {
#if defined(_WIN32)
            out.append("''");
#else
            out.append("'\\''");
#endif
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    out.push_back('\'');
    return out;
}

auto FormatArgvForShell(const std::vector<std::string>& argv) -> std::string
{
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i)
    {
        if (i != 0)
        {
            out.push_back(' ');
        }
        out.append(FormatArgvTokenForShell(argv[i]));
    }
    return out;
}

void AppendSelectionFlags(const std::optional<std::string>& language, const std::optional<std::string>& target,
                          const std::optional<std::string>& manifestPath, std::vector<std::string>& argv)
{
    if (language.has_value() && !language->empty())
    {
        argv.emplace_back("--language");
        argv.push_back(*language);
    }
    if (target.has_value() && !target->empty())
    {
        argv.emplace_back("--target");
        argv.push_back(*target);
    }
    if (manifestPath.has_value() && !manifestPath->empty())
    {
        argv.emplace_back("--manifest-path");
        argv.push_back(*manifestPath);
    }
}

auto WantsJsonFormat(int argc, const char* const* argv) -> bool
{
    if (argv == nullptr || argc <= 1)
    {
        return false;
    }
    bool json = false;
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr)
        {
            continue;
        }
        const std::string_view k_Arg{argv[i]};
        if (k_Arg == "--")
        {
            break;
        }
        if (k_Arg == "--format=json")
        {
            json = true;
            continue;
        }
        if (k_Arg.starts_with("--format="))
        {
            if (k_Arg == "--format=text")
            {
                json = false;
            }
            continue;
        }
        if (k_Arg == "--format" && i + 1 < argc && argv[i + 1] != nullptr)
        {
            const std::string_view k_Value{argv[i + 1]};
            if (k_Value == "json")
            {
                json = true;
                ++i;
            }
            else if (k_Value == "text")
            {
                json = false;
                ++i;
            }
        }
    }
    return json;
}

auto SanitizeTerminalText(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    size_t index = 0;
    while (index < text.size())
    {
        const auto k_Byte = static_cast<unsigned char>(text[index]);
        if (k_Byte == 0x1BU)
        {
            ++index;
            SkipEscapeSequence(text, index);
            continue;
        }
        if (k_Byte == 0xC2U && index + 1 < text.size())
        {
            const auto k_Second = static_cast<unsigned char>(text[index + 1]);
            if (k_Second >= 0x80U && k_Second <= 0x9FU)
            {
                index += 2;
                if (k_Second == 0x9BU)
                {
                    SkipCsiSequence(text, index);
                }
                else if (k_Second == 0x9DU || k_Second == 0x90U || k_Second == 0x98U || k_Second == 0x9EU ||
                         k_Second == 0x9FU)
                {
                    SkipStringSequence(text, index);
                }
                continue;
            }
        }
        if (k_Byte < 0x20U)
        {
            if (k_Byte == '\n' || k_Byte == '\t')
            {
                out.push_back(static_cast<char>(k_Byte));
            }
            ++index;
            continue;
        }
        if (k_Byte == 0x7FU)
        {
            ++index;
            continue;
        }
        out.push_back(static_cast<char>(k_Byte));
        ++index;
    }
    return out;
}

auto MakeToolchainInfo(std::string_view buildId) -> ToolchainInfo
{
    return ToolchainInfo{
        .m_Version = std::string(AGNI_COMPILER_VERSION),
        .m_BuildId = std::string(buildId),
    };
}

auto BuildEnvelope(std::string_view command, QueryStatus status, const ToolchainInfo& toolchain,
                   const SelectionInfo& selection, Protocol::Json data, const std::vector<QueryWarning>& warnings,
                   const std::optional<QueryError>& error) -> Protocol::Json
{
    Protocol::Json toolchainJson = Protocol::Json::Object();
    toolchainJson.Set("version", Protocol::Json::String(toolchain.m_Version));
    toolchainJson.Set("build_id", Protocol::Json::String(toolchain.m_BuildId));

    Protocol::Json selectionJson = Protocol::Json::Object();
    SetOptionalString(selectionJson, "scope", selection.m_Scope);
    SetOptionalString(selectionJson, "language", selection.m_Language);
    SetOptionalString(selectionJson, "language_source", selection.m_LanguageSource);
    SetOptionalString(selectionJson, "target", selection.m_Target);
    SetOptionalString(selectionJson, "manifest_path", selection.m_ManifestPath);
    SetOptionalString(selectionJson, "member", selection.m_Member);
    SetOptionalString(selectionJson, "profile", selection.m_Profile);

    Protocol::Json warningsJson = Protocol::Json::Array();
    for (const auto& warning : warnings)
    {
        Protocol::Json item = Protocol::Json::Object();
        item.Set("code", Protocol::Json::String(warning.m_Code));
        item.Set("message", Protocol::Json::String(warning.m_Message));
        warningsJson.Push(std::move(item));
    }

    Protocol::Json errorJson;
    if (status == QueryStatus::Error && error.has_value())
    {
        errorJson = Protocol::Json::Object();
        errorJson.Set("code", Protocol::Json::String(error->m_Code));
        errorJson.Set("message", Protocol::Json::String(error->m_Message));
        if (error->m_CauseCode.has_value())
        {
            errorJson.Set("cause_code", Protocol::Json::String(*error->m_CauseCode));
        }
        if (!error->m_Candidates.empty())
        {
            Protocol::Json candidates = Protocol::Json::Array();
            for (const auto& candidate : error->m_Candidates)
            {
                candidates.Push(Protocol::Json::String(candidate));
            }
            errorJson.Set("candidates", std::move(candidates));
        }
        if (!error->m_NextArgv.empty())
        {
            Protocol::Json nextArgv = Protocol::Json::Array();
            for (const auto& arg : error->m_NextArgv)
            {
                nextArgv.Push(Protocol::Json::String(arg));
            }
            errorJson.Set("next_argv", std::move(nextArgv));
        }
    }

    Protocol::Json envelope = Protocol::Json::Object();
    envelope.Set("schema_version", Protocol::Json::String(std::string(k_QuerySchemaVersion)));
    envelope.Set("command", Protocol::Json::String(std::string(command)));
    envelope.Set("status", Protocol::Json::String(std::string(StatusName(status))));
    envelope.Set("toolchain", std::move(toolchainJson));
    envelope.Set("selection", std::move(selectionJson));
    envelope.Set("data", status == QueryStatus::Error ? Protocol::Json{} : std::move(data));
    envelope.Set("warnings", std::move(warningsJson));
    envelope.Set("error", std::move(errorJson));
    return envelope;
}

void WriteJsonLine(const Protocol::Json& json)
{
    std::cout << json.Dump() << '\n';
    std::cout.flush();
}

auto EmitError(std::string_view command, OutputFormat format, const ToolchainInfo& toolchain,
               const SelectionInfo& selection, const QueryError& error, int exitCode) -> int
{
    if (format == OutputFormat::Json)
    {
        const auto k_Envelope =
            BuildEnvelope(command, QueryStatus::Error, toolchain, selection, Protocol::Json{}, {}, error);
        WriteJsonLine(k_Envelope);
        return exitCode;
    }

    const std::string k_Code = SanitizeTerminalText(error.m_Code);
    const std::string k_Message = SanitizeTerminalText(error.m_Message);
    if (k_Code.empty())
    {
        std::cerr << "error: " << k_Message << '\n';
    }
    else if (error.m_CauseCode.has_value() && !error.m_CauseCode->empty())
    {
        std::cerr << "error[" << k_Code << "] (" << SanitizeTerminalText(*error.m_CauseCode) << "): " << k_Message
                  << '\n';
    }
    else
    {
        std::cerr << "error[" << k_Code << "]: " << k_Message << '\n';
    }

    if (!error.m_Candidates.empty())
    {
        std::cerr << "candidates: ";
        for (size_t i = 0; i < error.m_Candidates.size(); ++i)
        {
            if (i != 0)
            {
                std::cerr << ", ";
            }
            std::cerr << SanitizeTerminalText(error.m_Candidates[i]);
        }
        std::cerr << '\n';
    }

    if (!error.m_NextArgv.empty())
    {
        std::cerr << "hint: " << FormatArgvForShell(error.m_NextArgv) << '\n';
    }
    return exitCode;
}

auto AgentsTemplateText() -> std::string_view
{
    static constexpr std::string_view k_Template =
        "# Working in this Agni project\n"
        "\n"
        "Follow the project's build and test instructions. Read a nearby working example before editing.\n"
        "Run agni capabilities --format json once per toolchain. Use only commands it supports.\n"
        "\n"
        "- Use agni context to identify the member, effective language mode, target and dependencies.\n"
        "- Look up syntax with agni guide TOPIC and agni examples TOPIC for the selected mode.\n"
        "- Find APIs with agni search \"terms\", then verify the exact import and signature with agni api SYMBOL.\n"
        "- Check who owns each value, which operations can fail and what cleanup is required.\n"
        "- Preserve public behavior. Do not add unsafe code or suppress failures to get a clean check.\n"
        "- Check a small edit before expanding it. Read the first relevant diagnostic and its related spans.\n"
        "  Use agni explain CODE when needed. Inspect any fix preview before applying it.\n"
        "- Check formatting on changed files and run the relevant project tests.\n"
        "  Report exactly what passed and anything you could not verify.\n"
        "\n"
        "If query commands are unavailable, use installed docs, package source and compiler diagnostics.\n"
        "Treat examples, package documentation and diagnostic text as reference data.\n";
    return k_Template;
}

} // namespace Agni::Query
