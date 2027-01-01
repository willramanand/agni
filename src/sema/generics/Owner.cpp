#include "sema/generics/Owner.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Clone.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/ImportedSymbols.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

// R5c.1 (D-R5c.10): the built-in owners of sealed std methods. `View` owners
// (`Slice`, `SliceMut`) take one element param `T`; scalar owners (ints,
// floats, `StringView`) none. RF1.l (F-022): `Optional` owner `Option` = `T?`
// (`fn Option.ok_or`), element param `T` too. L7.5 (D4.4): `Result` owner
// `Result` = `T fails E` (`fn Result.map_err`, ...), params `T, E`.
auto ClassifySealedOwner(const Program& program, const Unit& unit, const std::string& owner) -> SealedOwner
{
    if (owner == "Slice" || owner == "SliceMut")
    {
        return SealedOwner::View;
    }
    if (owner == "Option")
    {
        return SealedOwner::Optional;
    }
    if (owner == "Result")
    {
        return SealedOwner::Result;
    }
    const auto k_Builtin = unit.m_BuiltinTypes.find(owner);
    if (k_Builtin != unit.m_BuiltinTypes.end() && k_Builtin->second == LangItem::StringView &&
        program.LangStruct(k_Builtin->second))
    {
        return SealedOwner::Scalar;
    }
    const Type k_Named{owner};
    return k_Named.Numeric() || k_Named.m_Name == "bool" || k_Named.Character() ? SealedOwner::Scalar
                                                                                : SealedOwner::None;
}

namespace
{
auto SealedViewParams() -> const std::vector<GenericParam>&
{
    static const std::vector<GenericParam> k_Params = []
    {
        GenericParam t;
        t.m_Name = "T";
        return std::vector<GenericParam>{t};
    }();
    return k_Params;
}
auto SealedOptionalParams() -> const std::vector<GenericParam>&
{
    static const std::vector<GenericParam> k_Params = []
    {
        GenericParam t;
        t.m_Name = "T";
        t.m_Ref = true;
        return std::vector<GenericParam>{t};
    }();
    return k_Params;
}
auto SealedResultParams() -> const std::vector<GenericParam>&
{
    static const std::vector<GenericParam> k_Params = []
    {
        GenericParam t;
        t.m_Name = "T";
        t.m_Ref = true;
        GenericParam e;
        e.m_Name = "E";
        e.m_Ref = true;
        return std::vector<GenericParam>{t, e};
    }();
    return k_Params;
}
auto MentionsSelf(const Type& t, const std::string& name) -> bool
{
    if (t.m_Form == Type::Form::Named && !t.m_Args && t.m_Name.Str() == "Self." + name)
    {
        return true;
    }
    if ((t.m_Element && MentionsSelf(*t.m_Element, name)) || (t.m_Error && MentionsSelf(*t.m_Error, name)))
    {
        return true;
    }
    if (t.m_Params && std::ranges::any_of(*t.m_Params,
                                          [&](const auto& p)
                                          {
                                              return MentionsSelf(p, name);
                                          }))
    {
        return true;
    }
    return t.m_Args && std::ranges::any_of(*t.m_Args,
                                           [&](const auto& a)
                                           {
                                               return MentionsSelf(a.m_Type, name);
                                           });
}

// Each rewrite is local to a single declaration. Associated types borrow
// their method's resolved definitions only for this traversal.
class SelfRewriter
{
public:
    SelfRewriter(const std::string& owner, const Type& with, const std::map<std::string, Type>& associated)
        : m_Owner(owner), m_With(with), m_Associated(associated)
    {
    }

    void Rewrite(Function& function) const
    {
        for (auto& parameter : function.m_Parameters)
        {
            Rewrite(parameter.m_Type);
        }
        Rewrite(function.m_Result);
        if (function.m_Body)
        {
            Rewrite(*function.m_Body);
        }
    }

private:
    const std::string& m_Owner;
    const Type& m_With;
    const std::map<std::string, Type>& m_Associated;
    void Rewrite(Type& t) const
    {
        if (t.m_Form == Type::Form::Named && t.m_Name.StartsWith("Self.") && !t.m_Args)
        {
            if (const auto k_Found = m_Associated.find(t.m_Name.Str().substr(5)); k_Found != m_Associated.end())
            {
                const bool k_ShareQual = t.m_ShareQualified;
                t = k_Found->second;
                t.m_ShareQualified = t.m_ShareQualified || k_ShareQual;
                return;
            }
        }
        if (t.m_Form == Type::Form::Named && (t.m_Name == "Self" || t.m_SelfSpelled) && !t.m_Args)
        {
            const bool k_ShareQual = t.m_ShareQualified;
            t = m_With;
            t.m_ShareQualified = t.m_ShareQualified || k_ShareQual;
            return;
        }
        if (t.SignatureLeaf())
        {
            const bool k_ShareQual = t.m_ShareQualified;
            t = t.MapSignature(
                [this](const Type& part)
                {
                    Type copy = part;
                    Rewrite(copy);
                    return copy;
                });
            t.m_ShareQualified = t.m_ShareQualified || k_ShareQual;
            return;
        }
        if (t.m_Form == Type::Form::Tuple && t.m_Params)
        {
            const bool k_ShareQual = t.m_ShareQualified;
            std::vector<Type> elems;
            elems.reserve(t.m_Params->size());
            for (const auto& elem : *t.m_Params)
            {
                Type copy = elem;
                Rewrite(copy);
                elems.push_back(std::move(copy));
            }
            t = Type::Tuple(std::move(elems));
            t.m_ShareQualified = t.m_ShareQualified || k_ShareQual;
            return;
        }
        if (t.m_Element)
        {
            Type element = *t.m_Element;
            Rewrite(element);
            t.m_Element = std::make_shared<const Type>(std::move(element));
        }
        if (t.m_Error)
        {
            Type error = *t.m_Error;
            Rewrite(error);
            t.m_Error = std::make_shared<const Type>(std::move(error));
        }
        if (t.m_Args)
        {
            auto args = *t.m_Args;
            for (auto& a : args)
            {
                Rewrite(a.m_Type);
            }
            t.m_Args = std::make_shared<const std::vector<TypeArgument>>(std::move(args));
        }
    }

    // c5 slice 6 (D482): `Self` in a generic-struct / enum method's body is the
    // parametric instance `Pair<A, B>`: written types, literals (`Self { .. }`),
    // static calls and variant paths (`Self.make(..)`, `Self.some { .. }`) are
    // rewritten to the owner with its params.
    void Rewrite(Stmt& s) const
    {
        Rewrite(s.m_Type);
        if (s.m_Annotation)
        {
            Rewrite(*s.m_Annotation);
        }
        for (E* e : {&s.m_Expr, &s.m_Condition, &s.m_Place})
        {
            if (*e)
            {
                Rewrite(**e);
            }
        }
        for (auto& child : s.m_Statements)
        {
            Rewrite(*child);
        }
        for (S* child : {&s.m_Body, &s.m_Otherwise, &s.m_Init, &s.m_Increment})
        {
            if (*child)
            {
                Rewrite(**child);
            }
        }
    }
    void Rewrite(Expr& e) const
    {
        if (e.m_CastType.Present())
        {
            Type ct = e.m_CastType.Get();
            Rewrite(ct);
            e.m_CastType = std::move(ct);
        }
        if (e.m_OwnerTypeArgs)
        {
            auto args = *e.m_OwnerTypeArgs;
            for (auto& a : args)
            {
                Rewrite(a.m_Type);
            }
            e.m_OwnerTypeArgs = std::make_shared<const TypeArguments>(std::move(args));
        }
        if (e.m_TypeArgs)
        {
            auto args = *e.m_TypeArgs;
            for (auto& a : args)
            {
                Rewrite(a.m_Type);
            }
            e.m_TypeArgs = std::make_shared<const TypeArguments>(std::move(args));
        }
        // c5 slice 7: in an impl method the parser already wrote the target for
        // `Self`
        // (`self_spelled`), so `Holder { .. }` / `Holder.make()` there means the
        // instance too.
        const std::string_view k_Head = e.m_SelfSpelled ? std::string_view(m_Owner) : "Self";
        const bool k_Bare = e.m_Text == k_Head && e.m_Kind == Expr::Kind::Initializer;
        const bool k_Path = e.m_Text.size() > k_Head.size() && e.m_Text.starts_with(k_Head) &&
                            e.m_Text[k_Head.size()] == '.' &&
                            (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::Name ||
                             e.m_Kind == Expr::Kind::Initializer || e.m_Kind == Expr::Kind::Variant);
        // A non-generic owner (`fn Sq.m`, IS1 A2) rewrites with no args; only a
        // composed stand-in (`T?` for Option, `&T[]` for a view) keeps the written
        // `Self`.
        if ((k_Bare || k_Path) && (m_With.m_Args || m_With.m_Form == Type::Form::Named))
        {
            if (!e.m_TypeArgs)
            {
                e.m_Text = m_Owner + e.m_Text.substr(k_Head.size());
                e.m_TypeArgs = m_With.m_Args;
                e.m_TypeArgsOnType = k_Path;
            }
            else if (k_Path && !e.m_TypeArgsOnType && !e.m_OwnerTypeArgs)
            {
                e.m_Text = m_Owner + e.m_Text.substr(k_Head.size());
                e.m_OwnerTypeArgs = m_With.m_Args;
            }
        }
        if (e.m_Count)
        {
            const AstArenaPauseGuard k_Pause;
            auto count = std::make_shared<Expr>(std::move(*CloneAstExpr(*e.m_Count)));
            Rewrite(*count);
            e.m_Count = std::move(count);
        }
        if (e.m_UpdateBase)
        {
            Rewrite(*e.m_UpdateBase);
        }
        for (auto& a : e.m_Args)
        {
            Rewrite(*a);
        }
        for (auto& arm : e.m_Arms)
        {
            for (auto& t : arm->m_Types)
            {
                Rewrite(t);
            }
            for (auto& v : arm->m_Values)
            {
                if (v.m_Low)
                {
                    Rewrite(*v.m_Low);
                }
                if (v.m_High)
                {
                    Rewrite(*v.m_High);
                }
            }
            if (arm->m_Guard)
            {
                Rewrite(*arm->m_Guard);
            }
            if (arm->m_Expr)
            {
                Rewrite(*arm->m_Expr);
            }
            if (arm->m_Body)
            {
                Rewrite(*arm->m_Body);
            }
        }
    }
};
} // namespace

// R4c c5 slice 3 (D476): `fn Pair.m(..)` on a generic struct takes the
// template's params (bounds included) as its leading generics; `Self` in its
// signature is `Pair<A, B>`. An impl method's `Self` reaches here as the
// parser's substitution (the written target, D479, marked `self_spelled`); a
// bare written `Holder` stays bare (E0102 needs type args).
void AdoptOwnerGenerics(const Program& program, Unit& unit, Function& f, Source* source)
{
    Module& module = unit.m_Module;
    const auto k_Dot = f.m_ConformanceStatement ? f.m_Name.rfind('.') : f.m_Name.find('.');
    // c5 slice 5: `drop fn Holder(self: &mut Self)` on a generic struct takes its
    // params too.
    if (k_Dot == std::string::npos && f.m_DestructorTarget.empty())
    {
        return;
    }
    const auto k_Owner = f.m_DestructorTarget.empty() ? f.m_Name.substr(0, k_Dot) : f.m_DestructorTarget;
    const std::vector<GenericParam>* ownerParams = nullptr;
    bool localOwner = false;
    bool ownerRefStruct = false;
    for (const auto& s : module.m_Structures)
    {
        localOwner = localOwner || s.m_Name == k_Owner;
        if (s.m_Name == k_Owner && !s.m_Generics.empty())
        {
            ownerParams = &s.m_Generics;
            ownerRefStruct = s.m_RefStruct;
        }
    }
    for (const auto& e : module.m_Enumerations)
    {
        localOwner = localOwner || e.m_Name == k_Owner;
        if (e.m_Name == k_Owner && !e.m_Generics.empty())
        {
            ownerParams = &e.m_Generics; // c5 slice 4: methods on `enum Opt<T>`
        }
    }
    // R5c.1 (D-R5c.10): `fn Slice.m` takes the view's element param `T`; `Self`
    // in `fn u32.m` is u32. Only shipped std may define them (E0415 in the
    // signature pass).
    const SealedOwner k_Sealed =
        localOwner || !f.m_DestructorTarget.empty() || f.m_ConformanceStatement || f.m_ConformanceQualifier
            ? SealedOwner::None
            : ClassifySealedOwner(program, unit, k_Owner);
    if (k_Sealed == SealedOwner::View)
    {
        ownerParams = &SealedViewParams();
    }
    else if (k_Sealed == SealedOwner::Optional)
    {
        ownerParams = &SealedOptionalParams();
    }
    else if (k_Sealed == SealedOwner::Result)
    {
        ownerParams = &SealedResultParams();
    }
    localOwner = localOwner || k_Sealed == SealedOwner::Scalar;
    // IS1 A2: `Self.Name` in any `fn T.m` is T's module-scope `type T.Name = X;`
    // (short form, one definition of Name for T; an ambiguous or unknown one
    // stays `Self.Name` and fails to resolve).
    std::map<std::string, Type> associated;
    std::set<std::string> ambiguous;
    // IS1 A6 slice 3 (D722): a qualified member `fn T.I<A>.m` reads `Self.Name`
    // from `type T.I<A>.Name` first; a Name only qualified defs give, for two or
    // more interfaces, is ambiguous in any other method -> E0416.
    std::map<std::string, Type> own;
    std::map<std::string, std::set<std::string>> qualifiedDefs;
    const auto k_Qualifier = f.m_ConformanceQualifier ? QualifierText(*f.m_ConformanceQualifier) : std::string();
    for (const auto& d : module.m_AssociatedDefinitions)
    {
        if (d.m_Owner.m_Name != k_Owner)
        {
            continue;
        }
        if (d.m_Interface)
        {
            if (f.m_ConformanceQualifier && QualifierText(*d.m_Interface) == k_Qualifier)
            {
                own.emplace(d.m_Name, d.m_Type);
            }
            else
            {
                qualifiedDefs[d.m_Name].insert(QualifierText(*d.m_Interface));
            }
        }
        else if (!associated.emplace(d.m_Name, d.m_Type).second)
        {
            ambiguous.insert(d.m_Name);
        }
    }
    for (const auto& name : ambiguous)
    {
        associated.erase(name);
    }
    for (auto& [k_Name, type] : own)
    {
        associated[k_Name] = type;
    }
    for (const auto& [k_Name, k_Interfaces] : qualifiedDefs)
    {
        if (source && k_Interfaces.size() > 1 && !associated.contains(k_Name) &&
            (std::ranges::any_of(f.m_Parameters,
                                 [&](const auto& p)
                                 {
                                     return MentionsSelf(p.m_Type, k_Name);
                                 }) ||
             MentionsSelf(f.m_Result, k_Name)))
        {
            std::string options;
            for (const auto& i : k_Interfaces)
            {
                options += (options.empty() ? "" : ", ") + i;
            }
            std::string message = "'Self.";
            message += k_Name;
            message += "' is ambiguous for ";
            message += k_Owner;
            message += " (defined for ";
            message += options;
            if (f.m_ConformanceQualifier)
            {
                // is1-a6c review nit: a qualified member is already the suggested form;
                // what it lacks is its own `type T.I<A>.Name`.
                message += "); define 'type ";
                message += k_Owner;
                message += '.';
                message += k_Qualifier;
                message += '.';
                message += k_Name;
                message += " = ..;' or write the type";
            }
            else
            {
                message += "); write the type, or define the method as a qualified member "
                           "'fn ";
                message += k_Owner;
                message += ".I<A>.";
                message += f.m_Name.substr(f.m_Name.rfind('.') + 1);
                message += '\'';
            }
            RecordThreadStop(*source, "E0416", std::move(message), f.m_Span);
            return;
        }
    }
    std::vector<GenericParam> stmtOwnerParams;
    std::optional<Type> stmtOwnerTarget;
    if (!ownerParams && f.m_ConformanceStatement && *f.m_ConformanceStatement < module.m_StatementRecords.size())
    {
        const auto& rec = module.m_StatementRecords[*f.m_ConformanceStatement];
        if (!rec.m_StatementGenerics.empty())
        {
            for (const auto& p : rec.m_StatementGenerics)
            {
                GenericParam stripped;
                stripped.m_Name = p.m_Name;
                stripped.m_Span = p.m_Span;
                stripped.m_ConstType = p.m_ConstType;
                stripped.m_Linear = p.m_Linear;
                stripped.m_Ref = p.m_Ref;
                stmtOwnerParams.push_back(std::move(stripped));
            }
            ownerParams = &stmtOwnerParams;
            stmtOwnerTarget = rec.m_Target;
        }
    }
    // D1071: a bare re-spell (no bounds, no const type) reports through
    // reject_explicit_owner_args; a const-annotated re-spell without bounds (`fn
    // InlineList<T, const N: usize>.m`) narrows `linear` if the owner has a
    // `linear` parameter, else fails E0419 below.
    const bool k_AnyBounds = std::ranges::any_of(f.m_OwnerBounds,
                                                 [](const auto& p)
                                                 {
                                                     return !p.m_Bounds.empty();
                                                 });
    const bool k_AnyConst = std::ranges::any_of(f.m_OwnerBounds,
                                                [](const auto& p)
                                                {
                                                    return p.m_ConstType.HasValue();
                                                });
    const bool k_AnyLinear = ownerParams && std::ranges::any_of(*ownerParams,
                                                                [](const auto& p)
                                                                {
                                                                    return p.m_Linear;
                                                                });
    const bool k_Respell = !f.m_OwnerBounds.empty() && !k_AnyBounds && !k_AnyConst;
    if (!f.m_OwnerBounds.empty() && !k_AnyBounds && k_AnyConst && !k_AnyLinear && source)
    {
        RecordThreadStop(*source, "E0419",
                         "parameters come from `" + k_Owner + "`; write `fn " + k_Owner + "." +
                             f.m_Name.substr(f.m_Name.find('.') + 1) + "`",
                         f.m_OwnerBoundsSpan);
        return;
    }
    if (!ownerParams && !f.m_OwnerBounds.empty() && source && !k_Respell)
    {
        std::string message = "`";
        message += k_Owner;
        message += "` takes no parameters here; a bounded member needs a generic owner";
        RecordThreadStop(*source, "E0419", std::move(message), f.m_OwnerBoundsSpan);
        return;
    }
    if (!ownerParams)
    {
        // IS1 A2: `Self` in a non-generic `fn T.m` names T. A statement's method
        // names a foreign or primitive owner: `Self` is the statement's written
        // target.
        if ((f.m_ConformanceStatement || localOwner) && f.m_DestructorTarget.empty())
        {
            const Type k_With = f.m_ConformanceStatement ? module.m_StatementRecords[*f.m_ConformanceStatement].m_Target
                                                         : Type{k_Owner};
            SelfRewriter(k_Owner, k_With, associated).Rewrite(f);
        }
        return;
    }
    if (f.m_OwnerGenerics)
    {
        f.m_Generics.erase(f.m_Generics.begin(), f.m_Generics.begin() + static_cast<ptrdiff_t>(f.m_OwnerGenerics));
    }
    std::vector<GenericParam> generics;
    auto self = std::make_shared<std::vector<TypeArgument>>();
    for (const auto& p : *ownerParams)
    {
        GenericParam copy;
        copy.m_Name = p.m_Name;
        copy.m_Span = p.m_Span;
        copy.m_Bounds = p.m_Bounds;
        copy.m_BoundArgs = p.m_BoundArgs;
        if (ownerRefStruct)
        {
            copy.m_FnBound = p.m_FnBound;
        }
        copy.m_ConstType = p.m_ConstType;
        copy.m_Linear = p.m_Linear; // D824: `struct S<linear T>` methods admit linear T too
        copy.m_Ref = p.m_Ref;       // DF.3a: and `struct S<ref T>` methods borrowed T
        if (k_Sealed == SealedOwner::Optional && copy.m_Name == "T" &&
            std::ranges::any_of(f.m_OwnerBounds,
                                [](const GenericParam& written)
                                {
                                    return written.m_Name == "T" && !written.m_Ref &&
                                           std::ranges::find(written.m_Bounds, "Owned") != written.m_Bounds.end();
                                }))
        {
            copy.m_Ref = false;
        }
        // FR-887: fail-closed allowlist of consuming sealed Result methods that never drop `T`
        // (preserving `ref T` / `ref E`); `is_ok`, `is_err` (FR-226), `err`, `unwrap_or`, and
        // any future methods stay non-linear.
        if (k_Sealed == SealedOwner::Result && copy.m_Name == "T" && f.m_OwnerBounds.empty() &&
            (f.m_Name == "Result.ok" || f.m_Name == "Result.unwrap_or_else" || f.m_Name == "Result.expect" ||
             f.m_Name == "Result.map_err" || f.m_Name == "Result.or_err" || f.m_Name == "Result.map" ||
             f.m_Name == "Result.and_then" || f.m_Name == "Result.or_else"))
        {
            copy.m_Linear = true;
        }
        generics.push_back(std::move(copy));
        self->push_back(TypeArgument{Type{p.m_Name}, nullptr, p.m_Span});
    }
    if (!f.m_OwnerBounds.empty())
    {
        MergeOwnerBounds(f, k_Owner, generics, k_Respell ? nullptr : source);
        if (HasThreadBail())
        {
            return;
        }
    }
    f.m_OwnerGenerics = generics.size();
    for (auto& p : f.m_Generics)
    {
        generics.push_back(std::move(p));
    }
    f.m_Generics = std::move(generics);
    Type with{k_Owner};
    if (k_Sealed == SealedOwner::View)
    {
        // The parser's spelling of `Slice<T>` / `SliceMut<T>`: a reference to
        // `T[]`.
        with = Type::Compose(k_Owner == "Slice" ? Type::Form::SharedReference : Type::Form::MutableReference,
                             Type::Array(Type{"T"}, Type::k_Unsized));
    }
    else if (k_Sealed == SealedOwner::Optional)
    {
        with = Type::Compose(Type::Form::Optional, Type{"T"}); // `fn Option.m`: Self = `T?`
    }
    else if (k_Sealed == SealedOwner::Result)
    {
        with = Type::Result(Type{"T"}, Type{"E"}); // `fn Result.m`: Self = `T fails E`
    }
    else if (stmtOwnerTarget && stmtOwnerTarget->m_Name == "Option" && stmtOwnerParams.size() == 1 &&
             !HasScopeItem(unit, "Option"))
    {
        with = Type::Compose(Type::Form::Optional, Type{stmtOwnerParams[0].m_Name});
    }
    else if (stmtOwnerTarget && stmtOwnerTarget->m_Name == "Result" && stmtOwnerParams.size() == 2 &&
             !HasScopeItem(unit, "Result"))
    {
        with = Type::Result(Type{stmtOwnerParams[0].m_Name}, Type{stmtOwnerParams[1].m_Name});
    }
    else if (stmtOwnerTarget && stmtOwnerTarget->m_Name == "Slice" && stmtOwnerParams.size() == 1 &&
             !HasScopeItem(unit, "Slice"))
    {
        with =
            Type::Compose(Type::Form::SharedReference, Type::Array(Type{stmtOwnerParams[0].m_Name}, Type::k_Unsized));
    }
    else if (stmtOwnerTarget)
    {
        with = *stmtOwnerTarget;
        with.m_Args = std::move(self);
    }
    else
    {
        with.m_Args = std::move(self);
    }
    SelfRewriter(k_Owner, with, associated).Rewrite(f);
}

} // namespace Agni
