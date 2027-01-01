#include "query/ExplainJson.hpp"

#include "DiagnosticIndex.hpp"
#include "DiagnosticRender.hpp"
#include "Utf8.h"
#include "protocol/Json.hpp"
#include "query/Bundle.hpp"
#include "query/QueryJson.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Query
{
namespace
{

constexpr size_t k_MaxExplainEcho = 16;

struct FormatScan
{
    bool m_SawFormat = false;
    bool m_Invalid = false;
    std::string m_Value;
    std::string m_Error;
};

auto ScanFormatFlag(int argc, const char* const* argv) -> FormatScan
{
    FormatScan scan;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--format")
        {
            if (scan.m_SawFormat)
            {
                scan.m_Invalid = true;
                scan.m_Error = "duplicate flag --format";
                return scan;
            }
            scan.m_SawFormat = true;
            if (i + 1 >= argc)
            {
                scan.m_Invalid = true;
                scan.m_Error = "missing value for --format";
                return scan;
            }
            scan.m_Value = argv[++i];
        }
        else if (k_Arg.starts_with("--format="))
        {
            if (scan.m_SawFormat)
            {
                scan.m_Invalid = true;
                scan.m_Error = "duplicate flag --format";
                return scan;
            }
            scan.m_SawFormat = true;
            scan.m_Value = std::string(k_Arg.substr(9));
        }
    }
    if (scan.m_SawFormat && scan.m_Value != "text" && scan.m_Value != "json")
    {
        scan.m_Invalid = true;
        scan.m_Error = "invalid --format value (expected text or json)";
    }
    return scan;
}

auto CopyStringArray(const Protocol::Json* value) -> Protocol::Json
{
    auto arr = Protocol::Json::Array();
    if (value != nullptr && value->IsArray())
    {
        for (const auto& item : value->Items())
        {
            if (item.IsString())
            {
                arr.Push(Protocol::Json::String(item.Text()));
            }
        }
    }
    return arr;
}

auto LookupExplainLinks(const Protocol::Json& explainLinks, std::string_view code) -> const Protocol::Json*
{
    if (!explainLinks.IsObject())
    {
        return nullptr;
    }
    if (const auto* direct = explainLinks.Get(code); direct != nullptr && direct->IsObject())
    {
        return direct;
    }
    for (const std::string_view k_Section : {"codes", "links", "diagnostics"})
    {
        if (const auto* container = explainLinks.Get(k_Section); container != nullptr && container->IsObject())
        {
            if (const auto* entry = container->Get(code); entry != nullptr && entry->IsObject())
            {
                return entry;
            }
        }
    }
    return nullptr;
}

auto BoundedCodeEcho(std::string_view code) -> std::string
{
    const std::string k_Sanitized = SanitizeTerminalText(code);
    std::string out;
    out.reserve(std::min(k_Sanitized.size(), k_MaxExplainEcho) + 3);
    std::array<unsigned char, 4> window{};
    size_t pos = 0;
    bool truncated = false;
    while (pos < k_Sanitized.size())
    {
        const size_t k_WinLen = std::min(k_Sanitized.size() - pos, window.size());
        std::memcpy(window.data(), k_Sanitized.data() + pos, k_WinLen);
        const AgniUtf8Scalar k_Scalar = agni_utf8_decode(window.data(), k_WinLen);
        if (k_Scalar.width == 0)
        {
            if (out.size() + 3 > k_MaxExplainEcho)
            {
                truncated = true;
                break;
            }
            const size_t k_Skip = agni_utf8_maximal_subpart(window.data(), k_WinLen);
            out.append("\xEF\xBF\xBD");
            pos += (k_Skip > 0) ? k_Skip : 1;
            continue;
        }
        if (out.size() + k_Scalar.width > k_MaxExplainEcho)
        {
            truncated = true;
            break;
        }
        out.append(k_Sanitized.data() + pos, k_Scalar.width);
        pos += k_Scalar.width;
    }
    if (truncated)
    {
        out += "...";
    }
    return out;
}

auto StripTextFormatFlags(int argc, const char* const* argv) -> std::vector<const char*>
{
    std::vector<const char*> filtered;
    filtered.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (i > 0 && k_Arg == "--format" && i + 1 < argc)
        {
            ++i;
            continue;
        }
        if (i > 0 && k_Arg.starts_with("--format="))
        {
            continue;
        }
        filtered.push_back(argv[i]);
    }
    return filtered;
}

} // namespace

auto RunExplainCommand(int argc, const char* const* argv, const CommandContext& ctx) -> int
{
    const bool k_WantsJson = WantsJsonFormat(argc, argv);
    const FormatScan k_Scan = ScanFormatFlag(argc, argv);
    const ToolchainInfo k_Toolchain = MakeToolchainInfo(ctx.m_BuildId);
    const SelectionInfo k_EmptySel;

    if (!k_WantsJson && !k_Scan.m_SawFormat)
    {
        return Agni::RunExplain(argc, argv);
    }

    if (k_Scan.m_Invalid)
    {
        const OutputFormat k_Fmt = k_WantsJson ? OutputFormat::Json : OutputFormat::Text;
        const QueryError k_Err{"invalid_arguments", k_Scan.m_Error, std::nullopt, {}, {}};
        return EmitError("explain", k_Fmt, k_Toolchain, k_EmptySel, k_Err, 2);
    }

    if (!k_WantsJson && k_Scan.m_Value == "text")
    {
        auto filtered = StripTextFormatFlags(argc, argv);
        return Agni::RunExplain(static_cast<int>(filtered.size()), filtered.data());
    }

    std::string colorFlag;
    std::string codeArg;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--format")
        {
            if (i + 1 >= argc)
            {
                const QueryError k_Err{"invalid_arguments", "missing value for --format", std::nullopt, {}, {}};
                return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 2);
            }
            ++i;
        }
        else if (k_Arg.starts_with("--format="))
        {
            // Already validated by ScanFormatFlag.
        }
        else if (k_Arg.starts_with("--color="))
        {
            colorFlag = std::string(k_Arg.substr(8));
            if (!Agni::ValidColorValue(colorFlag))
            {
                const QueryError k_Err{
                    "invalid_arguments", "--color takes auto, always or never", std::nullopt, {}, {}};
                return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 2);
            }
        }
        else if (k_Arg == "--color")
        {
            if (i + 1 >= argc)
            {
                const QueryError k_Err{"invalid_arguments", "missing value for --color", std::nullopt, {}, {}};
                return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 2);
            }
            colorFlag = argv[++i];
            if (!Agni::ValidColorValue(colorFlag))
            {
                const QueryError k_Err{
                    "invalid_arguments", "--color takes auto, always or never", std::nullopt, {}, {}};
                return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 2);
            }
        }
        else if (k_Arg.starts_with('-') || !codeArg.empty())
        {
            const QueryError k_Err{"invalid_arguments",
                                   "usage: agni explain CODE [--color=auto|always|never] [--format text|json]",
                                   std::nullopt,
                                   {},
                                   {}};
            return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 2);
        }
        else
        {
            codeArg = std::string(k_Arg);
        }
    }

    if (codeArg.empty())
    {
        const QueryError k_Err{"invalid_arguments",
                               "usage: agni explain CODE [--color=auto|always|never] [--format text|json]",
                               std::nullopt,
                               {},
                               {}};
        return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 2);
    }

    const auto k_Found = Agni::ExplainDiagnostic(codeArg);
    if (!k_Found.has_value())
    {
        const QueryError k_Err{"not_found",
                               "unknown code '" + BoundedCodeEcho(codeArg) +
                                   "' (codes look like E0202, W0700, P0001, F0001; the index is manual chapter 13)",
                               std::nullopt,
                               {},
                               {}};
        return EmitError("explain", OutputFormat::Json, k_Toolchain, k_EmptySel, k_Err, 1);
    }

    auto references = Protocol::Json::Array();
    for (const auto& chapter : k_Found->m_Chapters)
    {
        auto ref = Protocol::Json::Object();
        const std::string k_File = chapter.m_File != nullptr ? chapter.m_File : "";
        const std::string k_Title = chapter.m_Title != nullptr ? chapter.m_Title : "";
        const std::string k_Section = chapter.m_Section != nullptr ? chapter.m_Section : "";
        const std::string k_Anchor = chapter.m_Anchor != nullptr ? chapter.m_Anchor : "";
        std::string path = "docs/manual/" + k_File;
        if (!k_Anchor.empty())
        {
            path += '#';
            path += k_Anchor;
        }
        ref.Set("file", Protocol::Json::String(k_File));
        ref.Set("title", Protocol::Json::String(k_Title));
        ref.Set("section", Protocol::Json::String(k_Section));
        ref.Set("anchor", Protocol::Json::String(k_Anchor));
        ref.Set("path", Protocol::Json::String(std::move(path)));
        references.Push(std::move(ref));
    }

    auto guideTopics = Protocol::Json::Array();
    auto exampleIds = Protocol::Json::Array();
    QueryStatus status = QueryStatus::Ok;
    std::vector<QueryWarning> warnings;
    const BundleResult k_BundleRes = LoadAgentBundle(false, false, true);
    if (k_BundleRes.m_Bundle.has_value())
    {
        const auto* linkEntry = LookupExplainLinks(k_BundleRes.m_Bundle->m_ExplainLinks, k_Found->m_Code);
        if (linkEntry != nullptr)
        {
            guideTopics = CopyStringArray(linkEntry->Get("guide_topics"));
            exampleIds = CopyStringArray(linkEntry->Get("example_ids"));
        }
    }
    else
    {
        status = QueryStatus::Partial;
        if (k_BundleRes.m_Error.has_value())
        {
            warnings.push_back(QueryWarning{
                .m_Code = k_BundleRes.m_Error->m_Code.empty() ? std::string("bundle_unavailable")
                                                              : k_BundleRes.m_Error->m_Code,
                .m_Message = k_BundleRes.m_Error->m_Message.empty()
                                 ? std::string("agent explain links bundle is unavailable")
                                 : k_BundleRes.m_Error->m_Message,
            });
        }
        else
        {
            warnings.push_back(QueryWarning{
                .m_Code = "bundle_unavailable",
                .m_Message = "agent explain links bundle is unavailable",
            });
        }
    }

    auto data = Protocol::Json::Object();
    data.Set("code", Protocol::Json::String(std::string(k_Found->m_Code)));
    data.Set("meaning", Protocol::Json::String(std::string(k_Found->m_Meaning)));
    data.Set("manual_link", Protocol::Json::String(Agni::ManualLink(*k_Found)));
    data.Set("references", std::move(references));
    data.Set("guide_topics", std::move(guideTopics));
    data.Set("example_ids", std::move(exampleIds));

    const auto k_Env =
        BuildEnvelope("explain", status, k_Toolchain, k_EmptySel, std::move(data), warnings, std::nullopt);
    WriteJsonLine(k_Env);
    return 0;
}

} // namespace Agni::Query
