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
#include "lsp/NavigationConformance.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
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
constexpr std::array<std::string_view, 21> k_NotCallees = {
    "if",  "while", "match",   "return", "else",  "let",      "var",  "as",    "try",   "move", "fn",
    "new", "defer", "discard", "drop",   "break", "continue", "true", "false", "async", "await"};
// True when a closed `(...)` frame is immediately followed by `=>` (shorthand
// closure parameter list or match pattern arm, not a call).
auto IsFollowedByArrow(const std::string& text, const ScanFrame& frame) -> bool
{
    if (frame.m_End == TextScan::k_Unclosed)
    {
        return false;
    }
    size_t pos = static_cast<size_t>(frame.m_End) + 1;
    while (pos < text.size())
    {
        if (Space(text[pos]))
        {
            ++pos;
            continue;
        }
        if (text.compare(pos, 2, "//") == 0)
        {
            const auto k_Nl = text.find('\n', pos + 2);
            pos = k_Nl == std::string::npos ? text.size() : k_Nl + 1;
            continue;
        }
        if (text.compare(pos, 2, "/*") == 0)
        {
            const auto k_End = text.find("*/", pos + 2);
            pos = k_End == std::string::npos ? text.size() : k_End + 2;
            continue;
        }
        break;
    }
    return pos + 1 < text.size() && text[pos] == '=' && text[pos + 1] == '>';
}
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
    int32_t bodyFrame = -1;
    for (auto at = frame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
    {
        const auto k_Open = scan.m_Frames[static_cast<size_t>(at)].m_Open;
        if (k_Open == '{')
        {
            bodyFrame = at;
            break;
        }
        closers += k_Open == '(' ? ')' : ']';
    }
    if (bodyFrame < 0)
    {
        return {};
    }
    // An open block above the call (`unsafe { poke(p, |` mid-edit: the file's
    // last `}` closes the block, so the fn body stays open) gets its `}` at the
    // text end (c-debt-batch2). When an unclosed call/index encloses that block
    // (e.g. `apply(v, x => { helper(x, |`), close the block and wrapper before
    // the rest of the file so the outer call still parses.
    int32_t outermost = bodyFrame;
    for (auto at = bodyFrame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
    {
        if (scan.m_Frames[static_cast<size_t>(at)].m_Open == '{')
        {
            outermost = at;
        }
    }
    int32_t stopAt = -1;
    for (auto at = scan.m_Frames[static_cast<size_t>(bodyFrame)].m_Parent; at >= 0 && at != outermost;
         at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
    {
        const auto& above = scan.m_Frames[static_cast<size_t>(at)];
        if (above.m_End == TextScan::k_Unclosed && (above.m_Open == '(' || above.m_Open == '['))
        {
            stopAt = at;
        }
    }
    const auto k_Line = text.find('\n', offset);
    std::string wrapTail;
    std::string tail;
    if (stopAt >= 0)
    {
        size_t wrapCloses = 0;
        for (auto at = bodyFrame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
        {
            const auto& above = scan.m_Frames[static_cast<size_t>(at)];
            if (above.m_Open == '{')
            {
                wrapTail += "\n}";
                ++wrapCloses;
            }
            else
            {
                wrapTail += above.m_Open == '(' ? ')' : ']';
            }
            if (at == stopAt)
            {
                break;
            }
        }
        wrapTail += ';';
        size_t totalOpens = 0;
        size_t matchedCloses = 0;
        for (auto at = bodyFrame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
        {
            const auto& above = scan.m_Frames[static_cast<size_t>(at)];
            if (above.m_Open == '{')
            {
                ++totalOpens;
                if (above.m_End != TextScan::k_Unclosed && k_Line != std::string::npos &&
                    static_cast<size_t>(above.m_End) > k_Line)
                {
                    ++matchedCloses;
                }
            }
            if (at == outermost)
            {
                break;
            }
        }
        for (size_t i = matchedCloses + wrapCloses; i < totalOpens; ++i)
        {
            tail += "\n}";
        }
    }
    else
    {
        for (auto at = frame; at >= 0; at = scan.m_Frames[static_cast<size_t>(at)].m_Parent)
        {
            const auto& above = scan.m_Frames[static_cast<size_t>(at)];
            if (above.m_Open == '{' && above.m_End == TextScan::k_Unclosed)
            {
                tail += "\n}";
            }
        }
    }
    return k_Head + closers + ";" + wrapTail + (k_Line == std::string::npos ? std::string{} : text.substr(k_Line)) +
           tail;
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
// Find the resolved FnPointer type of an indirect call target covering `offset`.
auto FindFnPointerAt(const Analysis& analysis, size_t offset) -> std::optional<Type>
{
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    std::optional<Type> best;
    size_t bestLen = 0;
    const auto k_Consider = [&](const Expr& e)
    {
        if (e.m_Span.m_Start <= offset && offset < e.m_Span.m_End && e.m_Type.m_Form == Type::Form::FnPointer &&
            e.m_Type.m_Params && e.m_Type.m_Element)
        {
            const size_t k_Len = e.m_Span.m_End - e.m_Span.m_Start;
            if (!best || k_Len < bestLen)
            {
                best = e.m_Type;
                bestLen = k_Len;
            }
        }
    };
    const auto k_WalkExpr = [&](const Expr* root)
    {
        if (!root)
        {
            return;
        }
        std::vector<const Expr*> exprs{root};
        std::vector<const Stmt*> stmts;
        while (!exprs.empty() || !stmts.empty())
        {
            if (!stmts.empty())
            {
                const auto* s = stmts.back();
                stmts.pop_back();
                for (const auto* childExpr : {&s->m_Expr, &s->m_Condition, &s->m_Place})
                {
                    if (*childExpr)
                    {
                        exprs.push_back(childExpr->Get());
                    }
                }
                for (const auto& child : s->m_Statements)
                {
                    if (child)
                    {
                        stmts.push_back(child.Get());
                    }
                }
                for (const auto* child : {&s->m_Body, &s->m_Otherwise, &s->m_Init, &s->m_Increment})
                {
                    if (*child)
                    {
                        stmts.push_back(child->Get());
                    }
                }
                continue;
            }
            const auto* e = exprs.back();
            exprs.pop_back();
            k_Consider(*e);
            if (e->m_Count)
            {
                exprs.push_back(e->m_Count.get());
            }
            if (e->m_UpdateBase)
            {
                exprs.push_back(e->m_UpdateBase.Get());
            }
            for (const auto& arg : e->m_Args)
            {
                if (arg)
                {
                    exprs.push_back(arg.Get());
                }
            }
            for (const auto& arm : e->m_Arms)
            {
                if (arm && arm->m_Guard)
                {
                    exprs.push_back(arm->m_Guard.Get());
                }
                if (arm && arm->m_Expr)
                {
                    exprs.push_back(arm->m_Expr.Get());
                }
                if (arm && arm->m_Body)
                {
                    stmts.push_back(arm->m_Body.Get());
                }
            }
        }
    };
    const auto k_WalkStmt = [&](const Stmt* root)
    {
        if (!root)
        {
            return;
        }
        std::vector<const Stmt*> stmts{root};
        while (!stmts.empty())
        {
            const auto* s = stmts.back();
            stmts.pop_back();
            for (const auto* childExpr : {&s->m_Expr, &s->m_Condition, &s->m_Place})
            {
                if (*childExpr)
                {
                    k_WalkExpr(childExpr->Get());
                }
            }
            for (const auto& child : s->m_Statements)
            {
                if (child)
                {
                    stmts.push_back(child.Get());
                }
            }
            for (const auto* child : {&s->m_Body, &s->m_Otherwise, &s->m_Init, &s->m_Increment})
            {
                if (*child)
                {
                    stmts.push_back(child->Get());
                }
            }
        }
    };
    const auto& mod = analysis.m_Program->m_Units.front()->m_Module;
    for (const auto& fn : mod.m_Functions)
    {
        k_WalkStmt(fn.m_Body.Get());
    }
    for (const auto& synth : mod.m_SynthesizedMethods)
    {
        if (synth)
        {
            k_WalkStmt(synth->m_Body.Get());
        }
    }
    for (const auto& c : mod.m_Constants)
    {
        k_WalkExpr(c.m_Expr.Get());
    }
    for (const auto& g : mod.m_Globals)
    {
        k_WalkExpr(g.m_Initializer.Get());
    }
    return best;
}
auto BuildFnPointerSignature(const Type& fnType, size_t active) -> Json
{
    auto sigLabel = DisplayType(fnType);
    std::vector<std::pair<size_t, size_t>> paramRanges;
    if (const auto k_Open = sigLabel.find('('); k_Open != std::string::npos)
    {
        int parenDepth = 0;
        int angleDepth = 0;
        int bracketDepth = 0;
        size_t itemStart = k_Open + 1;
        const auto k_PushTrimmed = [&](size_t from, size_t to)
        {
            while (from < to && Space(sigLabel[from]))
            {
                ++from;
            }
            while (to > from && Space(sigLabel[to - 1]))
            {
                --to;
            }
            if (from < to)
            {
                paramRanges.emplace_back(from, to);
            }
        };
        for (size_t idx = k_Open + 1; idx < sigLabel.size(); ++idx)
        {
            const char k_Ch = sigLabel[idx];
            if (k_Ch == '(')
            {
                ++parenDepth;
            }
            else if (k_Ch == ')')
            {
                if (parenDepth == 0 && angleDepth == 0 && bracketDepth == 0)
                {
                    k_PushTrimmed(itemStart, idx);
                    break;
                }
                if (parenDepth > 0)
                {
                    --parenDepth;
                }
            }
            else if (k_Ch == '<')
            {
                ++angleDepth;
            }
            else if (k_Ch == '>' && angleDepth > 0)
            {
                --angleDepth;
            }
            else if (k_Ch == '[' || k_Ch == '{')
            {
                ++bracketDepth;
            }
            else if ((k_Ch == ']' || k_Ch == '}') && bracketDepth > 0)
            {
                --bracketDepth;
            }
            else if (k_Ch == ',' && parenDepth == 0 && angleDepth == 0 && bracketDepth == 0)
            {
                k_PushTrimmed(itemStart, idx);
                itemStart = idx + 1;
            }
        }
    }
    if (sigLabel.size() > k_MaxSignatureLabelBytes)
    {
        size_t cut = k_MaxSignatureLabelBytes;
        while (cut > 0 && (static_cast<unsigned char>(sigLabel[cut]) & 0xc0u) == 0x80u)
        {
            --cut;
        }
        sigLabel.resize(cut);
        sigLabel += "...";
        std::erase_if(paramRanges,
                      [&](const auto& range)
                      {
                          return range.second > cut;
                      });
    }
    if (fnType.CVariadic() && !paramRanges.empty())
    {
        active = std::min(active, paramRanges.size() - 1);
    }
    auto paramsJson = Json::Array();
    Utf16Cursor cursorUtf16{sigLabel};
    for (const auto [k_From, k_To] : paramRanges)
    {
        const auto k_Start = cursorUtf16.Advance(k_From);
        const auto k_End = cursorUtf16.Advance(k_To);
        paramsJson.Push(Json::Object().Set("label", Json::Array()
                                                        .Push(Json::Number(static_cast<int64_t>(k_Start)))
                                                        .Push(Json::Number(static_cast<int64_t>(k_End)))));
    }
    auto sigObj = Json::Object().Set("label", Json::String(sigLabel)).Set("parameters", std::move(paramsJson));
    return Json::Object()
        .Set("signatures", Json::Array().Push(std::move(sigObj)))
        .Set("activeSignature", Json::Number(0))
        .Set("activeParameter", Json::Number(static_cast<int64_t>(active)));
}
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
        for (const auto& iface : unit->m_Module.m_Interfaces)
        {
            for (const auto& req : iface.m_Requirements)
            {
                if (req.m_Span.m_Start <= reference.m_Declaration.m_Start &&
                    reference.m_Declaration.m_End <= req.m_Span.m_End && req.m_DestructorTarget.empty() &&
                    !req.m_Placeholder)
                {
                    return CalleeTarget{unit.get(), &req, reference.m_Declaration};
                }
            }
        }
        if (const auto k_Delegated = FindDelegatedForwarder(program, reference);
            k_Delegated && k_Delegated->m_Unit == unit.get() && k_Delegated->m_Method &&
            k_Delegated->m_Method->m_DestructorTarget.empty() && !k_Delegated->m_Method->m_Placeholder)
        {
            return CalleeTarget{unit.get(), k_Delegated->m_Method, reference.m_Declaration};
        }
        for (const auto& synth : unit->m_Module.m_SynthesizedMethods)
        {
            if (synth && synth->m_Span.m_Start <= reference.m_Declaration.m_Start &&
                reference.m_Declaration.m_End <= synth->m_Span.m_End && synth->m_DestructorTarget.empty() &&
                !synth->m_Placeholder)
            {
                return CalleeTarget{unit.get(), synth.get(), reference.m_Declaration};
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
        if (candidate.m_Open != '(' || IsFollowedByArrow(text, candidate))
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
    std::optional<Type> fnPointer;
    const Analysis* resolvedAnalysis = nullptr;
    if (auto* analysis = Current(document))
    {
        resolved = k_Locate(*analysis);
        if (resolved)
        {
            resolvedAnalysis = analysis;
        }
        else
        {
            fnPointer = FindFnPointerAt(*analysis, callee.m_Start);
        }
    }
    if (m_Interrupted)
    {
        return {};
    }
    if (!resolved && !fnPointer)
    {
        auto closed = ClosedCall(text, k_Scan, call, k_Offset);
        if (!closed.empty())
        {
            probed = Probe(document, std::move(closed),
                           callee.m_Start); // on the worker (D212)
            if (probed)
            {
                resolved = k_Locate(*probed);
                if (resolved)
                {
                    resolvedAnalysis = probed.get();
                }
                else
                {
                    fnPointer = FindFnPointerAt(*probed, callee.m_Start);
                }
            }
            m_Stats.m_ProbeHits += (resolved || fnPointer) ? 1 : 0;
        }
    }
    if (!resolved)
    {
        return fnPointer ? BuildFnPointerSignature(*fnPointer, active) : Json{};
    }
    const auto& function = *resolved->m_Function;
    const auto& textOfOwner = resolved->m_Owner->m_Source->m_Text;
    const bool k_OmittedSelf = HasSynthesizedSelfParam(function);
    const size_t k_FirstParam = k_OmittedSelf ? 1 : 0;
    // Label and the byte range of each parameter in it (DisplayFunction's layout).
    auto label = DisplayFunction(function, textOfOwner);
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t cursor = label.find('(');
    if (cursor != std::string::npos)
    {
        ++cursor;
        const auto k_ScanDefaultEnd = [&](size_t from) -> size_t
        {
            int depth = 0;
            char quote = '\0';
            for (size_t pos = from; pos < label.size(); ++pos)
            {
                const char k_Ch = label[pos];
                if (quote != '\0')
                {
                    if (k_Ch == '\\' && pos + 1 < label.size())
                    {
                        ++pos;
                    }
                    else if (k_Ch == quote)
                    {
                        quote = '\0';
                    }
                    continue;
                }
                if (k_Ch == '"' || k_Ch == '\'')
                {
                    quote = k_Ch;
                }
                else if (k_Ch == '(' || k_Ch == '[' || k_Ch == '{')
                {
                    ++depth;
                }
                else if (k_Ch == ')' || k_Ch == ']' || k_Ch == '}')
                {
                    if (depth == 0)
                    {
                        return pos;
                    }
                    --depth;
                }
                else if (k_Ch == ',' && depth == 0)
                {
                    return pos;
                }
            }
            return label.size();
        };
        for (size_t i = k_FirstParam; i < function.m_Parameters.size(); ++i)
        {
            const auto& parameter = function.m_Parameters[i];
            const auto k_Shown = std::string(parameter.m_Params ? "params " : "") +
                                 std::string(parameter.m_Pinning ? "pin " : "") +
                                 std::string(parameter.m_MutableBinding ? "var " : "") + parameter.m_Name + ": " +
                                 DisplayType(parameter.m_Type);
            cursor += i > k_FirstParam ? 2 : 0;
            if (label.compare(cursor, k_Shown.size(), k_Shown) != 0)
            {
                ranges.clear(); // the layout drifted; no parameter highlighting
                break;
            }
            size_t end = cursor + k_Shown.size();
            if (function.m_WrittenReceiverMode == Function::WrittenReceiverMode::FieldView && i == 0 &&
                parameter.m_Name == "self" && label.compare(end, 2, ".{") == 0)
            {
                const auto k_Close = label.find('}', end + 2);
                if (k_Close == std::string::npos)
                {
                    ranges.clear();
                    break;
                }
                end = k_Close + 1;
            }
            if (parameter.m_HasDefault)
            {
                if (label.compare(end, 3, " = ") != 0)
                {
                    ranges.clear();
                    break;
                }
                end = k_ScanDefaultEnd(end + 3);
            }
            ranges.emplace_back(cursor, end);
            cursor = end;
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
    // A method's receiver is not an argument of the call. For Beta2026 implicit
    // receivers, DisplayFunction already excluded synthesized `self`.
    const size_t k_FirstArgument = (k_OmittedSelf || function.m_Receiver) ? 1 : 0;
    if (!k_OmittedSelf && function.m_Receiver && !ranges.empty())
    {
        ranges.erase(ranges.begin());
    }
    // R5.8b (D615): a `params` parameter takes every argument from its position
    // on.
    if (!ranges.empty() && ranges.size() + k_FirstArgument == function.m_Parameters.size() &&
        function.m_Parameters.back().m_Params)
    {
        active = std::min(active, ranges.size() - 1);
    }
    Docs docs;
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
        const auto& name = function.m_Parameters[i + k_FirstArgument].m_Name;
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
    std::string documentation = docs(textOfOwner, resolved->m_Declaration);
    if (HasParameterDefaults(function))
    {
        const size_t k_ReqTotal = RequiredParameterCount(function);
        const size_t k_ReqArgs = k_ReqTotal > k_FirstArgument ? k_ReqTotal - k_FirstArgument : 0;
        const size_t k_AllArgs =
            function.m_Parameters.size() > k_FirstArgument ? function.m_Parameters.size() - k_FirstArgument : 0;
        if (k_ReqArgs < k_AllArgs)
        {
            const bool k_IsReq = resolvedAnalysis && resolvedAnalysis->m_Program &&
                                 IsInterfaceRequirement(*resolvedAnalysis->m_Program, *resolved->m_Owner, function);
            const std::string k_ArityNote =
                k_IsReq ? "Interface requirement: full arity (" + std::to_string(k_AllArgs) + " parameters)."
                        : "Required arguments: " + std::to_string(k_ReqArgs) + " of " + std::to_string(k_AllArgs) +
                              " (trailing parameters have defaults).";
            documentation = k_ArityNote + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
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
