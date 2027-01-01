#include "lint/DeclarationRules.hpp"

#include "CapabilityGraph.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/Capabilities.hpp"
#include "language/LangItems.hpp"
#include "lint/SafetyComments.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/UnitRules.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

auto HasCommentTrivia(const std::vector<Trivia>& trivia, size_t start, size_t end) -> bool
{
    if (start >= end)
    {
        return false;
    }
    return std::ranges::any_of(trivia,
                               [&](const Trivia& t)
                               {
                                   return (t.m_Kind == Trivia::Kind::LineComment ||
                                           t.m_Kind == Trivia::Kind::BlockComment) &&
                                          t.m_Span.m_End > start && t.m_Span.m_Start < end;
                               });
}

auto TrimHorizontalWsLeft(std::string_view text, size_t pos, size_t floorPos) -> size_t
{
    while (pos > floorPos && (text[pos - 1] == ' ' || text[pos - 1] == '\t'))
    {
        --pos;
    }
    return pos;
}

auto MarkerRemovalSpan(std::string_view text, const ConformanceDecl& decl, Span ownerSpan) -> Span
{
    if (decl.m_Statement && decl.m_StatementSpan.m_Start < decl.m_StatementSpan.m_End &&
        decl.m_StatementSpan.m_End <= text.size())
    {
        return decl.m_StatementSpan;
    }
    if (decl.m_Span.m_Start >= decl.m_Span.m_End || decl.m_Span.m_End > text.size())
    {
        return {};
    }
    if (ownerSpan.m_Start >= decl.m_Span.m_Start || decl.m_Span.m_End > ownerSpan.m_End ||
        ownerSpan.m_End > text.size())
    {
        return {};
    }
    Source head;
    head.m_Text = std::string(text.substr(ownerSpan.m_Start, ownerSpan.m_End - ownerSpan.m_Start));
    std::vector<Token> tokens;
    std::vector<Trivia> trivia;
    if (!TryLex(head, tokens, &trivia))
    {
        return {};
    }
    const size_t k_RelStart = decl.m_Span.m_Start - ownerSpan.m_Start;
    const size_t k_RelEnd = decl.m_Span.m_End - ownerSpan.m_Start;
    std::optional<size_t> prevIdx;
    std::optional<size_t> nextIdx;
    for (size_t i = 0; i < tokens.size(); ++i)
    {
        if (tokens[i].m_Kind == Token::Kind::End)
        {
            break;
        }
        if (tokens[i].m_Span.m_End <= k_RelStart)
        {
            prevIdx = i;
        }
        else if (!nextIdx && tokens[i].m_Span.m_Start >= k_RelEnd)
        {
            nextIdx = i;
            break;
        }
    }
    const bool k_NextIsComma =
        nextIdx && tokens[*nextIdx].m_Kind == Token::Kind::Symbol && tokens[*nextIdx].m_Text == ",";
    const bool k_TrailingCommaOnly = k_NextIsComma && *nextIdx + 1 < tokens.size() &&
                                     tokens[*nextIdx + 1].m_Kind == Token::Kind::Symbol &&
                                     tokens[*nextIdx + 1].m_Text == "{";
    if (k_NextIsComma && !k_TrailingCommaOnly)
    {
        const Span k_Comma = tokens[*nextIdx].m_Span;
        if (HasCommentTrivia(trivia, k_RelEnd, k_Comma.m_End))
        {
            return {};
        }
        size_t after = ownerSpan.m_Start + k_Comma.m_End;
        while (after < ownerSpan.m_End && (text[after] == ' ' || text[after] == '\t'))
        {
            ++after;
        }
        return {decl.m_Span.m_Start, after};
    }
    if (!prevIdx)
    {
        return {};
    }
    const auto& prev = tokens[*prevIdx];
    const bool k_PrevIsComma = prev.m_Kind == Token::Kind::Symbol && prev.m_Text == ",";
    const bool k_PrevIsIntroducer = (prev.m_Kind == Token::Kind::Symbol && prev.m_Text == ":") ||
                                    (prev.m_Kind == Token::Kind::Word && prev.m_Text == "impl");
    if (!k_PrevIsComma && !k_PrevIsIntroducer)
    {
        return {};
    }
    if (HasCommentTrivia(trivia, prev.m_Span.m_Start, k_RelStart))
    {
        return {};
    }
    size_t rmEnd = decl.m_Span.m_End;
    if (k_TrailingCommaOnly)
    {
        const Span k_Comma = tokens[*nextIdx].m_Span;
        if (HasCommentTrivia(trivia, k_RelEnd, k_Comma.m_End))
        {
            return {};
        }
        rmEnd = ownerSpan.m_Start + k_Comma.m_End;
    }
    const size_t k_RmStart = TrimHorizontalWsLeft(text, ownerSpan.m_Start + prev.m_Span.m_Start, ownerSpan.m_Start);
    return {k_RmStart, rmEnd};
}

} // namespace

void UnsafeMarkerSafety(const Unit& unit, const SourceIndex& index, const std::vector<Span>& mergedInactive,
                        std::vector<Diagnostic>& out)
{
    const auto& module = unit.m_Module;
    const auto& source = *unit.m_Source;
    for (const auto& decl : module.m_Conformances)
    {
        if (decl.m_Poisoned || decl.m_Negated || !decl.m_UnsafeMarker || SpanIsInactive(mergedInactive, decl.m_Span))
        {
            continue;
        }
        Span anchor = decl.m_TargetSpan.m_Start < decl.m_Span.m_Start ? decl.m_TargetSpan : decl.m_Span;
        Span ownerDoc{};
        if (decl.m_Owner && !decl.m_Statement)
        {
            if (decl.m_OwnerEnumeration && *decl.m_Owner < module.m_Enumerations.size())
            {
                ownerDoc = module.m_Enumerations[*decl.m_Owner].m_Doc;
                anchor = module.m_Enumerations[*decl.m_Owner].m_Span;
            }
            else if (!decl.m_OwnerEnumeration && *decl.m_Owner < module.m_Structures.size())
            {
                ownerDoc = module.m_Structures[*decl.m_Owner].m_Doc;
                anchor = module.m_Structures[*decl.m_Owner].m_Span;
            }
        }
        const std::string k_TargetName = decl.m_Target.m_Name.Str();
        CheckSafetyTarget(source, index, anchor, {}, ownerDoc, "unsafe-marker",
                          "untagged `impl unsafe " + decl.m_InterfaceType.m_Name + "` on '" + k_TargetName +
                              "'; add a `/// SAFETY(<class>): ...` comment",
                          out);
    }
}

void RedundantMarkerOverrides(const Unit& unit, std::vector<Diagnostic>& out)
{
    const auto& module = unit.m_Module;
    const auto& text = unit.m_Source->m_Text;
    for (const auto& decl : module.m_Conformances)
    {
        if (decl.m_Poisoned || decl.m_Negated || !decl.m_UnsafeMarker || decl.m_InterfaceType.m_Args)
        {
            continue;
        }
        const std::string& path = decl.m_InterfaceType.m_Name;
        if (path != "Share" && path != "Transfer" && path != "ReloadSafe")
        {
            continue;
        }
        const CapProp k_Prop = path == "Share"      ? CapProp::Share
                               : path == "Transfer" ? CapProp::Transfer
                                                    : CapProp::ReloadSafe;
        const std::string k_Target = decl.m_Target.m_Name.Str();
        bool redundant = false;
        Span ownerSpan{};
        if (decl.m_Owner && !decl.m_Statement)
        {
            if (decl.m_OwnerEnumeration && *decl.m_Owner < module.m_Enumerations.size())
            {
                const auto& owner = module.m_Enumerations[*decl.m_Owner];
                ownerSpan = owner.m_Span;
                redundant = MarkerOverrideIsRedundant(owner, k_Prop);
            }
            else if (!decl.m_OwnerEnumeration && *decl.m_Owner < module.m_Structures.size())
            {
                const auto& owner = module.m_Structures[*decl.m_Owner];
                ownerSpan = owner.m_Span;
                redundant = MarkerOverrideIsRedundant(owner, k_Prop);
            }
        }
        else
        {
            for (const auto& s : module.m_Structures)
            {
                if (s.m_Name == k_Target)
                {
                    ownerSpan = s.m_Span;
                    redundant = MarkerOverrideIsRedundant(s, k_Prop);
                    break;
                }
            }
            if (!redundant)
            {
                for (const auto& e : module.m_Enumerations)
                {
                    if (e.m_Name == k_Target)
                    {
                        ownerSpan = e.m_Span;
                        redundant = MarkerOverrideIsRedundant(e, k_Prop);
                        break;
                    }
                }
            }
        }
        if (!redundant)
        {
            continue;
        }
        const Span k_FixSpan = MarkerRemovalSpan(text, decl, ownerSpan);
        Diagnostic d;
        d.m_Code = DiagnosticRules::k_CapabilityRedundantUnsafe.m_Code;
        d.m_Message = "redundant `impl unsafe ";
        d.m_Message += path;
        d.m_Message += "` on '";
        d.m_Message += k_Target;
        d.m_Message += "' (the type satisfies `";
        d.m_Message += path;
        d.m_Message += "` structurally)";
        d.m_Span = k_FixSpan.m_Start < k_FixSpan.m_End ? k_FixSpan : decl.m_Span;
        d.m_Location = unit.m_Source->Locate(d.m_Span);
        if (k_FixSpan.m_Start < k_FixSpan.m_End)
        {
            d.m_Fix = std::string{};
        }
        auto& facts = d.m_Facts.emplace();
        facts.m_Kind = DiagnosticRules::k_CapabilityRedundantUnsafe.m_Kind;
        facts.m_Rule = DiagnosticRules::k_CapabilityRedundantUnsafe.m_Name;
        facts.m_Operation = "declare-marker";
        facts.m_Place = k_Target;
        facts.m_Notes.push_back("Remove `impl unsafe " + path + "`; the marker is already satisfied structurally.");
        out.push_back(std::move(d));
    }
}

void CheckRedundantFromUnit(const Unit& unit, std::vector<Diagnostic>& out)
{
    if (!unit.m_Source)
    {
        return;
    }
    const auto& source = *unit.m_Source;
    const std::string& text = source.m_Text;
    auto isIdentStart = [](char c)
    {
        const unsigned char k_U = static_cast<unsigned char>(c);
        return (k_U >= 'a' && k_U <= 'z') || (k_U >= 'A' && k_U <= 'Z') || k_U == '_';
    };
    auto isIdentCont = [&](char c)
    {
        const unsigned char k_U = static_cast<unsigned char>(c);
        return isIdentStart(c) || (k_U >= '0' && k_U <= '9');
    };
    auto findFromRemovalSpan = [&](const Function& f) -> std::optional<Span>
    {
        if (f.m_BorrowFrom.empty() || f.m_Span.m_Start >= f.m_Span.m_End || f.m_Span.m_End > text.size())
        {
            return std::nullopt;
        }
        size_t limit = f.m_Span.m_End;
        if (f.m_Body && f.m_Body->m_Span.m_Start > f.m_Span.m_Start && f.m_Body->m_Span.m_Start <= f.m_Span.m_End)
        {
            limit = f.m_Body->m_Span.m_Start;
        }
        size_t pos = f.m_Span.m_Start;
        const auto k_SkipWsAndTrivia = [&]()
        {
            while (pos < limit)
            {
                const char k_Ch = text[pos];
                if (k_Ch == ' ' || k_Ch == '\t' || k_Ch == '\r' || k_Ch == '\n')
                {
                    ++pos;
                    continue;
                }
                if (pos + 1 < limit && k_Ch == '/' && text[pos + 1] == '/')
                {
                    pos += 2;
                    while (pos < limit && text[pos] != '\n')
                    {
                        ++pos;
                    }
                    continue;
                }
                if (pos + 1 < limit && k_Ch == '/' && text[pos + 1] == '*')
                {
                    pos += 2;
                    while (pos + 1 < limit && (text[pos] != '*' || text[pos + 1] != '/'))
                    {
                        ++pos;
                    }
                    pos = (pos + 1 < limit) ? (pos + 2) : limit;
                    continue;
                }
                break;
            }
        };
        const auto k_SkipStringOrChar = [&](char quote)
        {
            ++pos;
            while (pos < limit)
            {
                if (text[pos] == '\\' && pos + 1 < limit)
                {
                    pos += 2;
                    continue;
                }
                if (text[pos] == quote)
                {
                    ++pos;
                    break;
                }
                ++pos;
            }
        };

        // Locate `fn` at depth 0, then advance past its parameter list `(...)`.
        size_t depth = 0;
        bool seenFn = false;
        bool inParams = false;
        bool afterParams = false;
        while (pos < limit)
        {
            k_SkipWsAndTrivia();
            if (pos >= limit)
            {
                break;
            }
            const char k_C = text[pos];
            if (k_C == '"' || k_C == '\'')
            {
                k_SkipStringOrChar(k_C);
                continue;
            }
            if (k_C == '(' || k_C == '[' || k_C == '{')
            {
                if (seenFn && !inParams && !afterParams && depth == 0 && k_C == '(')
                {
                    inParams = true;
                }
                ++depth;
                ++pos;
                continue;
            }
            if (k_C == ')' || k_C == ']' || k_C == '}')
            {
                if (depth > 0)
                {
                    --depth;
                    if (inParams && depth == 0 && k_C == ')')
                    {
                        inParams = false;
                        afterParams = true;
                        ++pos;
                        break;
                    }
                }
                ++pos;
                continue;
            }
            if (isIdentStart(k_C))
            {
                const size_t k_Start = pos;
                while (pos < limit && isIdentCont(text[pos]))
                {
                    ++pos;
                }
                if (!seenFn && depth == 0 && text.compare(k_Start, pos - k_Start, "fn") == 0)
                {
                    seenFn = true;
                }
                continue;
            }
            ++pos;
        }
        if (!afterParams)
        {
            return std::nullopt;
        }

        // Between `)` and `{`/`;`, find the top-level `from <borrow_from>` clause.
        depth = 0;
        std::optional<Span> found;
        while (pos < limit)
        {
            k_SkipWsAndTrivia();
            if (pos >= limit)
            {
                break;
            }
            const char k_C = text[pos];
            if (k_C == '"' || k_C == '\'')
            {
                k_SkipStringOrChar(k_C);
                continue;
            }
            if (k_C == '(' || k_C == '[' || k_C == '{')
            {
                ++depth;
                ++pos;
                continue;
            }
            if (k_C == ')' || k_C == ']' || k_C == '}')
            {
                if (depth > 0)
                {
                    --depth;
                }
                ++pos;
                continue;
            }
            if (!isIdentStart(k_C))
            {
                ++pos;
                continue;
            }
            const size_t k_KwStart = pos;
            while (pos < limit && isIdentCont(text[pos]))
            {
                ++pos;
            }
            if (depth == 0 && text.compare(k_KwStart, pos - k_KwStart, "from") == 0)
            {
                const size_t k_Saved = pos;
                k_SkipWsAndTrivia();
                if (pos < limit && isIdentStart(text[pos]))
                {
                    const size_t k_IdStart = pos;
                    while (pos < limit && isIdentCont(text[pos]))
                    {
                        ++pos;
                    }
                    if (text.compare(k_IdStart, pos - k_IdStart, f.m_BorrowFrom) == 0)
                    {
                        bool allMatched = true;
                        for (const auto& extraName : f.m_BorrowFromMore)
                        {
                            k_SkipWsAndTrivia();
                            if (pos >= limit || text[pos] != ',')
                            {
                                allMatched = false;
                                break;
                            }
                            ++pos;
                            k_SkipWsAndTrivia();
                            if (pos >= limit || !isIdentStart(text[pos]))
                            {
                                allMatched = false;
                                break;
                            }
                            const size_t k_ExtraStart = pos;
                            while (pos < limit && isIdentCont(text[pos]))
                            {
                                ++pos;
                            }
                            if (text.compare(k_ExtraStart, pos - k_ExtraStart, extraName) != 0)
                            {
                                allMatched = false;
                                break;
                            }
                        }
                        if (allMatched)
                        {
                            size_t rmStart = k_KwStart;
                            while (rmStart > f.m_Span.m_Start &&
                                   (text[rmStart - 1] == ' ' || text[rmStart - 1] == '\t'))
                            {
                                --rmStart;
                            }
                            found = Span{rmStart, pos};
                            continue;
                        }
                    }
                }
                pos = k_Saved;
            }
        }
        return found;
    };

    std::vector<std::pair<size_t, size_t>> seenSpans;
    const auto k_CheckFn = [&](const Function& f)
    {
        if (f.m_Poisoned || f.m_Placeholder || f.m_Instance || f.m_AsyncBody != nullptr || f.m_DefaultBodyTemplate ||
            f.m_DefaultTemplate != nullptr || f.m_DynInterface != nullptr || !f.m_DestructorTarget.empty() ||
            f.m_BorrowFrom.empty() || !f.m_BorrowFromFields.empty() || !f.m_Result.ContainsBorrow())
        {
            return;
        }
        if (std::ranges::any_of(f.m_BorrowFromMore,
                                [](const std::string& name)
                                {
                                    return name.find('.') != std::string::npos;
                                }))
        {
            return;
        }
        std::vector<std::string> explicitNames;
        explicitNames.reserve(1 + f.m_BorrowFromMore.size());
        explicitNames.push_back(f.m_BorrowFrom);
        explicitNames.insert(explicitNames.end(), f.m_BorrowFromMore.begin(), f.m_BorrowFromMore.end());

        const bool k_HasBorrowedSelf = f.m_Receiver && !f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self" &&
                                       f.m_Parameters[0].m_Type.ContainsBorrow();
        bool redundant = false;
        if (k_HasBorrowedSelf)
        {
            redundant = explicitNames.size() == 1 && explicitNames[0] == "self" &&
                        (!f.m_BorrowSource || *f.m_BorrowSource == 0);
        }
        else
        {
            std::vector<size_t> borrowedIndices;
            for (size_t idx = 0; idx < f.m_Parameters.size(); ++idx)
            {
                if (f.m_Parameters[idx].m_Type.ContainsBorrow())
                {
                    borrowedIndices.push_back(idx);
                }
            }
            if (explicitNames.size() == 1)
            {
                redundant = (borrowedIndices.size() == 1) &&
                            f.m_Parameters[borrowedIndices[0]].m_Name == f.m_BorrowFrom &&
                            (!f.m_BorrowSource || *f.m_BorrowSource == borrowedIndices[0]);
            }
            else if (!borrowedIndices.empty() && explicitNames.size() == borrowedIndices.size())
            {
                // L-OWN.7 union default: multi-input `from a, b, ...` is redundant when the
                // explicit parameter set equals all borrowed inputs of `f`.
                const std::set<size_t> k_ExpectedSet(borrowedIndices.begin(), borrowedIndices.end());
                std::set<size_t> explicitSet;
                bool allMatched = true;
                for (const auto& name : explicitNames)
                {
                    bool matched = false;
                    for (const size_t k_Bi : borrowedIndices)
                    {
                        if (f.m_Parameters[k_Bi].m_Name == name)
                        {
                            explicitSet.insert(k_Bi);
                            matched = true;
                            break;
                        }
                    }
                    if (!matched)
                    {
                        allMatched = false;
                        break;
                    }
                }
                redundant = allMatched && explicitSet == k_ExpectedSet;
            }
        }
        if (!redundant)
        {
            return;
        }
        const auto k_Rm = findFromRemovalSpan(f);
        if (!k_Rm || k_Rm->m_Start >= k_Rm->m_End)
        {
            return;
        }
        const auto k_Key = std::pair<size_t, size_t>{k_Rm->m_Start, k_Rm->m_End};
        if (std::find(seenSpans.begin(), seenSpans.end(), k_Key) != seenSpans.end())
        {
            return;
        }
        seenSpans.push_back(k_Key);

        std::string clause = f.m_BorrowFrom;
        for (const auto& extra : f.m_BorrowFromMore)
        {
            clause += ", ";
            clause += extra;
        }

        Diagnostic d;
        d.m_Code = DiagnosticRules::k_BorrowRedundantFrom.m_Code;
        d.m_Message = "redundant `from " + clause + "` matches the default borrowed source";
        d.m_Span = *k_Rm;
        d.m_Location = source.Locate(d.m_Span);
        d.m_Fix = std::string{};
        auto& facts = d.m_Facts.emplace();
        facts.m_Kind = DiagnosticRules::k_BorrowRedundantFrom.m_Kind;
        facts.m_Rule = DiagnosticRules::k_BorrowRedundantFrom.m_Name;
        facts.m_Operation = "declare-source";
        facts.m_Place = clause;
        facts.m_Notes.push_back(
            "Remove `from " + clause + "`; this borrowed result already defaults to " +
            (f.m_BorrowFromMore.empty() ? ("`" + clause + "`") : std::string("the union of all borrowed inputs")) +
            ".");
        out.push_back(std::move(d));
    };

    for (const auto& f : unit.m_Module.m_Functions)
    {
        k_CheckFn(f);
    }
    for (const auto& iface : unit.m_Module.m_Interfaces)
    {
        if (!iface.m_Poisoned && !iface.m_Placeholder)
        {
            for (const auto& req : iface.m_Requirements)
            {
                k_CheckFn(req);
            }
        }
    }
}

void CheckDerefShadowUnit(const Program& program, const Unit& unit,
                          const std::unordered_set<const Function*>& conformanceFns, std::vector<Diagnostic>& out)
{
    const Interface* derefIface = program.LangInterface(LangItem::Deref);
    const Interface* derefMutIface = program.LangInterface(LangItem::DerefMut);
    if (!derefIface && !derefMutIface)
    {
        return;
    }
    const Source& source = *unit.m_Source;
    const auto k_ResolveTarget = [&](const std::string& key) -> std::optional<Type>
    {
        for (const Interface* iface : {derefIface, derefMutIface})
        {
            if (!iface)
            {
                continue;
            }
            if (const auto k_It = program.m_AssociatedTypes.find({iface, key}); k_It != program.m_AssociatedTypes.end())
            {
                if (const auto k_Tit = k_It->second.find("Target"); k_Tit != k_It->second.end())
                {
                    return k_Tit->second;
                }
            }
        }
        return std::nullopt;
    };
    const auto k_CollectTargetMembers = [&](const Structure& ownerSt, const Type& rootTarget)
    {
        std::unordered_map<std::string, std::string> members;
        std::unordered_set<std::string> visited;
        const auto k_AddInterfaceSurface = [&](const Interface* rootIface)
        {
            if (!rootIface)
            {
                return;
            }
            if (!rootIface->m_EffectiveSlots.empty())
            {
                for (const auto& slot : rootIface->m_EffectiveSlots)
                {
                    if (slot.m_Interface && slot.m_RequirementIndex < slot.m_Interface->m_Requirements.size())
                    {
                        members.try_emplace(slot.m_Interface->m_Requirements[slot.m_RequirementIndex].m_Name,
                                            slot.m_Interface->m_Name);
                    }
                }
                return;
            }
            std::vector<const Interface*> queue{rootIface};
            std::unordered_set<const Interface*> seen{rootIface};
            for (size_t q = 0; q < queue.size(); ++q)
            {
                const Interface* iface = queue[q];
                for (const auto& req : iface->m_Requirements)
                {
                    members.try_emplace(req.m_Name, iface->m_Name);
                }
                for (const auto& parent : iface->m_Parents)
                {
                    if (parent.m_Resolved && seen.insert(parent.m_Resolved).second)
                    {
                        queue.push_back(parent.m_Resolved);
                    }
                }
            }
        };
        std::function<std::string(const Type&, const std::vector<Type>*)> typeKey;
        typeKey = [&](const Type& t, const std::vector<Type>* overrideArgs) -> std::string
        {
            std::string key = std::to_string(static_cast<unsigned>(t.m_Form)) + ':';
            key += t.m_Name.Str();
            if (overrideArgs && !overrideArgs->empty())
            {
                key += '<';
                for (size_t i = 0; i < overrideArgs->size(); ++i)
                {
                    if (i > 0)
                    {
                        key += ',';
                    }
                    key += typeKey((*overrideArgs)[i], nullptr);
                }
                key += '>';
                return key;
            }
            if (t.m_Args && !t.m_Args->empty())
            {
                key += '<';
                for (size_t i = 0; i < t.m_Args->size(); ++i)
                {
                    if (i > 0)
                    {
                        key += ',';
                    }
                    key += typeKey((*t.m_Args)[i].m_Type, nullptr);
                }
                key += '>';
                return key;
            }
            if (t.m_Form == Type::Form::Named && program.m_Structures)
            {
                if (const auto k_Sit = program.m_Structures->find(t.m_Name); k_Sit != program.m_Structures->end() &&
                                                                             k_Sit->second->m_InstanceOf &&
                                                                             !k_Sit->second->m_InstanceArgs.empty())
                {
                    key = std::to_string(static_cast<unsigned>(t.m_Form)) + ':' + k_Sit->second->m_InstanceOf->m_Name;
                    key += '<';
                    for (size_t i = 0; i < k_Sit->second->m_InstanceArgs.size(); ++i)
                    {
                        if (i > 0)
                        {
                            key += ',';
                        }
                        key += typeKey(k_Sit->second->m_InstanceArgs[i], nullptr);
                    }
                    key += '>';
                    return key;
                }
            }
            if (t.m_Element)
            {
                key += '[' + typeKey(*t.m_Element, nullptr) + ']';
            }
            if (t.m_Error)
            {
                key += '!' + typeKey(*t.m_Error, nullptr);
            }
            if (t.m_Params && !t.m_Params->empty())
            {
                key += '(';
                for (size_t i = 0; i < t.m_Params->size(); ++i)
                {
                    if (i > 0)
                    {
                        key += ',';
                    }
                    key += typeKey((*t.m_Params)[i], nullptr);
                }
                key += ')';
            }
            return key;
        };
        std::function<Type(const Type&, const std::unordered_map<std::string, Type>&)> substType;
        substType = [&](const Type& t, const std::unordered_map<std::string, Type>& env) -> Type
        {
            if (env.empty())
            {
                return t;
            }
            if (t.m_Form == Type::Form::Parameter)
            {
                if (const auto k_It = env.find(t.m_Name.Str()); k_It != env.end())
                {
                    return k_It->second;
                }
                return t;
            }
            Type out = t;
            if (t.m_Element)
            {
                out.m_Element = std::make_shared<Type>(substType(*t.m_Element, env));
            }
            if (t.m_Error)
            {
                out.m_Error = std::make_shared<Type>(substType(*t.m_Error, env));
            }
            if (t.m_Params)
            {
                auto params = std::make_shared<std::vector<Type>>();
                params->reserve(t.m_Params->size());
                for (const auto& p : *t.m_Params)
                {
                    params->push_back(substType(p, env));
                }
                out.m_Params = std::move(params);
            }
            if (t.m_Args)
            {
                auto args = std::make_shared<TypeArguments>();
                args->reserve(t.m_Args->size());
                for (const auto& a : *t.m_Args)
                {
                    TypeArgument copy = a;
                    copy.m_Type = substType(a.m_Type, env);
                    args->push_back(std::move(copy));
                }
                out.m_Args = std::move(args);
            }
            else if (t.m_Form == Type::Form::Named && program.m_Structures)
            {
                if (const auto k_Sit = program.m_Structures->find(t.m_Name);
                    k_Sit != program.m_Structures->end() && k_Sit->second->m_InstanceOf)
                {
                    auto args = std::make_shared<TypeArguments>();
                    args->reserve(k_Sit->second->m_InstanceArgs.size());
                    bool changed = false;
                    for (const auto& arg : k_Sit->second->m_InstanceArgs)
                    {
                        Type mapped = substType(arg, env);
                        if (typeKey(mapped, nullptr) != typeKey(arg, nullptr))
                        {
                            changed = true;
                        }
                        TypeArgument entry;
                        entry.m_Type = std::move(mapped);
                        args->push_back(std::move(entry));
                    }
                    if (changed)
                    {
                        out.m_Args = std::move(args);
                    }
                }
            }
            return out;
        };
        Type cur = rootTarget;
        std::vector<Type> curArgs;
        bool argsOverridden = false;
        for (size_t hop = 0; hop < 8; ++hop)
        {
            while (cur.Reference() || cur.m_Form == Type::Form::Owner)
            {
                cur = *cur.m_Element;
            }
            if (cur.m_Form == Type::Form::Parameter)
            {
                for (const auto& gp : ownerSt.m_Generics)
                {
                    if (gp.m_Name == cur.m_Name.Str())
                    {
                        for (const auto& [k_Unused, k_Iface] : gp.m_Interfaces)
                        {
                            k_AddInterfaceSurface(k_Iface);
                        }
                    }
                }
                break;
            }
            if (cur.m_Form != Type::Form::Named || !program.m_Structures)
            {
                break;
            }
            const auto k_Sit = program.m_Structures->find(cur.m_Name);
            if (k_Sit == program.m_Structures->end())
            {
                break;
            }
            const Structure* st = k_Sit->second;
            const Structure* baseSt = st->m_InstanceOf ? st->m_InstanceOf : st;
            std::vector<Type> stepArgs;
            if (!curArgs.empty())
            {
                stepArgs = curArgs;
            }
            else if (cur.m_Args && !cur.m_Args->empty())
            {
                stepArgs.reserve(cur.m_Args->size());
                for (const auto& arg : *cur.m_Args)
                {
                    stepArgs.push_back(arg.m_Type);
                }
            }
            else if (st->m_InstanceOf)
            {
                stepArgs = st->m_InstanceArgs;
            }
            const std::string k_StepKey = baseSt->m_Name + (stepArgs.empty() ? std::string{} : typeKey(cur, &stepArgs));
            if (!visited.insert(k_StepKey).second)
            {
                break;
            }
            for (const auto& f : st->m_Fields)
            {
                members.try_emplace(f.m_Name, baseSt->m_Name);
            }
            const std::string k_Prefix = baseSt->m_Name + '.';
            for (const auto& u : program.m_Units)
            {
                if (!u || u->m_Module.m_Name != baseSt->m_ModuleName)
                {
                    continue;
                }
                for (const auto& fn : u->m_Module.m_Functions)
                {
                    if (fn.m_Receiver && fn.m_Name.starts_with(k_Prefix) && !fn.m_ConformanceQualifier &&
                        !conformanceFns.contains(&fn))
                    {
                        members.try_emplace(fn.m_Name.substr(k_Prefix.size()), baseSt->m_Name);
                    }
                }
            }
            for (const auto* table : {argsOverridden ? nullptr : st->m_InterfaceMethods.get(),
                                      (baseSt != st || argsOverridden) ? baseSt->m_InterfaceMethods.get() : nullptr})
            {
                if (table)
                {
                    for (const auto& [k_Mname, k_Unused] : *table)
                    {
                        members.try_emplace(k_Mname, baseSt->m_Name);
                    }
                }
            }
            std::optional<Type> nextOpt;
            if (!argsOverridden)
            {
                nextOpt = k_ResolveTarget(st->m_Type.m_Name.Str());
            }
            if (!nextOpt && (baseSt != st || argsOverridden))
            {
                nextOpt = k_ResolveTarget(baseSt->m_Type.m_Name.Str());
            }
            if (!nextOpt)
            {
                break;
            }
            std::unordered_map<std::string, Type> stepEnv;
            for (size_t i = 0; i < baseSt->m_Generics.size() && i < stepArgs.size(); ++i)
            {
                stepEnv.emplace(baseSt->m_Generics[i].m_Name, stepArgs[i]);
            }
            Type nextType = substType(*nextOpt, stepEnv);
            Type probe = nextType;
            while (probe.Reference() || probe.m_Form == Type::Form::Owner)
            {
                probe = *probe.m_Element;
            }
            curArgs.clear();
            argsOverridden = false;
            if (probe.m_Form == Type::Form::Named)
            {
                if (probe.m_Args && !probe.m_Args->empty())
                {
                    curArgs.reserve(probe.m_Args->size());
                    for (const auto& arg : *probe.m_Args)
                    {
                        curArgs.push_back(arg.m_Type);
                    }
                    argsOverridden = true;
                }
                else if (const auto k_Nit = program.m_Structures->find(probe.m_Name);
                         k_Nit != program.m_Structures->end() && k_Nit->second->m_InstanceOf)
                {
                    bool changed = false;
                    std::vector<Type> mappedArgs;
                    mappedArgs.reserve(k_Nit->second->m_InstanceArgs.size());
                    for (const auto& arg : k_Nit->second->m_InstanceArgs)
                    {
                        Type mapped = substType(arg, stepEnv);
                        if (typeKey(mapped, nullptr) != typeKey(arg, nullptr))
                        {
                            changed = true;
                        }
                        mappedArgs.push_back(std::move(mapped));
                    }
                    if (changed)
                    {
                        curArgs = std::move(mappedArgs);
                        argsOverridden = true;
                    }
                }
            }
            cur = std::move(nextType);
        }
        return members;
    };
    const auto k_EmitShadow = [&](Span span, const std::string& outerName, const std::string& memberName,
                                  const std::string& targetName, bool isMethod)
    {
        Diagnostic d;
        d.m_Code = DiagnosticRules::k_ShadowDerefMember.m_Code;
        d.m_Message = std::string(isMethod ? "method `" : "field `") + outerName + '.' + memberName + "` shadows `" +
                      targetName + '.' + memberName + "` through deref; the outer member wins";
        d.m_Span = span;
        d.m_Location = source.Locate(span);
        auto& facts = d.m_Facts.emplace();
        facts.m_Kind = DiagnosticRules::k_ShadowDerefMember.m_Kind;
        facts.m_Rule = DiagnosticRules::k_ShadowDerefMember.m_Name;
        facts.m_Operation = isMethod ? "declare-method" : "declare-field";
        facts.m_Place = outerName + '.' + memberName;
        facts.m_Notes.emplace_back("Rename the outer member if forwarding through deref was intended.");
        out.push_back(std::move(d));
    };
    for (const auto& st : unit.m_Module.m_Structures)
    {
        if (st.m_Poisoned || st.m_Closure || st.m_Tuple || st.m_InstanceOf)
        {
            continue;
        }
        const auto k_TargetOpt = k_ResolveTarget(st.m_Type.m_Name.Str());
        if (!k_TargetOpt)
        {
            continue;
        }
        const auto k_TargetMembers = k_CollectTargetMembers(st, *k_TargetOpt);
        if (k_TargetMembers.empty())
        {
            continue;
        }
        for (const auto& f : st.m_Fields)
        {
            if (const auto k_Hit = k_TargetMembers.find(f.m_Name); k_Hit != k_TargetMembers.end())
            {
                k_EmitShadow(f.m_Span, st.m_Name, f.m_Name, k_Hit->second, false);
            }
        }
        const std::string k_Prefix = st.m_Name + '.';
        for (const auto& f : unit.m_Module.m_Functions)
        {
            if (!f.m_Receiver || !f.m_Name.starts_with(k_Prefix) || f.m_Poisoned ||
                f.m_ConformanceStatement.has_value() || f.m_ConformanceQualifier.HasValue() ||
                !f.m_AlsoImplements.empty() || conformanceFns.contains(&f))
            {
                continue;
            }
            const std::string k_Mname = f.m_Name.substr(k_Prefix.size());
            if (const auto k_Hit = k_TargetMembers.find(k_Mname); k_Hit != k_TargetMembers.end())
            {
                k_EmitShadow(FindDeclNameSpan(source, f.m_Span, f.m_Name, "fn"), st.m_Name, k_Mname, k_Hit->second,
                             true);
            }
        }
    }
}

} // namespace Agni
