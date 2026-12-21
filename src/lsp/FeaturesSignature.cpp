// textDocument/signatureHelp (history.md#editor-tooling-r3 R3b.7, D234): a
// lexical scan finds the call that holds the cursor and the argument it is in;
// the callee is resolved by the checker, from the document's own analysis, else
// from one probe analysis of the text with the call's arguments cut away (the
// call is closed there, so mid-edit text still resolves).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "doc/Editor.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Docs.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
auto IdentifierChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
auto Space(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
// Words that precede a parenthesis without calling anything.
constexpr std::array<std::string_view, 18> k_NotCallees = {"if",      "while", "match", "return",   "else", "let",
                                                           "var",     "as",    "try",   "move",     "new",  "defer",
                                                           "discard", "drop",  "break", "continue", "true", "false"};
// The identifier a `(` at `open` applies to, unless it is a keyword's or a
// declaration's parameter list (`fn name(`).
auto CalleeBefore(const std::string& text, size_t open) -> std::optional<Span>
{
    size_t end = open;
    while (end > 0 && Space(text[end - 1]))
    {
        --end;
    }
    size_t start = end;
    while (start > 0 && IdentifierChar(text[start - 1]))
    {
        --start;
    }
    if (start == end || (text[start] >= '0' && text[start] <= '9'))
    {
        return {};
    }
    const std::string_view k_Word(text.data() + start, end - start);
    if (std::find(k_NotCallees.begin(), k_NotCallees.end(), k_Word) != k_NotCallees.end())
    {
        return {};
    }
    size_t before = start;
    while (before > 0 && Space(text[before - 1]))
    {
        --before;
    }
    if (before >= 2 && text.compare(before - 2, 2, "fn") == 0 && (before == 2 || !IdentifierChar(text[before - 3])))
    {
        return {};
    }
    return Span{start, end};
}
// The text with the call at `frame` closed and its arguments dropped. An
// unterminated call also closes the brackets above it and ends the statement;
// the rest of the cursor's line goes with the arguments. Empty when an
// unterminated call has no enclosing body.
auto ClosedCall(const std::string& text, const TextScan& scan, int32_t frame, size_t offset) -> std::string
{
    const auto& call = scan.m_Frames[static_cast<size_t>(frame)];
    const auto k_Head = text.substr(0, call.m_Start + 1);
    if (call.m_End != TextScan::k_Unclosed)
    {
        return k_Head + text.substr(call.m_End);
    }
    std::string closers;
    bool inBody = false;
    for (auto at = frame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
    {
        const auto k_Open = scan.m_Frames[static_cast<size_t>(at)].m_Open;
        if (k_Open == '{')
        {
            inBody = true;
            break;
        }
        closers += k_Open == '(' ? ')' : ']';
    }
    if (!inBody)
    {
        return {};
    }
    // An open block above the call (`unsafe { poke(p, |` mid-edit: the file's
    // last `}` closes the block, so the fn body stays open) gets its `}` at the
    // text end (c-debt-batch2).
    std::string tail;
    for (auto at = frame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
    {
        const auto& above = scan.m_Frames[static_cast<size_t>(at)];
        if (above.m_Open == '{' && above.m_End == TextScan::k_Unclosed)
        {
            tail += "\n}";
        }
    }
    const auto k_Line = text.find('\n', offset);
    return k_Head + closers + ";" + (k_Line == std::string::npos ? std::string{} : text.substr(k_Line)) + tail;
}
// UTF-16 code units of the UTF-8 text between two byte offsets, advanced
// incrementally (label ranges come in order).
struct Utf16Cursor
{
    const std::string& m_Text;
    size_t m_Byte = 0, m_Units = 0;
    auto Advance(size_t to) -> size_t
    {
        for (; m_Byte < to && m_Byte < m_Text.size(); ++m_Byte)
        {
            const auto k_C = static_cast<unsigned char>(m_Text[m_Byte]);
            if ((k_C & 0xc0u) != 0x80u)
            {
                m_Units += k_C >= 0xf0 ? 2 : 1;
            }
        }
        return m_Units;
    }
};
} // namespace

auto FunctionAt(const Program& program, const SymbolReference& reference) -> std::optional<CalleeTarget>
{
    if (reference.m_Kind != SymbolReference::Kind::Function && reference.m_Kind != SymbolReference::Kind::Method)
    {
        return {};
    }
    for (const auto& unit : program.m_Units)
    {
        if (unit->m_Source->m_Path != reference.m_Target)
        {
            continue;
        }
        for (const auto& item : unit->m_Module.m_Functions)
        {
            if (item.m_Span.m_Start <= reference.m_Declaration.m_Start &&
                reference.m_Declaration.m_End <= item.m_Span.m_End && item.m_DestructorTarget.empty() &&
                !item.m_Placeholder)
            {
                return CalleeTarget{unit.get(), &item, reference.m_Declaration};
            }
        }
    }
    return {};
}

auto Server::SignatureHelp(Document& document, const Json& params) -> Json
{
    const auto& text = document.m_Text;
    const LineIndex k_Lines(text);
    const auto k_At = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_At)
    {
        return {};
    }
    const size_t k_Offset = *k_At;
    const auto k_Scan = ScanText(text, {k_Offset});
    if (k_Scan.TokenAt(k_Offset))
    {
        return {}; // inside a comment or a text literal
    }
    // The innermost call: the nearest open `(` that follows an identifier.
    int32_t call = -1;
    Span callee;
    for (auto frame = k_Scan.m_Innermost[0]; frame >= 0; frame = k_Scan.m_Frames[static_cast<size_t>(frame)].m_Parent)
    {
        const auto& candidate = k_Scan.m_Frames[static_cast<size_t>(frame)];
        if (candidate.m_Open != '(')
        {
            continue;
        }
        if (const auto k_Name = CalleeBefore(text, candidate.m_Start))
        {
            call = frame;
            callee = *k_Name;
            break;
        }
    }
    if (call < 0)
    {
        return {};
    }
    size_t active = 0;
    for (const auto& cut : k_Scan.Cuts(call))
    {
        active += cut.m_Comma && cut.m_End < k_Offset ? 1 : 0;
    }
    // Callee: this document's analysis first (a complete call resolves there),
    // then one probe analysis of the closed call.
    const auto k_Locate = [&](Analysis& analysis) -> std::optional<CalleeTarget>
    {
        if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
        {
            return {};
        }
        const auto k_Found = ResolveAt(analysis, callee.m_Start);
        return k_Found ? FunctionAt(*analysis.m_Program, *k_Found) : std::nullopt;
    };
    std::shared_ptr<Analysis> probed; // keeps `resolved` alive
    std::optional<CalleeTarget> resolved;
    if (auto* analysis = Current(document))
    {
        resolved = k_Locate(*analysis);
    }
    if (m_Interrupted)
    {
        return {};
    }
    if (!resolved)
    {
        auto closed = ClosedCall(text, k_Scan, call, k_Offset);
        if (!closed.empty())
        {
            probed = Probe(document, std::move(closed),
                           callee.m_Start); // on the worker (D212)
            if (probed)
            {
                resolved = k_Locate(*probed);
            }
            m_Stats.m_ProbeHits += resolved ? 1 : 0;
        }
    }
    if (!resolved)
    {
        return {};
    }
    const auto& function = *resolved->m_Function;
    // Label and the byte range of each parameter in it (display_function's
    // layout).
    auto label = DisplayFunction(function);
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t cursor = label.find('(');
    if (cursor != std::string::npos)
    {
        ++cursor;
        for (size_t i = 0; i < function.m_Parameters.size(); ++i)
        {
            const auto& parameter = function.m_Parameters[i];
            const auto k_Shown = std::string(parameter.m_Params ? "params " : "") +
                                 std::string(parameter.m_MutableBinding ? "var " : "") + parameter.m_Name + ": " +
                                 DisplayType(parameter.m_Type);
            cursor += i ? 2 : 0;
            if (label.compare(cursor, k_Shown.size(), k_Shown) != 0)
            {
                ranges.clear(); // the layout drifted; no parameter highlighting
                break;
            }
            ranges.emplace_back(cursor, cursor + k_Shown.size());
            cursor += k_Shown.size();
        }
    }
    if (label.size() > k_MaxSignatureLabelBytes)
    {
        size_t cut = k_MaxSignatureLabelBytes;
        while (cut > 0 && (static_cast<unsigned char>(label[cut]) & 0xc0u) == 0x80u)
        {
            --cut;
        }
        label.resize(cut);
        label += "...";
        std::erase_if(ranges,
                      [&](const auto& range)
                      {
                          return range.second > cut;
                      });
    }
    // A method's receiver is not an argument of the call.
    size_t firstArgument = 0;
    if (function.m_Receiver && !ranges.empty())
    {
        ranges.erase(ranges.begin());
        firstArgument = 1;
    }
    // R5.8b (D615): a `params` parameter takes every argument from its position
    // on.
    if (!ranges.empty() && ranges.size() + firstArgument == function.m_Parameters.size() &&
        function.m_Parameters.back().m_Params)
    {
        active = std::min(active, ranges.size() - 1);
    }
    Docs docs;
    const auto& textOfOwner = resolved->m_Owner->m_Source->m_Text;
    const auto& comment = docs.Comment(textOfOwner, resolved->m_Declaration);
    auto parameters = Json::Array();
    Utf16Cursor units{label};
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        const auto [k_From, k_To] = ranges[i];
        const auto k_Start = units.Advance(k_From);
        const auto k_End = units.Advance(k_To);
        auto parameter = Json::Object().Set("label", Json::Array()
                                                         .Push(Json::Number(static_cast<int64_t>(k_Start)))
                                                         .Push(Json::Number(static_cast<int64_t>(k_End))));
        // The parameter's `@param` text (D310): the client shows it for the active
        // parameter.
        const auto& name = function.m_Parameters[i + firstArgument].m_Name;
        const auto k_Tag = std::find_if(comment.m_Tags.begin(), comment.m_Tags.end(),
                                        [&](const auto& t)
                                        {
                                            return t.m_Name == "param" && t.m_Argument == name;
                                        });
        if (k_Tag != comment.m_Tags.end())
        {
            auto value = "`" + name + "`";
            if (const auto k_Line = Doc::TagLine(k_Tag->m_Text); !k_Line.empty())
            {
                value += " " + k_Line;
            }
            if (value.size() > k_MaxCompletionDocBytes)
            {
                size_t cut = k_MaxCompletionDocBytes;
                while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xc0u) == 0x80u)
                {
                    --cut;
                }
                value.resize(cut);
                value += "...";
            }
            parameter.Set(
                "documentation",
                Json::Object().Set("kind", Json::String("markdown")).Set("value", Json::String(std::move(value))));
        }
        parameters.Push(std::move(parameter));
    }
    auto signature = Json::Object().Set("label", Json::String(label)).Set("parameters", std::move(parameters));
    const auto& documentation = docs(textOfOwner, resolved->m_Declaration);
    if (!documentation.empty())
    {
        signature.Set("documentation",
                      Json::Object().Set("kind", Json::String("markdown")).Set("value", Json::String(documentation)));
    }
    return Json::Object()
        .Set("signatures", Json::Array().Push(std::move(signature)))
        .Set("activeSignature", Json::Number(0))
        .Set("activeParameter", Json::Number(static_cast<int64_t>(active)));
}
} // namespace Agni::Lsp
