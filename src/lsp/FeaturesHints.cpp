// textDocument/inlayHint (history.md#editor-tooling-r3 R3c.5 slice 2, D221,
// D252): from the document's own analysis only. Three kinds, each behind its
// own setting (all on by default):
//   - binding types: `: T` after a local binding written without a type;
//   - parameter names: `name:` before each call argument, unless the argument
//   is that name;
//   - borrow sources: ` from p` after a borrow-returning signature that left
//   `from` implied.
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/IntervalIndex.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Ast.hpp"
#include "protocol/Json.hpp"
#include "sema/Reflection.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
auto Space(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
auto SkipSpace(const std::string& text, size_t at, size_t end) -> size_t
{
    while (at < end && Space(text[at]))
    {
        ++at;
    }
    return at;
}
using Hint = InlayHintItem;
// The type of a `let x: T` / `var x: T` binding detail, or empty.
auto BindingType(const std::string& detail) -> std::string
{
    if (!detail.starts_with("let ") && !detail.starts_with("var "))
    {
        return {};
    }
    const auto k_Colon = detail.find(": ");
    return k_Colon == std::string::npos ? std::string{} : detail.substr(k_Colon + 2);
}
auto Word(char c) -> bool
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
// True for `Type.method(` or `Type::method(` where `name` is `Type.method`:
// the identifier before the separator at `callee` is the method's type (a type
// alias spelling is not recognized).
auto TypeQualified(const std::string& text, size_t callee, const std::string& name) -> bool
{
    const auto k_Dot = name.rfind('.');
    size_t sepLen = 0;
    if (callee >= 1 && text[callee - 1] == '.')
    {
        sepLen = 1;
    }
    else if (callee >= 2 && text[callee - 1] == ':' && text[callee - 2] == ':')
    {
        sepLen = 2;
    }
    if (k_Dot == std::string::npos || k_Dot == 0 || sepLen == 0)
    {
        return false;
    }
    auto typeStart = name.find_last_of(":.", k_Dot - 1);
    typeStart = typeStart == std::string::npos ? 0 : typeStart + 1;
    const auto k_Type = std::string_view(name).substr(typeStart, k_Dot - typeStart);
    size_t start = callee - sepLen;
    while (start > 0 && Word(text[start - 1]))
    {
        --start;
    }
    return std::string_view(text).substr(start, callee - sepLen - start) == k_Type;
}
auto TypeHasParam(const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Parameter || (t.m_Form == Type::Form::Named && t.m_Name.Str() == "Self") ||
        (t.m_Traits && t.m_Traits->m_Parametric))
    {
        return true;
    }
    if ((t.m_Element && TypeHasParam(*t.m_Element)) || (t.m_Error && TypeHasParam(*t.m_Error)))
    {
        return true;
    }
    if ((t.SignatureLeaf() || t.IsTupleType()) && t.m_Params)
    {
        for (const auto& param : *t.m_Params)
        {
            if (TypeHasParam(param))
            {
                return true;
            }
        }
    }
    return false;
}
} // namespace

// D367: per analysis, the text scan (call frames), own-file references with a
// usable span by end offset, and each call reference's [callee end, argument
// list end] for the range start.
struct HintIndex
{
    TextScan m_Scan;
    std::vector<uint32_t> m_ByEnd; // reference ids, ascending span.end
    IntervalIndex m_Calls;         // id = reference id
};
namespace
{
auto BuildHintIndex(const Analysis& analysis) -> std::shared_ptr<const HintIndex>
{
    auto index = std::make_shared<HintIndex>();
    const auto& text = analysis.m_Source->m_Text;
    const auto& path = analysis.m_Source->m_Path;
    const auto& references = analysis.m_Index.m_References;
    index->m_Scan = ScanText(text);
    const auto& frames = index->m_Scan.m_Frames;
    std::vector<IntervalIndex::Entry> calls;
    for (size_t id = 0; id < references.size(); ++id)
    {
        const auto& reference = references[id];
        if (reference.m_File != path || reference.m_Span.m_End <= reference.m_Span.m_Start ||
            reference.m_Span.m_End > text.size())
        {
            continue;
        }
        index->m_ByEnd.push_back(static_cast<uint32_t>(id));
        if (reference.m_Kind != SymbolReference::Kind::Function && reference.m_Kind != SymbolReference::Kind::Method)
        {
            continue;
        }
        const auto k_Open = SkipSpace(text, reference.m_Span.m_End, text.size());
        const auto k_Frame = std::lower_bound(frames.begin(), frames.end(), k_Open,
                                              [](const ScanFrame& f, size_t at)
                                              {
                                                  return f.m_Start < at;
                                              });
        if (k_Open < text.size() && text[k_Open] == '(' && k_Frame != frames.end() && k_Frame->m_Start == k_Open &&
            k_Frame->m_End != TextScan::k_Unclosed)
        {
            calls.push_back({reference.m_Span.m_End, k_Frame->m_End, id});
        }
    }
    std::stable_sort(index->m_ByEnd.begin(), index->m_ByEnd.end(),
                     [&](uint32_t a, uint32_t b)
                     {
                         return references[a].m_Span.m_End < references[b].m_Span.m_End;
                     });
    index->m_Calls = IntervalIndex(std::move(calls));
    return index;
}
} // namespace

auto Server::ApplyHintSettings(const Json* settings) -> bool
{
    bool changed = false;
    const auto k_Apply = [&](const char* key, bool& value)
    {
        if (const auto k_Setting = InlayHintSetting(settings, key); k_Setting && *k_Setting != value)
        {
            value = *k_Setting;
            changed = true;
        }
    };
    k_Apply("bindingTypes", m_HintSettings.m_BindingTypes);
    k_Apply("parameterNames", m_HintSettings.m_ParameterNames);
    k_Apply("borrowSources", m_HintSettings.m_BorrowSources);
    k_Apply("moves", m_HintSettings.m_Moves);
    return changed;
}

auto Server::InlayHints(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const auto& text = analysis->m_Source->m_Text;
    const LineIndex k_Lines(text);
    const auto* range = params.Get("range");
    const auto k_RangeFrom = k_Lines.Offset(range->Get("start"), m_Utf8);
    const auto k_RangeTo = k_Lines.Offset(range->Get("end"), m_Utf8);
    if (!k_RangeFrom || !k_RangeTo || *k_RangeTo < *k_RangeFrom)
    {
        return Json::Array();
    }
    const auto k_Collect = [&](size_t from, size_t to)
    {
        const auto k_Inside = [&](size_t offset)
        {
            return from <= offset && offset <= to;
        };
        const auto& path = analysis->m_Source->m_Path;
        std::vector<Hint> hints;
        if (!analysis->m_HintIndex)
        {
            analysis->m_HintIndex = BuildHintIndex(*analysis);
        }
        const auto& index = *analysis->m_HintIndex;
        const auto* scan = &index.m_Scan;
        const auto& references = analysis->m_Index.m_References;
        // D367: only references ending inside the range, plus calls whose callee
        // ends before it and whose argument list reaches into it, instead of every
        // reference before the end.
        std::vector<uint32_t> visit;
        for (const auto k_Id : index.m_Calls.Containing(from))
        {
            if (references[k_Id].m_Span.m_End < from)
            {
                visit.push_back(static_cast<uint32_t>(k_Id));
            }
        }
        const auto k_First = std::lower_bound(index.m_ByEnd.begin(), index.m_ByEnd.end(), from,
                                              [&](uint32_t id, size_t at)
                                              {
                                                  return references[id].m_Span.m_End < at;
                                              });
        for (auto at = k_First; at != index.m_ByEnd.end() && references[*at].m_Span.m_End <= to; ++at)
        {
            visit.push_back(*at);
        }
        m_Stats.m_HintReferences += static_cast<int64_t>(visit.size());
        std::vector<std::pair<size_t, size_t>> synthSelfDeclSpans;
        if (analysis->m_Program && !analysis->m_Program->m_Units.empty())
        {
            for (const auto& fn : analysis->m_Program->m_Units[0]->m_Module.m_Functions)
            {
                if (HasSynthesizedSelfParam(fn))
                {
                    const auto& span = fn.m_Parameters.front().m_Span;
                    if (span.m_Start <= span.m_End && span.m_End <= text.size() &&
                        text.compare(span.m_Start, span.m_End - span.m_Start, "self") != 0)
                    {
                        synthSelfDeclSpans.emplace_back(span.m_Start, span.m_End);
                    }
                }
            }
        }
        for (const auto k_Id : visit)
        {
            const auto& reference = references[k_Id];
            const bool k_Declaration = reference.m_Target == path &&
                                       reference.m_Span.m_Start == reference.m_Declaration.m_Start &&
                                       reference.m_Span.m_End == reference.m_Declaration.m_End;
            if (reference.m_Kind == SymbolReference::Kind::Local && k_Declaration)
            {
                if ((reference.m_Detail.starts_with("let self: ") || reference.m_Detail.starts_with("var self: ")) &&
                    std::find(synthSelfDeclSpans.begin(), synthSelfDeclSpans.end(),
                              std::pair{reference.m_Span.m_Start, reference.m_Span.m_End}) != synthSelfDeclSpans.end())
                {
                    continue;
                }
                if (!m_HintSettings.m_BindingTypes || !k_Inside(reference.m_Span.m_End))
                {
                    continue;
                }
                // Written type (`let x: T`, parameters) -> no hint.
                const auto k_Next = SkipSpace(text, reference.m_Span.m_End, text.size());
                if (k_Next < text.size() && text[k_Next] == ':')
                {
                    continue;
                }
                const auto k_Type = BindingType(reference.m_Detail);
                if (!k_Type.empty())
                {
                    hints.push_back({reference.m_Span.m_End, ": " + k_Type, 1, false, false, {}});
                }
                continue;
            }
            if (k_Declaration || !m_HintSettings.m_ParameterNames || !analysis->m_Program ||
                (reference.m_Kind != SymbolReference::Kind::Function &&
                 reference.m_Kind != SymbolReference::Kind::Method))
            {
                continue;
            }
            const auto k_Open = SkipSpace(text, reference.m_Span.m_End, text.size());
            if (k_Open >= text.size() || text[k_Open] != '(')
            {
                continue; // named, not called
            }
            const auto k_Callee = FunctionAt(*analysis->m_Program, reference);
            if (!k_Callee)
            {
                continue;
            }
            const auto k_FrameAt = std::lower_bound(scan->m_Frames.begin(), scan->m_Frames.end(), k_Open,
                                                    [](const ScanFrame& frame, size_t at)
                                                    {
                                                        return frame.m_Start < at;
                                                    });
            if (k_FrameAt == scan->m_Frames.end() || k_FrameAt->m_Start != k_Open ||
                k_FrameAt->m_End == TextScan::k_Unclosed || k_FrameAt->m_End < from)
            {
                continue;
            }
            const auto k_Frame = static_cast<int32_t>(k_FrameAt - scan->m_Frames.begin());
            const auto& parameters = k_Callee->m_Function->m_Parameters;
            // `value.method(...)`: the receiver is not an argument.
            // `Type.method(value, ...)` passes it first, so it is labelled like any
            // parameter (D362).
            const size_t k_StartParameter =
                k_Callee->m_Function->m_Receiver &&
                        !TypeQualified(text, reference.m_Span.m_Start, k_Callee->m_Function->m_Name)
                    ? 1
                    : 0;
            size_t parameter = k_StartParameter;
            size_t argument = k_Open + 1;
            const auto k_Label = [&](size_t start, size_t end)
            {
                start = SkipSpace(text, start, end);
                if (parameter >= parameters.size() || start >= end || !k_Inside(start))
                {
                    return;
                }
                const auto& name = parameters[parameter].m_Name;
                auto finish = end;
                while (finish > start && Space(text[finish - 1]))
                {
                    --finish;
                }
                const bool k_Same = text.compare(start, finish - start, name) == 0;
                if (!k_Same && !name.empty() && name != "_")
                {
                    hints.push_back({start, name + ":", 2, false, true, {}});
                }
            };
            size_t commaCount = 0;
            for (const auto& cut : scan->Cuts(k_Frame))
            {
                if (!cut.m_Comma)
                {
                    continue;
                }
                k_Label(argument, cut.m_End);
                ++parameter;
                ++commaCount;
                argument = cut.m_Next;
            }
            k_Label(argument, k_FrameAt->m_End);
            const bool k_TrailingArg = SkipSpace(text, argument, k_FrameAt->m_End) < k_FrameAt->m_End;
            const size_t k_WrittenArgs = commaCount + (k_TrailingArg ? 1 : 0);
            if (!parameters.empty() && k_StartParameter + k_WrittenArgs + 1 == parameters.size() &&
                k_Inside(k_FrameAt->m_End))
            {
                const auto& lastType = parameters.back().m_Type;
                const Structure* st = nullptr;
                if (lastType.m_Form == Type::Form::Named && !lastType.m_Args && analysis->m_Program &&
                    analysis->m_Program->m_Structures)
                {
                    if (const auto k_Found = analysis->m_Program->m_Structures->find(lastType.m_Name.Str());
                        k_Found != analysis->m_Program->m_Structures->end())
                    {
                        st = k_Found->second;
                    }
                }
                if (st && analysis->m_Program->IsLangItem(Agni::LangItem::Caller, st))
                {
                    const auto k_Slash = path.find_last_of("/\\");
                    const auto k_Basename = k_Slash == std::string::npos ? path : path.substr(k_Slash + 1);
                    const auto k_Line = analysis->m_Source->Position(reference.m_Span.m_Start).first;
                    const bool k_HasPrior = k_WrittenArgs > 0 || commaCount > 0;
                    hints.push_back({k_FrameAt->m_End,
                                     (k_HasPrior ? std::string(", ") : std::string()) + parameters.back().m_Name +
                                         ": " + k_Basename + ":" + std::to_string(k_Line),
                                     2,
                                     false,
                                     false,
                                     {}});
                }
            }
        }
        // Borrow sources the checker inferred (D221): root unit signatures without
        // `from`.
        if (m_HintSettings.m_BorrowSources && analysis->m_Program && !analysis->m_Program->m_Units.empty() &&
            analysis->m_Program->m_Units[0]->m_Source->m_Path == path)
        {
            for (const auto& function : analysis->m_Program->m_Units[0]->m_Module.m_Functions)
            {
                if (!function.m_BorrowFrom.empty() || !function.m_BorrowSource || !function.m_Body ||
                    function.m_Poisoned || function.m_Placeholder ||
                    *function.m_BorrowSource >= function.m_Parameters.size() || !function.m_Result.ContainsBorrow() ||
                    (function.m_Receiver && *function.m_BorrowSource == 0))
                {
                    // D252: a receiver source is the obvious default; only parameter
                    // sources show.
                    continue;
                }
                // Comments between the result type and the body are skipped
                // (c-debt-batch1).
                auto at = index.m_Scan.CodeEndBefore(text, function.m_Body->m_Span.m_Start, function.m_Span.m_Start);
                if (at >= 2 && text.compare(at - 2, 2, "=>") == 0)
                {
                    at = index.m_Scan.CodeEndBefore(text, at - 2, function.m_Span.m_Start);
                }
                if (k_Inside(at))
                {
                    hints.push_back({at,
                                     "from " + function.m_Parameters[*function.m_BorrowSource].m_Name,
                                     1,
                                     true,
                                     false,
                                     {},
                                     true});
                }
            }
        }
        // Move sites the borrow check reported (D261, D282): `moved` after the
        // value of each `move`. A file the check never reached (syntax error,
        // stopped earlier) has no facts and no hints.
        if (m_HintSettings.m_Moves)
        {
            for (const auto& move : analysis->m_Facts.m_Moves)
            {
                if (move.m_Source->m_Path == path && move.m_Value.m_End <= text.size() && k_Inside(move.m_Value.m_End))
                {
                    hints.push_back({move.m_Value.m_End, "moved", 0, true, false,
                                     "`" +
                                         text.substr(move.m_Value.m_Start, move.m_Value.m_End - move.m_Value.m_Start) +
                                         "` moves here: later uses are errors",
                                     true});
                }
            }
        }
        // UA.7: concrete `const for (f in meta::fields<T>())` /
        // `meta::variants<E>()` hints.
        if (m_HintSettings.m_BindingTypes && analysis->m_Program && !analysis->m_Program->m_Units.empty() &&
            analysis->m_Program->m_Units[0]->m_Source->m_Path == path)
        {
            const auto& rootMod = analysis->m_Program->m_Units[0]->m_Module;
            std::function<void(const Stmt&)> visitStmt;
            std::function<void(const Expr&)> visitExpr;
            visitExpr = [&](const Expr& e)
            {
                for (const auto& arg : e.m_Args)
                {
                    if (arg)
                    {
                        visitExpr(*arg);
                    }
                }
                for (const auto& arm : e.m_Arms)
                {
                    if (arm)
                    {
                        if (arm->m_Expr)
                        {
                            visitExpr(*arm->m_Expr);
                        }
                        if (arm->m_Body)
                        {
                            visitStmt(*arm->m_Body);
                        }
                    }
                }
            };
            visitStmt = [&](const Stmt& st)
            {
                if (st.m_Kind == Stmt::Kind::ConstFor && st.m_ConstFor && st.m_Body)
                {
                    const auto& info = *st.m_ConstFor;
                    if (!TypeHasParam(info.m_TargetType))
                    {
                        const auto k_At =
                            index.m_Scan.CodeEndBefore(text, st.m_Body->m_Span.m_Start, st.m_Span.m_Start);
                        if (k_At > st.m_Span.m_Start && k_Inside(k_At))
                        {
                            if (info.m_Kind == Stmt::ConstForInfo::Kind::Fields && analysis->m_Program->m_Structures)
                            {
                                const auto k_Found =
                                    analysis->m_Program->m_Structures->find(info.m_TargetType.m_Name.Str());
                                if (k_Found != analysis->m_Program->m_Structures->end())
                                {
                                    size_t count = 0;
                                    for (const auto& field : k_Found->second->m_Fields)
                                    {
                                        if (MetaFieldVisible(*k_Found->second, field, rootMod.m_Name))
                                        {
                                            ++count;
                                        }
                                    }
                                    hints.push_back({k_At, "x " + std::to_string(count) + " fields", 1, true, false,
                                                     "unrolls over " + std::to_string(count) + " visible fields",
                                                     false});
                                }
                            }
                            else if (info.m_Kind == Stmt::ConstForInfo::Kind::Variants &&
                                     analysis->m_Program->m_Enumerations)
                            {
                                const auto k_Found =
                                    analysis->m_Program->m_Enumerations->find(info.m_TargetType.m_Name.Str());
                                if (k_Found != analysis->m_Program->m_Enumerations->end())
                                {
                                    size_t count = 0;
                                    for (const auto& variant : k_Found->second->m_Variants)
                                    {
                                        if (!variant.m_Inactive)
                                        {
                                            ++count;
                                        }
                                    }
                                    hints.push_back({k_At, "x " + std::to_string(count) + " variants", 1, true, false,
                                                     "unrolls over " + std::to_string(count) + " variants", false});
                                }
                            }
                        }
                    }
                }
                for (const auto& child : st.m_Statements)
                {
                    if (child)
                    {
                        visitStmt(*child);
                    }
                }
                for (const auto* child : {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
                {
                    if (child)
                    {
                        visitStmt(*child);
                    }
                }
                for (const auto* e : {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()})
                {
                    if (e)
                    {
                        visitExpr(*e);
                    }
                }
            };
            for (const auto& function : rootMod.m_Functions)
            {
                if (function.m_Poisoned || function.m_Placeholder || !function.m_Body)
                {
                    continue;
                }
                visitStmt(*function.m_Body);
            }
        }
        return hints;
    };
    const auto k_From = *k_RangeFrom;
    const auto k_To = *k_RangeTo;
    auto hints = k_Collect(k_From, k_To);
    // Last-good hints per function (D375, history.md#editor-r3d "Last-good inlay
    // hints"): a syntax error anywhere skips the borrow check, so `moved` /
    // `from` hints would drop file-wide.
    if (analysis->m_Program && !analysis->m_Program->m_Units.empty() &&
        analysis->m_Program->m_Units[0]->m_Source->m_Path == analysis->m_Source->m_Path)
    {
        const auto& functions = analysis->m_Program->m_Units[0]->m_Module.m_Functions;
        std::unordered_set<std::string> present;
        std::unordered_map<std::string, size_t> seen;
        // Hints only the borrow check produces (`moved`, inferred `from p`): the
        // ones a syntax error drops and the memo keeps. Flagged where made, not
        // matched by label text.
        const auto k_BorrowDerived = [](const Hint& hint)
        {
            return hint.m_Borrow;
        };
        for (const auto& function : functions)
        {
            const auto k_Lo = std::min(function.m_Span.m_Start, text.size());
            const auto k_Hi = std::min(
                std::max(function.m_Span.m_End, function.m_Body ? function.m_Body->m_Span.m_End : 0), text.size());
            // A method's name already carries its owner (`Point.sum`), so same-name
            // methods on two types differ; twins of one name (target_conditions
            // variants) get an ordinal.
            auto key = (function.m_Receiver ? "method " : "fn ") + function.m_Name;
            if (const auto k_Twin = ++seen[key]; k_Twin > 1)
            {
                key += "#" + std::to_string(k_Twin);
            }
            present.insert(key);
            const auto k_CoverFrom = std::max(k_Lo, k_From);
            const auto k_CoverTo = std::min(k_Hi, k_To);
            if (k_Lo >= k_Hi || k_CoverFrom > k_CoverTo)
            {
                continue;
            }
            const auto k_Own = [&](const Hint& hint)
            {
                return k_CoverFrom <= hint.m_Offset && hint.m_Offset <= k_CoverTo;
            };
            const std::string_view k_Spelled(text.data() + k_Lo, k_Hi - k_Lo);
            if (!analysis->m_SyntaxFailed)
            {
                if (function.m_Placeholder || function.m_PartialBody)
                {
                    continue;
                }
                // `had` before operator[]: an insert may rehash and invalidate a found
                // iterator.
                const bool k_Had = document.m_HintMemo.contains(key);
                auto& memo = document.m_HintMemo[key];
                const bool k_Extend = k_Had && memo.m_Text == k_Spelled && memo.m_CoveredFrom <= k_CoverTo - k_Lo + 1 &&
                                      k_CoverFrom - k_Lo <= memo.m_CoveredTo + 1;
                if (!k_Extend)
                {
                    memo = HintMemo{std::string(k_Spelled), k_CoverFrom - k_Lo, k_CoverTo - k_Lo, {}};
                }
                std::erase_if(memo.m_Hints,
                              [&](const Hint& hint)
                              {
                                  return k_CoverFrom - k_Lo <= hint.m_Offset && hint.m_Offset <= k_CoverTo - k_Lo;
                              });
                for (const auto& hint : hints)
                {
                    if (k_Own(hint) && k_BorrowDerived(hint))
                    {
                        memo.m_Hints.push_back(hint);
                        memo.m_Hints.back().m_Offset -= k_Lo;
                    }
                }
                memo.m_CoveredFrom = std::min(memo.m_CoveredFrom, k_CoverFrom - k_Lo);
                memo.m_CoveredTo = std::max(memo.m_CoveredTo, k_CoverTo - k_Lo);
                continue;
            }
            const auto k_Found = document.m_HintMemo.find(key);
            if (k_Found == document.m_HintMemo.end() || k_Found->second.m_Text != k_Spelled)
            {
                continue; // changed (the broken function itself): its current hints
                          // only
            }
            const auto& memo = k_Found->second;
            const auto k_KeptFrom = std::max(k_CoverFrom, k_Lo + memo.m_CoveredFrom);
            const auto k_KeptTo = std::min(k_CoverTo, k_Lo + memo.m_CoveredTo);
            if (k_KeptFrom > k_KeptTo)
            {
                continue;
            }
            // Only the borrow facts come from the memo; binding / parameter hints
            // stay fresh, so a callee's renamed parameter relabels its callers even
            // while another fn is broken.
            std::erase_if(hints,
                          [&](const Hint& hint)
                          {
                              return k_KeptFrom <= hint.m_Offset && hint.m_Offset <= k_KeptTo && k_BorrowDerived(hint);
                          });
            for (const auto& hint : memo.m_Hints)
            {
                if (k_KeptFrom <= hint.m_Offset + k_Lo && hint.m_Offset + k_Lo <= k_KeptTo)
                {
                    hints.push_back(hint);
                    hints.back().m_Offset += k_Lo;
                }
            }
        }
        if (!analysis->m_SyntaxFailed)
        {
            std::erase_if(document.m_HintMemo,
                          [&](const auto& entry)
                          {
                              return !present.contains(entry.first);
                          });
        }
    }
    std::stable_sort(hints.begin(), hints.end(),
                     [](const Hint& a, const Hint& b)
                     {
                         return a.m_Offset < b.m_Offset;
                     });
    if (hints.size() > k_MaxInlayHints)
    {
        hints.resize(k_MaxInlayHints);
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, "Agni inlay hints cut at " + std::to_string(k_MaxInlayHints) + " hints for " + document.m_Uri);
    }
    auto result = Json::Array();
    for (auto& hint : hints)
    {
        auto item = Json::Object()
                        .Set("position", k_Lines.Position(hint.m_Offset, m_Utf8))
                        .Set("label", Json::String(std::move(hint.m_Label)));
        if (hint.m_Kind != 0)
        {
            item.Set("kind", Json::Number(hint.m_Kind));
        }
        if (!hint.m_Tooltip.empty())
        {
            item.Set("tooltip", Json::String(std::move(hint.m_Tooltip)));
        }
        if (hint.m_PadLeft)
        {
            item.Set("paddingLeft", Json::Boolean(true));
        }
        if (hint.m_PadRight)
        {
            item.Set("paddingRight", Json::Boolean(true));
        }
        result.Push(std::move(item));
    }
    return result;
}
} // namespace Agni::Lsp
