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

#include <algorithm>
#include <cstddef>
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

auto MarkerRemovalSpan(std::string_view text, const ConformanceDecl& decl) -> Span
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
    size_t after = decl.m_Span.m_End;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\t'))
    {
        ++after;
    }
    if (after < text.size() && text[after] == ',')
    {
        ++after;
        while (after < text.size() && (text[after] == ' ' || text[after] == '\t'))
        {
            ++after;
        }
        return {decl.m_Span.m_Start, after};
    }
    size_t before = decl.m_Span.m_Start;
    while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t'))
    {
        --before;
    }
    if (before > 0 && text[before - 1] == ',')
    {
        --before;
        while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t'))
        {
            --before;
        }
        return {before, decl.m_Span.m_End};
    }
    if (before >= 4 && text.substr(before - 4, 4) == "impl" && (before == 4 || !WordByte(text[before - 5])))
    {
        size_t start = before - 4;
        if (start > 0 && (text[start - 1] == ' ' || text[start - 1] == '\t'))
        {
            --start;
        }
        return {start, decl.m_Span.m_End};
    }
    return decl.m_Span;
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
        if (decl.m_Owner && !decl.m_Statement)
        {
            if (decl.m_OwnerEnumeration && *decl.m_Owner < module.m_Enumerations.size())
            {
                redundant = MarkerOverrideIsRedundant(module.m_Enumerations[*decl.m_Owner], k_Prop);
            }
            else if (!decl.m_OwnerEnumeration && *decl.m_Owner < module.m_Structures.size())
            {
                redundant = MarkerOverrideIsRedundant(module.m_Structures[*decl.m_Owner], k_Prop);
            }
        }
        else
        {
            for (const auto& s : module.m_Structures)
            {
                if (s.m_Name == k_Target)
                {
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
        const Span k_FixSpan = MarkerRemovalSpan(text, decl);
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
        Type cur = rootTarget;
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
                            if (k_Iface)
                            {
                                for (const auto& req : k_Iface->m_Requirements)
                                {
                                    members.try_emplace(req.m_Name, k_Iface->m_Name);
                                }
                            }
                        }
                    }
                }
                break;
            }
            if (cur.m_Form != Type::Form::Named || !visited.insert(cur.m_Name.Str()).second)
            {
                break;
            }
            if (program.m_Structures)
            {
                if (const auto k_Sit = program.m_Structures->find(cur.m_Name); k_Sit != program.m_Structures->end())
                {
                    const Structure* st = k_Sit->second;
                    const Structure* baseSt = st->m_InstanceOf ? st->m_InstanceOf : st;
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
                    for (const auto* table :
                         {st->m_InterfaceMethods.get(), baseSt != st ? baseSt->m_InterfaceMethods.get() : nullptr})
                    {
                        if (table)
                        {
                            for (const auto& [k_Mname, k_Unused] : *table)
                            {
                                members.try_emplace(k_Mname, baseSt->m_Name);
                            }
                        }
                    }
                    const auto k_Next = k_ResolveTarget(baseSt->m_Type.m_Name.Str());
                    if (!k_Next)
                    {
                        break;
                    }
                    cur = *k_Next;
                    continue;
                }
            }
            break;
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
