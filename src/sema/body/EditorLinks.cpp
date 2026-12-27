#include "sema/body/EditorLinks.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/DeclarationOwner.hpp"
#include "sema/body/References.hpp"
#include "sema/body/Symbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/types/Aliases.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni
{

void EditorLinks::RecordRequirement(const Function* method, const Unit* owner, const Function* requirement)
{
    m_BoundRequirements[method] = {owner, requirement};
}
void EditorLinks::RecordSyntheticCall(const Expr* call)
{
    if (call)
    {
        m_SyntheticDerefCalls.insert(call->NodeId());
    }
}
void EditorLinks::RecordDeref(const Expr& deref, const Expr* callPtr, const Type& base)
{
    m_DerefHopsByNode[deref.NodeId()] = {
        callPtr,
        callPtr ? callPtr->NodeId() : 0,
        m_Program.LangInterface(LangItem::Deref),
        m_Program.LangInterface(LangItem::DerefMut),
        base,
        deref.m_Type,
    };
}
auto EditorLinks::FormatDerefNote(const std::vector<DerefHop>& hops) const -> std::string
{
    if (hops.empty())
    {
        return {};
    }
    std::string note = "Via deref: `" + DisplayDiagnosticType(m_Program, hops.front().m_From) + "`";
    for (const auto& hop : hops)
    {
        const bool k_IsMut = hop.m_Call && hop.m_Call->m_Text == "deref_mut";
        const Interface* iface = k_IsMut && hop.m_WriteIface ? hop.m_WriteIface : hop.m_ReadIface;
        note += " -> `";
        if (iface)
        {
            note += iface->m_Name;
            note += "::";
        }
        note += hop.m_Call ? hop.m_Call->m_Text : std::string("deref");
        note += "` -> `";
        note += DisplayDiagnosticType(m_Program, hop.m_To);
        note += '`';
    }
    return note;
}

void EditorLinks::RefreshDerefNotes(const Expr* call)
{
    if (!m_Program.m_Resolutions || !call)
    {
        return;
    }
    const auto k_Found = m_DerefTracesByCall.find(call->NodeId());
    if (k_Found == m_DerefTracesByCall.end())
    {
        return;
    }
    for (const auto& trace : k_Found->second)
    {
        if (trace.m_RefIndex < m_Program.m_Resolutions->m_References.size())
        {
            m_Program.m_Resolutions->m_References[trace.m_RefIndex].m_DerefNote = FormatDerefNote(trace.m_Hops);
        }
    }
}

void EditorLinks::AttachDerefTrace(std::optional<size_t> refIndex, const Expr* receiverExpr)
{
    if (!refIndex || !receiverExpr || m_DerefHopsByNode.empty())
    {
        return;
    }
    std::vector<DerefHop> hops;
    for (const Expr* cur = receiverExpr; cur; cur = cur->m_Args.empty() ? nullptr : cur->m_Args[0].Get())
    {
        if (const auto k_It = m_DerefHopsByNode.find(cur->NodeId()); k_It != m_DerefHopsByNode.end())
        {
            hops.push_back(k_It->second);
        }
    }
    if (hops.empty())
    {
        return;
    }
    std::reverse(hops.begin(), hops.end());
    m_Program.m_Resolutions->m_References[*refIndex].m_DerefNote = FormatDerefNote(hops);
    for (const auto& hop : hops)
    {
        if (hop.m_CallId != 0)
        {
            m_DerefTracesByCall[hop.m_CallId].push_back({*refIndex, hops});
        }
    }
}
namespace
{
auto PathParts(const std::string& name) -> std::vector<std::string>
{
    std::vector<std::string> parts;
    size_t start = name.starts_with('.') ? 1 : 0;
    while (start <= name.size())
    {
        const auto k_Dot = name.find('.', start);
        parts.push_back(name.substr(start, k_Dot - start));
        if (k_Dot == std::string::npos)
        {
            break;
        }
        start = k_Dot + 1;
    }
    return parts;
}
} // namespace
auto EditorLinks::IndexNominal(const std::string& name) -> std::optional<SymbolReference>
{
    const Module* target = &m_Unit.m_Module;
    auto member = name;
    if (auto selected = FindModuleMember(m_Program, m_Unit, name))
    {
        target = selected->first;
        member = selected->second;
    }
    else if (name.find('.') != std::string::npos)
    {
        return {};
    }
    if (const auto k_Alias = FindVisibleAlias(m_Program, m_Unit, name); k_Alias && k_Alias->m_Alias.m_Resolved)
    {
        return Describe(k_Alias->m_Owner, k_Alias->m_Alias);
    }
    const auto k_Key = target->m_Name + '.' + member;
    if (const auto k_Found = m_Program.m_Structures->find(k_Key); k_Found != m_Program.m_Structures->end())
    {
        if (const auto* owner = FindUnitByModule(m_Program, k_Found->second->m_ModuleName))
        {
            return Describe(*owner, *k_Found->second);
        }
    }
    if (const auto k_Found = m_Program.m_Enumerations->find(k_Key); k_Found != m_Program.m_Enumerations->end())
    {
        if (const auto* owner = FindUnitByModule(m_Program, k_Found->second->m_ModuleName))
        {
            return Describe(*owner, *k_Found->second);
        }
    }
    return {};
}
// Links every qualifier of `name` (modules, then types) and returns the
// identifier spans.
auto EditorLinks::IndexQualifiers(const std::string& name, Span span) -> std::vector<Span>
{
    auto segments = PathSpans(m_Source.m_Text, span.m_Start, span.m_End);
    const auto k_Parts = PathParts(name);
    if (segments.size() == k_Parts.size() + 1 &&
        m_Source.m_Text.compare(segments.front().m_Start, segments.front().m_End - segments.front().m_Start, "new") ==
            0)
    {
        segments.erase(segments.begin());
    }
    // The root of an expanded `local.field` path carries the whole path span;
    // keep its prefix.
    if (segments.size() > k_Parts.size())
    {
        const auto k_GapStart = segments[k_Parts.size() - 1].m_End;
        const auto k_Gap = m_Source.m_Text.substr(k_GapStart, segments[k_Parts.size()].m_Start - k_GapStart);
        if (k_Gap.find(':') == std::string::npos)
        {
            segments.resize(k_Parts.size());
        }
    }
    if (segments.size() != k_Parts.size())
    {
        return {};
    }
    for (size_t i = 0; i < k_Parts.size(); ++i)
    {
        const auto& segment = segments[i];
        // c-raw-mem-ed4: `Self.make(..)` in a method was rewritten to the owner
        // (D482); the `Self` segment links to it. A single-segment `Self { .. }`
        // literal never gets here (a lone `Self` segment is refused by the `i + 1
        // == parts.size()` rule below); it is linked outside IndexQualifiers.
        if ((segment.m_End - segment.m_Start != k_Parts[i].size() ||
             m_Source.m_Text.compare(segment.m_Start, segment.m_End - segment.m_Start, k_Parts[i]) != 0) &&
            (i + 1 == k_Parts.size() ||
             m_Source.m_Text.compare(segment.m_Start, segment.m_End - segment.m_Start, "Self") != 0))
        {
            return {};
        }
    }
    std::string prefix;
    for (size_t i = 0; i + 1 < k_Parts.size(); ++i)
    {
        prefix += (i ? "." : "") + k_Parts[i];
        if (m_Scopes.HasLocalRoot(prefix))
        {
            break;
        }
        if (const auto* target = ExactModule(m_Program, m_Unit, prefix))
        {
            if (const auto* owner = FindUnitByModule(m_Program, target->m_Name))
            {
                IndexLink(m_Program, m_Source, segments[i], DescribeModule(*owner));
            }
        }
        else if (auto nominal = IndexNominal(prefix))
        {
            IndexLink(m_Program, m_Source, segments[i], std::move(*nominal));
        }
    }
    return segments;
}
void EditorLinks::IndexName(const Expr& e)
{
    if (!m_Program.m_Resolutions)
    {
        return;
    }
    const auto k_Segments = IndexQualifiers(e.m_Text, e.m_Span);
    if (k_Segments.empty())
    {
        return;
    }
    if (e.m_Text.find('.') == std::string::npos)
    {
        for (auto scope = m_Scopes.ReverseBegin(); scope != m_Scopes.ReverseEnd(); ++scope)
        {
            if (const auto k_Found = scope->find(e.m_Text); k_Found != scope->end())
            {
                if (const auto* declared = m_Symbols.DeclarationFor(k_Found->second.m_Id))
                {
                    IndexLink(m_Program, m_Source, k_Segments.back(), *declared);
                }
                return;
            }
        }
    }
    if (auto selected = FindModuleMember(m_Program, m_Unit, e.m_Text))
    {
        for (const auto& constant : selected->first->m_Constants)
        {
            if (constant.m_Name == selected->second)
            {
                if (const auto* owner = FindDeclarationOwner(m_Program, constant))
                {
                    IndexLink(m_Program, m_Source, k_Segments.back(), Describe(*owner, constant));
                }
            }
        }
    }
}
void EditorLinks::IndexMember(const Expr& e, const Field& f)
{
    if (!m_Program.m_Resolutions || e.m_Args.empty())
    {
        return;
    }
    Span at = MemberAfter(m_Source.m_Text, e.m_Args[0]->m_Span.m_End);
    if (e.m_Args[0]->m_Span.m_Start == e.m_Span.m_Start && e.m_Args[0]->m_Span.m_End == e.m_Span.m_End)
    {
        // Expanded `local.field.field` path: every node shares the whole path span.
        size_t depth = 0;
        for (const Expr* node = &e; node; node = node->m_Args.empty() ? nullptr : node->m_Args[0].Get())
        {
            if (node->m_Kind == Expr::Kind::Member)
            {
                ++depth;
            }
            else if (node->m_Kind == Expr::Kind::Name)
            {
                break;
            }
        }
        const auto k_Segments = PathSpans(m_Source.m_Text, e.m_Span.m_Start, e.m_Span.m_End);
        at = depth < k_Segments.size() ? k_Segments[depth] : Span{};
    }
    const auto k_Found = m_Program.m_Structures->find(e.m_Args[0]->m_Type.m_Name);
    if (k_Found == m_Program.m_Structures->end())
    {
        return;
    }
    if (k_Found->second->m_Tuple)
    {
        if (e.m_Span.m_End >= e.m_Span.m_Start + f.m_Name.size())
        {
            const Span k_FieldSpan{e.m_Span.m_End - f.m_Name.size(), e.m_Span.m_End};
            if (m_Source.m_Text.compare(k_FieldSpan.m_Start, f.m_Name.size(), f.m_Name) == 0)
            {
                SymbolReference ref;
                ref.m_Kind = SymbolReference::Kind::Field;
                ref.m_Detail = DisplayDiagnosticType(m_Program, e.m_Args[0]->m_Type) + "." + f.m_Name + ": " +
                               DisplayDiagnosticType(m_Program, f.m_Type);
                IndexLink(m_Program, m_Source, k_FieldSpan, std::move(ref));
            }
        }
        return;
    }
    if (const auto* owner = FindUnitByModule(m_Program, k_Found->second->m_ModuleName))
    {
        AttachDerefTrace(IndexLink(m_Program, m_Source, at, Describe(*owner, *k_Found->second, f)), e.m_Args[0].Get());
    }
}
void EditorLinks::IndexCall(const Expr& e, const Function& f, bool instance)
{
    if (!m_Program.m_Resolutions || m_SyntheticDerefCalls.contains(e.NodeId()))
    {
        return;
    }
    if (const auto k_Bound = m_BoundRequirements.find(&f); k_Bound != m_BoundRequirements.end())
    {
        // A bound call links to the interface requirement (the LSP adds the impls);
        // a static `T.make(..)` / `T.I.make(..)` (R4-1 slice 3) on its last path
        // segment.
        const auto k_Segments = PathSpans(m_Source.m_Text, e.m_Span.m_Start, e.m_Span.m_End);
        const auto k_At = instance && !e.m_Args.empty() && e.m_Args[0]->m_Span.m_End < e.m_Span.m_End
                              ? MemberAfter(m_Source.m_Text, e.m_Args[0]->m_Span.m_End)
                          : k_Segments.empty() ? Span{}
                                               : k_Segments.back();
        AttachDerefTrace(
            IndexLink(m_Program, m_Source, k_At, Describe(*k_Bound->second.first, *k_Bound->second.second)),
            instance && !e.m_Args.empty() ? e.m_Args[0].Get() : nullptr);
        return;
    }
    const auto* owner = FindDeclarationOwner(m_Program, f);
    if (!owner)
    {
        for (const auto& cand : m_Program.m_Units)
        {
            for (const auto& sm : cand->m_Module.m_SynthesizedMethods)
            {
                if (sm.get() == &f)
                {
                    owner = cand.get();
                    break;
                }
            }
            if (owner)
            {
                break;
            }
        }
    }
    if (!owner)
    {
        return;
    }
    if (instance && !e.m_Args.empty() && e.m_Args[0]->m_Span.m_End < e.m_Span.m_End)
    {
        AttachDerefTrace(IndexLink(m_Program, m_Source, MemberAfter(m_Source.m_Text, e.m_Args[0]->m_Span.m_End),
                                   Describe(*owner, f)),
                         e.m_Args[0].Get());
        return;
    }
    const auto k_Segments =
        instance ? PathSpans(m_Source.m_Text, e.m_Span.m_Start, e.m_Span.m_End) : IndexQualifiers(e.m_Text, e.m_Span);
    if (!k_Segments.empty())
    {
        const auto k_RefIdx = IndexLink(m_Program, m_Source, k_Segments.back(), Describe(*owner, f));
        if (instance && !e.m_Args.empty())
        {
            AttachDerefTrace(k_RefIdx, e.m_Args[0].Get());
        }
    }
    else if (!instance && f.m_MethodType)
    {
        if (const auto k_At = OnTypeMember(e.m_Span, f.m_Name.substr(f.m_Name.rfind('.') + 1));
            k_At.m_End > k_At.m_Start)
        {
            IndexLink(m_Program, m_Source, k_At, Describe(*owner, f));
            IndexGenericTypePath(e);
        }
    }
}
// `m::Pair<u8>.make()`: path_spans stops at `<`, so IndexQualifiers never
// matched; link the module and type segments before the type args
// (c-raw-mem-ed2, `memory::Uninit<u32>.new()`).
void EditorLinks::IndexGenericTypePath(const Expr& e)
{
    const auto k_Segments = PathSpans(m_Source.m_Text, e.m_Span.m_Start, e.m_Span.m_End);
    const auto k_Parts = PathParts(e.m_Text);
    if (k_Segments.empty() || k_Segments.size() + 1 != k_Parts.size())
    {
        return;
    }
    std::string prefix;
    std::vector<std::string> names;
    for (size_t i = 0; i < k_Segments.size(); ++i)
    {
        const auto& segment = k_Segments[i];
        names.push_back(m_Source.m_Text.substr(segment.m_Start, segment.m_End - segment.m_Start));
        // c-raw-mem-ed4: `Twin<u8>.make()` was rewritten to the alias target
        // (D483); the type segment keeps its spelling, so it links to the alias.
        if (names.back() != k_Parts[i] && i + 1 != k_Segments.size())
        {
            return;
        }
    }
    for (size_t i = 0; i < k_Segments.size(); ++i)
    {
        prefix += (i ? "." : "") + names[i];
        if (m_Scopes.HasLocalRoot(prefix))
        {
            return;
        }
        if (const auto* target = ExactModule(m_Program, m_Unit, prefix))
        {
            if (const auto* owner = FindUnitByModule(m_Program, target->m_Name))
            {
                IndexLink(m_Program, m_Source, k_Segments[i], DescribeModule(*owner));
            }
        }
        else if (auto nominal = IndexNominal(prefix))
        {
            IndexLink(m_Program, m_Source, k_Segments[i], std::move(*nominal));
        }
    }
}
// `Pair<u8, u64>.make(..)` / `m::Pair<u8>.make(..)` (c5 slice 3): path_spans
// stops at `<`, so the method is the member right after the type args' closing
// `>` (c-generic-methods).
auto EditorLinks::OnTypeMember(Span span, const std::string& name) const -> Span
{
    const auto& text = m_Source.m_Text;
    const auto k_End = std::min(span.m_End, text.size());
    int depth = 0;
    for (size_t i = span.m_Start; i < k_End; ++i)
    {
        const char k_C = text[i];
        if (k_C == '<')
        {
            ++depth;
        }
        else if (k_C == '>' && depth > 0)
        {
            if (--depth != 0)
            {
                continue;
            }
            size_t at = i + 1;
            while (at < k_End && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n'))
            {
                ++at;
            }
            if (at >= k_End || text[at] != '.')
            {
                return {};
            }
            ++at;
            while (at < k_End && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n'))
            {
                ++at;
            }
            const auto k_Finish = at + name.size();
            const bool k_IdentAfter =
                k_Finish < k_End && (std::isalnum(static_cast<unsigned char>(text[k_Finish])) || text[k_Finish] == '_');
            if (k_Finish <= k_End && text.compare(at, name.size(), name) == 0 && !k_IdentAfter)
            {
                return {at, k_Finish};
            }
            return {};
        }
        else if (depth == 0 && (k_C == '(' || k_C == '{' || k_C == ';'))
        {
            return {};
        }
    }
    return {};
}
void EditorLinks::IndexInitializer(const Expr& e)
{
    if (!m_Program.m_Resolutions)
    {
        return;
    }
    const auto k_Found = m_Program.m_Structures->find(e.m_Type.m_Name);
    if (k_Found == m_Program.m_Structures->end())
    {
        return;
    }
    const auto* owner = FindUnitByModule(m_Program, k_Found->second->m_ModuleName);
    if (!owner)
    {
        return;
    }
    if (!e.m_Text.empty())
    {
        const auto k_Segments = IndexQualifiers(e.m_Text, e.m_Span);
        if (!k_Segments.empty())
        {
            // `P { .. }` with `type P = Point;` names the alias, as a type position
            // does.
            const auto k_Alias = FindVisibleAlias(m_Program, m_Unit, e.m_Text);
            auto target = k_Alias && k_Alias->m_Alias.m_Resolved ? Describe(k_Alias->m_Owner, k_Alias->m_Alias)
                                                                 : Describe(*owner, *k_Found->second);
            // c-c5g-ed (D485, D-C101): a bare generic literal `Pair { a: 1 as u8, b:
            // 2 }` hovers the instance its fields inferred (`struct Pair<u8, i32>`),
            // built from the instance's own args (c-unsafe-ed: nested
            // `Pair<Holder<u8>, i32>` too).
            const auto& args = k_Found->second->m_InstanceArgs;
            if (!k_Alias && k_Found->second->m_InstanceOf && !args.empty() && e.m_Text.find('<') == std::string::npos &&
                target.m_Detail.find('<') == std::string::npos)
            {
                std::string shown = "<";
                for (size_t i = 0; i < args.size(); ++i)
                {
                    shown += (i ? ", " : "") + DisplayDiagnosticType(m_Program, args[i]);
                }
                target.m_Detail += shown + '>';
            }
            IndexLink(m_Program, m_Source, k_Segments.back(), std::move(target));
        }
    }
    for (size_t i = 0; i < e.m_Args.size() && i < e.m_FieldNames.size(); ++i)
    {
        const auto k_At = IdentifierBefore(m_Source.m_Text, e.m_Args[i]->m_Span.m_Start, ':');
        for (const auto& field : k_Found->second->m_Fields)
        {
            if (field.m_Name == e.m_FieldNames[i] && k_At.m_End - k_At.m_Start == field.m_Name.size() &&
                m_Source.m_Text.compare(k_At.m_Start, k_At.m_End - k_At.m_Start, field.m_Name) == 0)
            {
                IndexLink(m_Program, m_Source, k_At, Describe(*owner, *k_Found->second, field));
            }
        }
    }
}
void EditorLinks::IndexVariant(const std::string& text, Span span, const Enumeration& enumeration, size_t variant)
{
    if (!m_Program.m_Resolutions || enumeration.m_Type.m_Form == Type::Form::Result)
    {
        return;
    }
    const auto* owner = FindUnitByModule(m_Program, enumeration.m_ModuleName);
    const auto k_Segments = IndexQualifiers(text, span);
    if (owner && !k_Segments.empty())
    {
        IndexLink(m_Program, m_Source, k_Segments.back(), Describe(*owner, enumeration, variant));
    }
}

} // namespace Agni
