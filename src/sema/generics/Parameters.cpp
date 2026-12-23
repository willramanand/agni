#include "sema/generics/Parameters.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{
auto TypeMentionsParameter(const Type& t) -> bool
{
    // RF2.d.6 (F-035): `ArenaList<&Fn(&mut Pass<T>)>` is parametric through the
    // Fn leaf's params, so a generic body's clone substitutes it.
    return t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric) ||
           (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr) ||
           (t.m_Element && TypeMentionsParameter(*t.m_Element)) || (t.m_Error && TypeMentionsParameter(*t.m_Error)) ||
           ((t.SignatureLeaf() || t.IsTupleType()) && std::ranges::any_of(*t.m_Params,
                                                                          [](const Type& p)
                                                                          {
                                                                              return TypeMentionsParameter(p);
                                                                          }));
}

namespace
{
// Functions additionally reject names that would mask a module alias.
// Validate parameters in declaration order so the first failure is stable.
void ValidateParameter(const Unit& unit, const GenericParam& p, std::set<std::string>& names, bool function)
{
    auto& source = *unit.m_Source;
    if (p.m_ConstType &&
        (p.m_ConstType->m_Form != Type::Form::Named || p.m_ConstType->m_Args || !p.m_ConstType->Integer()))
    {
        RecordThreadStop(source, "E0102",
                         "const parameter '" + p.m_Name + "' needs an integer type (`const " + p.m_Name + ": usize`)",
                         p.m_Span);
        return;
    }
    if (!names.insert(p.m_Name).second)
    {
        RecordThreadStop(source, "E0101", "duplicate type parameter '" + p.m_Name + "'", p.m_Span);
        return;
    }
    if (function && unit.m_Imports.contains(p.m_Name))
    {
        std::string message = "type parameter '";
        message.append(p.m_Name).append("' is named like the module alias '");
        message.append(p.m_Name).append("'; rename one");
        RecordThreadStop(source, "E0101", std::move(message), p.m_Span);
        return;
    }
    const Type k_Probe{p.m_Name};
    if (k_Probe.Bits() || p.m_Name == "void" || p.m_Name == "Self")
    {
        RecordThreadStop(source, "E0102", "type parameter '" + p.m_Name + "' shadows a builtin type", p.m_Span);
        return;
    }
}
} // namespace

// A parameter's spelling alone cannot distinguish two methods' V (only one may
// be Copy). A package-qualified module and source position survive hydration
// and root rechecking.
auto ScopedParameter(const Unit& unit, Span site, const std::string& name) -> Type
{
    Type t{name};
    t.m_Form = Type::Form::Parameter;
    t.m_ParameterScope = unit.m_Module.m_Name + ':' + std::to_string(site.m_Start);
    return t;
}

void RefuseMemberGenerics(Source& source, const std::vector<GenericParam>& generics, const char* kind)
{
    if (!generics.empty())
    {
        RecordThreadStop(source, "E0901", std::string("generic ") + kind + " are not supported",
                         generics.front().m_Span);
        return;
    }
}

// Bounds are resolved in the signature pass, once all interfaces are declared.
void DeclareGenerics(const Unit& unit, Function& f)
{
    if (f.m_Generics.empty())
    {
        return;
    }
    std::set<std::string> names;
    for (size_t i = 0; i < f.m_Generics.size(); ++i)
    {
        auto& p = f.m_Generics[i];

        ValidateParameter(unit, p, names, /*function=*/true);
        if (HasThreadBail())
        {
            return;
        }
        // Lifted closures retain the enclosing parameter's declaration site. A
        // method inherits its owner's declaration unchanged unless it re-spells the
        // bounds (including a narrowing of linear). In that case all owner
        // parameters belong to the new binder. Synthetic sealed receivers use the
        // method's own site.
        Span site = p.m_Span;
        if (i < f.m_OwnerBounds.size())
        {
            site = f.m_OwnerBounds[i].m_Span;
        }
        else if (p.m_Span.m_End == 0 || (f.m_ConformanceStatement && i < f.m_OwnerGenerics))
        {
            site = f.m_Span;
        }
        p.m_Type = ScopedParameter(unit, site, p.m_Name);
    }
}

auto DeclareTypeGenerics(const Unit& unit, std::vector<GenericParam>& generics, bool allowConst) -> bool
{
    auto& source = *unit.m_Source;
    std::set<std::string> names;
    for (auto& p : generics)
    {
        // D484: struct / enum const params take integer types; alias ones wait
        // (c6).
        if (p.m_ConstType && !allowConst)
        {
            RecordThreadStop(source, "E0901", "const parameters on generic aliases are not checked yet", p.m_Span);
            return false;
        }

        ValidateParameter(unit, p, names, /*function=*/false);
        if (HasThreadBail())
        {
            return false;
        }
        p.m_Type = ScopedParameter(unit, p.m_Span, p.m_Name);
    }
    return !generics.empty();
}

// R5c.1 (D-R5c.11): a bounded member `fn Owner<T: B>.m` names every owner
// param, in order, by its declared name and adds bounds to them (the member
// answers only instances meeting them; a call on another instance is E0414).
// Anything else re-spelled is E0419.
auto ConstHeadParamMatches(const GenericParam& decl, const GenericParam& head) -> bool
{
    if (decl.m_Name != head.m_Name || head.m_Linear || head.m_Ref || head.m_FnBound || !head.m_Bounds.empty())
    {
        return false;
    }
    if (!head.m_ConstType)
    {
        return true;
    }
    return head.m_ConstType->m_Form == Type::Form::Named && !head.m_ConstType->m_Args &&
           head.m_ConstType->m_Name == decl.m_ConstType->m_Name;
}
void MergeOwnerBounds(const Function& f, const std::string& owner, std::vector<GenericParam>& generics, Source* source)
{
    bool fits = f.m_OwnerBounds.size() == generics.size();
    const bool k_SealedView = owner == "Slice" || owner == "SliceMut";
    for (size_t i = 0; fits && i < generics.size(); ++i)
    {
        const auto& written = f.m_OwnerBounds[i];
        // RF2.d.3 (D1071): `linear` may be re-spelled only where the owner declares
        // it; leaving it out narrows the member to non-linear arguments (see
        // below). Opt-in `ref` is permitted for sealed view owners (`Slice`, `SliceMut`).
        fits = generics[i].m_ConstType ? ConstHeadParamMatches(generics[i], written)
                                       : (written.m_Name == generics[i].m_Name && !written.m_ConstType &&
                                          (!written.m_Linear || generics[i].m_Linear) &&
                                          (!written.m_Ref || generics[i].m_Ref || k_SealedView) && !written.m_FnBound);
    }
    if (!fits)
    {
        if (source)
        {
            std::string params;
            for (const auto& g : generics)
            {
                params += params.empty() ? "" : ", ";
                params += g.m_Name;
            }
            std::string message = "a bounded member re-spells every parameter of ";
            message += owner;
            message += '<';
            message += params;
            message += ">, in order, only to add bounds (`fn ";
            message += owner;
            message += '<';
            message += generics.empty() ? std::string("T") : generics[0].m_Name;
            message += ": ops::Eq";
            message += generics.size() > 1 ? ", ..>." : ">.";
            message += f.m_Name.substr(f.m_Name.find('.') + 1);
            message += "`)";
            RecordThreadStop(*source, "E0419", std::move(message), f.m_OwnerBoundsSpan);
        }
        return;
    }
    for (size_t i = 0; i < generics.size(); ++i)
    {
        auto& p = generics[i];
        const auto& written = f.m_OwnerBounds[i];
        // D1071: `fn List<T>.clear` on `struct List<linear T>` would drop linear
        // elements, so a re-spelled param without `linear` admits only non-linear
        // arguments (E0126).
        if (!p.m_ConstType)
        {
            p.m_Linear = written.m_Linear;
            if (written.m_Ref)
            {
                p.m_Ref = true;
            }
        }
        p.m_BoundArgs.resize(p.m_Bounds.size());
        for (size_t j = 0; j < written.m_Bounds.size(); ++j)
        {
            p.m_Bounds.push_back(written.m_Bounds[j]);
            p.m_BoundArgs.push_back(j < written.m_BoundArgs.size() ? written.m_BoundArgs[j] : nullptr);
        }
    }
}

auto NeedsSubstitution(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric) ||
           (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr) ||
           (t.m_Element && NeedsSubstitution(*t.m_Element)) || (t.m_Error && NeedsSubstitution(*t.m_Error)) ||
           (t.m_Params && std::ranges::any_of(*t.m_Params,
                                              [](const Type& p)
                                              {
                                                  return NeedsSubstitution(p);
                                              }));
}

} // namespace Agni
