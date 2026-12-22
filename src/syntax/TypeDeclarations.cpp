#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "syntax/Layout.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::SyntaxInternal
{

namespace
{

auto ExprMentionsGeneric(const std::vector<GenericParam>& generics, const Expr& e) -> bool;

auto NameMentionsGeneric(const std::vector<GenericParam>& generics, std::string_view name) -> bool
{
    if (name.empty())
    {
        return false;
    }
    const size_t k_Dot = name.find('.');
    const size_t k_Colons = name.find("::");
    size_t sep = std::string_view::npos;
    if (k_Dot != std::string_view::npos && k_Colons != std::string_view::npos)
    {
        sep = std::min(k_Dot, k_Colons);
    }
    else
    {
        sep = k_Dot != std::string_view::npos ? k_Dot : k_Colons;
    }
    const std::string_view k_Head = sep == std::string_view::npos ? name : name.substr(0, sep);
    return std::any_of(generics.begin(), generics.end(),
                       [&](const GenericParam& gp)
                       {
                           return gp.m_Name == name || (!k_Head.empty() && gp.m_Name == k_Head);
                       });
}

auto TypeMentionsGeneric(const std::vector<GenericParam>& generics, const Type& t) -> bool
{
    if (t.m_Form == Type::Form::Parameter)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named && NameMentionsGeneric(generics, t.m_Name.Str()))
    {
        return true;
    }
    if (t.m_Element && TypeMentionsGeneric(generics, *t.m_Element))
    {
        return true;
    }
    if (t.m_Error && TypeMentionsGeneric(generics, *t.m_Error))
    {
        return true;
    }
    if (t.m_LengthExpr && ExprMentionsGeneric(generics, *t.m_LengthExpr))
    {
        return true;
    }
    if (t.m_Args)
    {
        for (const auto& arg : *t.m_Args)
        {
            if (TypeMentionsGeneric(generics, arg.m_Type) ||
                (arg.m_Value && ExprMentionsGeneric(generics, *arg.m_Value)))
            {
                return true;
            }
        }
    }
    if (t.m_Params)
    {
        for (const auto& param : *t.m_Params)
        {
            if (TypeMentionsGeneric(generics, param))
            {
                return true;
            }
        }
    }
    return false;
}

auto ExprMentionsGeneric(const std::vector<GenericParam>& generics, const Expr& e) -> bool
{
    if ((e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::Initializer) &&
        NameMentionsGeneric(generics, e.m_Text))
    {
        return true;
    }
    if (e.m_CastType.Present() && TypeMentionsGeneric(generics, e.m_CastType.Get()))
    {
        return true;
    }
    if (e.m_Count && ExprMentionsGeneric(generics, *e.m_Count))
    {
        return true;
    }
    if (e.m_OwnerTypeArgs)
    {
        for (const auto& arg : *e.m_OwnerTypeArgs)
        {
            if (TypeMentionsGeneric(generics, arg.m_Type) ||
                (arg.m_Value && ExprMentionsGeneric(generics, *arg.m_Value)))
            {
                return true;
            }
        }
    }
    if (e.m_TypeArgs)
    {
        for (const auto& arg : *e.m_TypeArgs)
        {
            if (TypeMentionsGeneric(generics, arg.m_Type) ||
                (arg.m_Value && ExprMentionsGeneric(generics, *arg.m_Value)))
            {
                return true;
            }
        }
    }
    for (const auto& child : e.m_Args)
    {
        if (child && ExprMentionsGeneric(generics, *child))
        {
            return true;
        }
    }
    return false;
}

} // namespace

void Parser::ParseConstDeclaration(Module& m, Function& f)
{
    bool assocConst = false;
    auto name = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026)
    {
        if (At("."))
        {
            Fail("E0003", "associated constants use '::'; write `const Type::NAME: T = value;`", Peek().m_Span);
            return;
        }
        while (Eat("::"))
        {
            name.m_Text += '.' + ParseIdentifier().m_Text;
            if (m_Stopped)
            {
                return;
            }
            assocConst = true;
        }
        if (At("."))
        {
            Fail("E0003", "associated constants use '::'; write `const Type::NAME: T = value;`", Peek().m_Span);
            return;
        }
    }
    else if (At("."))
    {
        // R4-11 (D1011): `const T.NAME: X = v;` = a conformance's associated
        // constant, an ordinary constant named `T.NAME`.
        Take();
        name.m_Text += '.' + ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return;
        }
        assocConst = true;
    }
    std::vector<BuiltinAnnotation> constAnns;
    AttachBuiltins(constAnns, assocConst ? 0U : Annotations::Target::k_Constant);
    if (m_Stopped)
    {
        return;
    }
    Expect(Pending::Kind::Constant, name.m_Text);
    Need(":");
    const auto k_Ty = ParseType();
    Need("=");
    auto value = ParseExpression();
    auto end = Need(";");
    if (m_Stopped)
    {
        return;
    }
    m.m_Constants.push_back(
        {name.m_Text, {}, k_Ty, std::move(value), {f.m_Span.m_Start, end.m_Span.m_End}, f.m_PublicSymbol});
    m.m_Constants.back().m_TargetConditions = std::move(f.m_TargetConditions);
}

void Parser::ParseTypeOrAssocDeclaration(Module& m, Function& f)
{
    const auto k_Name = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    // R5c.1 slice 3 (as `fn Owner<T>.m`): the formatter keeps written owner
    // args (E0419 in the checker), so their tokens go through the layout as
    // type args; skip_owner_args alone moves past them unrecorded and `agni
    // fmt` dropped them.
    const auto k_OwnerArgsAt = [&]()
    {
        const size_t k_OwnerStart = m_Position;
        auto args = SkipOwnerArgs();
        if (args && m_Layout)
        {
            m_Position = k_OwnerStart;
            ParseTypeArguments();
        }
        return args;
    };
    auto ownerArgs = k_OwnerArgsAt();
    if (m_Stopped)
    {
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026)
    {
        if (At("."))
        {
            Fail("E0003", "associated type definitions use '::'; write `type Type::Name = T;`", Peek().m_Span);
            return;
        }
        if (At("::") || ownerArgs)
        {
            RefuseUnattached();
            if (m_Stopped)
            {
                return;
            }
            if (f.m_PublicSymbol)
            {
                Fail("E0003",
                     "an associated type definition has no 'pub'; exposure follows the "
                     "conformance",
                     f.m_Span);
                return;
            }
            AssociatedDefinition definition;
            std::string owner = k_Name.m_Text;
            std::string written = k_Name.m_Text;
            const auto k_ParseAssocTailAfterOwnerArgs = [&]() -> bool
            {
                if (At("."))
                {
                    Fail("E0003", "associated type definitions use '::'; write `type Type::Name = T;`", Peek().m_Span);
                    return false;
                }
                const size_t k_TailStart = m_Position;
                Need("::");
                const auto k_FirstAfter = ParseIdentifier();
                if (m_Stopped)
                {
                    return false;
                }
                if (At("<") && QualifierFollows())
                {
                    Type qualifier{k_FirstAfter.m_Text};
                    qualifier.m_Args = ParseTypeArguments();
                    if (m_Stopped)
                    {
                        return false;
                    }
                    if (At("."))
                    {
                        Fail("E0003", "associated type definitions use '::'; write `type Type::I<A>::Name = T;`",
                             Peek().m_Span);
                        return false;
                    }
                    Need("::");
                    const auto k_AssocName = ParseIdentifier();
                    if (m_Stopped)
                    {
                        return false;
                    }
                    RecordOwnerArgs(m, ownerArgs, "type", written, k_TailStart);
                    definition.m_Owner = Type{owner};
                    definition.m_Interface = std::move(qualifier);
                    definition.m_Name = k_AssocName.m_Text;
                    return true;
                }
                if (At("."))
                {
                    Fail("E0003", "associated type definitions use '::'; write `type Type::Name = T;`", Peek().m_Span);
                    return false;
                }
                std::vector<std::string> rest;
                rest.push_back(k_FirstAfter.m_Text);
                while (Eat("::"))
                {
                    rest.push_back(ParseIdentifier().m_Text);
                    if (m_Stopped)
                    {
                        return false;
                    }
                    if (At("<") && QualifierFollows())
                    {
                        break;
                    }
                }
                if (At("<") && QualifierFollows())
                {
                    std::string qualPath = rest[0];
                    for (size_t i = 1; i < rest.size(); ++i)
                    {
                        qualPath += '.' + rest[i];
                    }
                    Type qualifier{qualPath};
                    qualifier.m_Args = ParseTypeArguments();
                    if (m_Stopped)
                    {
                        return false;
                    }
                    if (At("."))
                    {
                        Fail("E0003", "associated type definitions use '::'; write `type Type::I<A>::Name = T;`",
                             Peek().m_Span);
                        return false;
                    }
                    Need("::");
                    const auto k_AssocName = ParseIdentifier();
                    if (m_Stopped)
                    {
                        return false;
                    }
                    RecordOwnerArgs(m, ownerArgs, "type", written, k_TailStart);
                    definition.m_Owner = Type{owner};
                    definition.m_Interface = std::move(qualifier);
                    definition.m_Name = k_AssocName.m_Text;
                    return true;
                }
                if (At("."))
                {
                    Fail("E0003", "associated type definitions use '::'; write `type Type::Name = T;`", Peek().m_Span);
                    return false;
                }
                if (rest.size() > 1)
                {
                    std::string qualPath = rest[0];
                    for (size_t i = 1; i + 1 < rest.size(); ++i)
                    {
                        qualPath += '.' + rest[i];
                    }
                    definition.m_Interface = Type{qualPath};
                }
                RecordOwnerArgs(m, ownerArgs, "type", written, k_TailStart);
                definition.m_Owner = Type{owner};
                definition.m_Name = rest.back();
                return true;
            };
            if (ownerArgs)
            {
                if (!k_ParseAssocTailAfterOwnerArgs())
                {
                    return;
                }
            }
            else
            {
                std::vector<std::string> segs;
                segs.push_back(k_Name.m_Text);
                while (Eat("::"))
                {
                    const auto k_Part = ParseIdentifier().m_Text;
                    if (m_Stopped)
                    {
                        return;
                    }
                    segs.push_back(k_Part);
                    if (At("<") && QualifierFollows())
                    {
                        break;
                    }
                }
                if (At("<") && QualifierFollows())
                {
                    const size_t k_ArgsStart = m_Position;
                    const auto k_MaybeOwnerArgs = SkipOwnerArgs();
                    const bool k_IsBounded = k_MaybeOwnerArgs && BoundedOwnerArgs(k_ArgsStart);
                    m_Position = k_ArgsStart;
                    if (k_IsBounded)
                    {
                        ownerArgs = k_OwnerArgsAt();
                        if (m_Stopped)
                        {
                            return;
                        }
                        owner = segs[0];
                        written = segs[0];
                        for (size_t i = 1; i < segs.size(); ++i)
                        {
                            owner += '.' + segs[i];
                            written += "::" + segs[i];
                        }
                        if (!k_ParseAssocTailAfterOwnerArgs())
                        {
                            return;
                        }
                    }
                    else
                    {
                        owner = segs[0];
                        for (size_t i = 1; i + 1 < segs.size(); ++i)
                        {
                            owner += '.' + segs[i];
                        }
                        Type qualifier{segs.back()};
                        qualifier.m_Args = ParseTypeArguments();
                        if (m_Stopped)
                        {
                            return;
                        }
                        if (At("."))
                        {
                            Fail("E0003", "associated type definitions use '::'; write `type Type::I<A>::Name = T;`",
                                 Peek().m_Span);
                            return;
                        }
                        Need("::");
                        const auto k_AssocName = ParseIdentifier();
                        if (m_Stopped)
                        {
                            return;
                        }
                        definition.m_Owner = Type{owner};
                        definition.m_Interface = std::move(qualifier);
                        definition.m_Name = k_AssocName.m_Text;
                    }
                }
                else
                {
                    if (At("."))
                    {
                        Fail("E0003", "associated type definitions use '::'; write `type Type::Name = T;`",
                             Peek().m_Span);
                        return;
                    }
                    owner = segs[0];
                    for (size_t i = 1; i + 1 < segs.size(); ++i)
                    {
                        owner += '.' + segs[i];
                    }
                    definition.m_Owner = Type{owner};
                    definition.m_Name = segs.back();
                }
            }
            Need("=");
            if (m_Stopped)
            {
                return;
            }
            m_TypeParameterNames.clear();
            if (const auto* names = owner.find('.') == std::string::npos ? OwnerParams(owner) : nullptr)
            {
                m_TypeParameterNames = *names;
            }
            definition.m_Type = ParseType();
            m_TypeParameterNames.clear();
            const auto k_Semi = Need(";");
            if (m_Stopped)
            {
                return;
            }
            definition.m_Span = {f.m_Span.m_Start, k_Semi.m_Span.m_End};
            definition.m_TargetConditions = std::move(f.m_TargetConditions);
            m.m_AssociatedDefinitions.push_back(std::move(definition));
            return;
        }
    }
    else if (At(".") || At("::"))
    {
        RefuseUnattached();
        if (m_Stopped)
        {
            return;
        }
        // IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;`,
        // `type T.I<A>.Name = X;`, `type q::Sq.Name = X;`.
        if (f.m_PublicSymbol)
        {
            Fail("E0003",
                 "an associated type definition has no 'pub'; exposure follows the "
                 "conformance",
                 f.m_Span);
            return;
        }
        AssociatedDefinition definition;
        std::string owner = k_Name.m_Text;
        std::string written = k_Name.m_Text;
        while (!ownerArgs && Eat("::"))
        {
            const auto k_Part = ParseIdentifier().m_Text;
            if (m_Stopped)
            {
                return;
            }
            owner += '.' + k_Part;
            written += "::" + k_Part;
        }
        if (!ownerArgs)
        {
            ownerArgs = k_OwnerArgsAt();
            if (m_Stopped)
            {
                return;
            }
        }
        definition.m_Owner = Type{owner};
        const size_t k_TailStart = m_Position;
        auto tail = ParseReceiverTail();
        if (m_Stopped)
        {
            return;
        }
        RecordOwnerArgs(m, ownerArgs, "type", written, k_TailStart);
        definition.m_Interface = std::move(tail.m_Qualifier);
        definition.m_Name = tail.m_Name.m_Text;
        Need("=");
        if (m_Stopped)
        {
            return;
        }
        // RF2.d.6 (F-045): `type W.T = B.T;` forwards a generic owner's
        // param's associated type (the owner's params, like a method's).
        m_TypeParameterNames.clear();
        if (const auto* names = owner.find('.') == std::string::npos ? OwnerParams(owner) : nullptr)
        {
            m_TypeParameterNames = *names;
        }
        definition.m_Type = ParseType();
        m_TypeParameterNames.clear();
        const auto k_Semi = Need(";");
        if (m_Stopped)
        {
            return;
        }
        definition.m_Span = {f.m_Span.m_Start, k_Semi.m_Span.m_End};
        definition.m_TargetConditions = std::move(f.m_TargetConditions);
        m.m_AssociatedDefinitions.push_back(std::move(definition));
        return;
    }
    std::vector<BuiltinAnnotation> aliasAnns;
    AttachBuiltins(aliasAnns, Annotations::Target::k_TypeAlias);
    if (m_Stopped)
    {
        return;
    }
    Expect(Pending::Kind::Alias, k_Name.m_Text);
    auto generics = ParseGenericParams();
    Need("=");
    const auto k_Target = ParseType();
    const auto k_End = Need(";");
    if (m_Stopped)
    {
        return;
    }
    TypeAlias alias{k_Name.m_Text, k_Target, {f.m_Span.m_Start, k_End.m_Span.m_End}, f.m_PublicSymbol};
    alias.m_TargetConditions = std::move(f.m_TargetConditions);
    alias.m_Generics = std::move(generics);
    m.m_Aliases.push_back(std::move(alias));
}

void Parser::ParseEnumDeclaration(Module& m, Function& f, bool linearEnum, bool refEnum)
{
    Enumeration enumeration;
    enumeration.m_RefEnum = refEnum;
    enumeration.m_Linear = linearEnum;
    enumeration.m_Span.m_Start = f.m_Span.m_Start;
    const auto k_EnumerationName = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    enumeration.m_Name = k_EnumerationName.m_Text;
    Expect(Pending::Kind::Enumeration, enumeration.m_Name);
    enumeration.m_ModuleName = m.m_Name;
    enumeration.m_PublicSymbol = f.m_PublicSymbol;
    enumeration.m_TargetConditions = std::move(f.m_TargetConditions);
    AttachBuiltins(enumeration.m_Annotations, Annotations::Target::k_Enum);
    if (m_Stopped)
    {
        return;
    }
    AttachUserAnnotations(enumeration.m_UserAnnotations);
    enumeration.m_Generics = ParseGenericParams();
    if (m_Stopped)
    {
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026)
    {
        if (Eat(":"))
        {
            if (At("unsafe") || At("not"))
            {
                ParseConformanceList(m, Type{enumeration.m_Name}, k_EnumerationName.m_Span, false,
                                     enumeration.m_TargetConditions, m.m_Enumerations.size(), true);
                if (m_Stopped)
                {
                    return;
                }
            }
            else
            {
                const Span k_FirstStart = Peek().m_Span;
                Type firstType = ParseType();
                if (m_Stopped)
                {
                    return;
                }
                const Span k_FirstSpan{k_FirstStart.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
                if (At("("))
                {
                    Fail("E0003", "field delegation is only permitted in a struct direct conformance list",
                         Peek().m_Span);
                    return;
                }
                if (Eat("impl"))
                {
                    enumeration.m_ReprType = std::move(firstType);
                    enumeration.m_ReprSpan = k_FirstSpan;
                    ParseConformanceList(m, Type{enumeration.m_Name}, k_EnumerationName.m_Span, false,
                                         enumeration.m_TargetConditions, m.m_Enumerations.size(), true);
                    if (m_Stopped)
                    {
                        return;
                    }
                }
                else if (Eat(","))
                {
                    ConformanceDecl first;
                    first.m_Owner = m.m_Enumerations.size();
                    first.m_OwnerEnumeration = true;
                    first.m_Target = Type{enumeration.m_Name};
                    first.m_TargetSpan = k_EnumerationName.m_Span;
                    first.m_Statement = false;
                    first.m_TargetConditions = enumeration.m_TargetConditions;
                    first.m_Span = k_FirstSpan;
                    first.m_InterfaceSpan = k_FirstSpan;
                    first.m_InterfaceType = std::move(firstType);
                    m.m_Conformances.push_back(std::move(first));
                    ParseConformanceList(m, Type{enumeration.m_Name}, k_EnumerationName.m_Span, false,
                                         enumeration.m_TargetConditions, m.m_Enumerations.size(), true);
                    if (m_Stopped)
                    {
                        return;
                    }
                }
                else if (firstType.m_Args)
                {
                    ConformanceDecl first;
                    first.m_Owner = m.m_Enumerations.size();
                    first.m_OwnerEnumeration = true;
                    first.m_Target = Type{enumeration.m_Name};
                    first.m_TargetSpan = k_EnumerationName.m_Span;
                    first.m_Statement = false;
                    first.m_TargetConditions = enumeration.m_TargetConditions;
                    first.m_Span = k_FirstSpan;
                    first.m_InterfaceSpan = k_FirstSpan;
                    first.m_InterfaceType = std::move(firstType);
                    m.m_Conformances.push_back(std::move(first));
                }
                else
                {
                    enumeration.m_ColonSingleTarget = std::move(firstType);
                    enumeration.m_ColonSingleSpan = k_FirstSpan;
                }
            }
        }
        else if (At("impl"))
        {
            Fail("E0003",
                 "native enum conformances without a backing type use ':', not 'impl'; write 'enum Name: Interface'",
                 Peek().m_Span);
            return;
        }
    }
    else
    {
        if (Eat(":"))
        {
            const size_t k_ReprStart = Peek().m_Span.m_Start;
            enumeration.m_ReprType = ParseType();
            if (m_Stopped)
            {
                return;
            }
            enumeration.m_ReprSpan = {k_ReprStart, m_Tokens[m_Position - 1].m_Span.m_End};
        }
        if (Eat("impl"))
        {
            ParseConformanceList(m, Type{enumeration.m_Name}, k_EnumerationName.m_Span, false,
                                 enumeration.m_TargetConditions, m.m_Enumerations.size(), true);
            if (m_Stopped)
            {
                return;
            }
        }
    }
    const auto k_Open = Need("{");
    if (m_Stopped)
    {
        return;
    }
    Mark(k_Open, SyntaxLayout::Role::Enum);
    while (!At("}") && Peek().m_Kind != Token::Kind::End)
    {
        // H5.4b: `@build::feature("d3d12") d3d12 { .. },` gates one variant;
        // UA.1: user annotations may attach to variants too.
        std::vector<TargetPredicate> variantConditions;
        std::vector<BuiltinAnnotation> variantBuiltins;
        std::vector<UserAnnotation> variantUsers;
        const size_t k_VariantStart = Peek().m_Span.m_Start;
        if (At("@"))
        {
            variantConditions = ParseTargetAnnotations();
            AttachBuiltins(variantBuiltins, Annotations::Target::k_Variant);
            if (m_Stopped)
            {
                return;
            }
            AttachUserAnnotations(variantUsers);
        }
        const auto k_Name = ParseIdentifier();
        if (m_Stopped)
        {
            return;
        }
        Variant variant{k_Name.m_Text, k_Name.m_Span, {}};
        if (!variantConditions.empty() || !variantUsers.empty() || !variantBuiltins.empty())
        {
            variant.m_Span.m_Start = k_VariantStart;
            variant.m_TargetConditions = std::move(variantConditions);
            variant.m_UserAnnotations = std::move(variantUsers);
        }
        if (At("wraps"))
        {
            // R4b b3 (spec 8): contextual `name wraps E` = one field `cause:
            // E`.
            const auto k_Keyword = Need("wraps");
            const auto k_Cause = ParseType();
            if (m_Stopped)
            {
                return;
            }
            variant.m_Fields.push_back({"cause", k_Cause, k_Keyword.m_Span, true});
            variant.m_Wraps = true;
        }
        else if (Eat("{"))
        {
            MarkPrevious(SyntaxLayout::Role::List);
            if (!At("}"))
            {
                do
                {
                    auto fieldUsers = ParseVariantFieldAnnotations();
                    const bool k_Visible = ParseVisibility();
                    const auto k_Field = ParseIdentifier();
                    Need(":");
                    const auto k_FieldType = ParseType();
                    if (m_Stopped)
                    {
                        return;
                    }
                    variant.m_Fields.push_back({k_Field.m_Text, k_FieldType, k_Field.m_Span, k_Visible});
                    variant.m_Fields.back().m_UserAnnotations = std::move(fieldUsers);
                } while (Eat(",") && !At("}"));
            }
            variant.m_Span.m_End = Need("}").m_Span.m_End;
            if (m_Stopped)
            {
                return;
            }
        }
        else if (Eat("="))
        {
            {
                const AstArenaPauseGuard k_Pause;
                variant.m_Discriminant = ToSharedExpr(ParseExpression());
            }
            if (m_Stopped)
            {
                return;
            }
            variant.m_Span.m_End = variant.m_Discriminant->m_Span.m_End;
            if (At("wraps") || At("{"))
            {
                Fail("E0003", "a variant with a discriminant cannot have payload fields", Peek().m_Span);
                return;
            }
        }
        enumeration.m_Variants.push_back(std::move(variant));
        if (!Eat(","))
        {
            break;
        }
    }
    enumeration.m_Span.m_End = Need("}").m_Span.m_End;
    if (m_Stopped)
    {
        return;
    }
    m.m_Enumerations.push_back(std::move(enumeration));
}

void Parser::ParseDistinctDeclaration(Module& m, Function& f)
{
    // H3.1c (spec section 5, section 20 `distinct`): `[pub] distinct D: T;`
    // = a record of one hidden field `repr: T` the checker / lowering treat
    // as T.
    Structure structure;
    structure.m_Distinct = true;
    structure.m_Span.m_Start = f.m_Span.m_Start;
    const auto k_DistinctName = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    structure.m_Name = k_DistinctName.m_Text;
    Expect(Pending::Kind::Structure, structure.m_Name);
    structure.m_ModuleName = m.m_Name;
    structure.m_PublicSymbol = f.m_PublicSymbol;
    structure.m_TargetConditions = std::move(f.m_TargetConditions);
    AttachBuiltins(structure.m_Annotations, Annotations::Target::k_Distinct);
    Need(":");
    const auto k_ReprStart = Peek().m_Span.m_Start;
    const auto k_Repr = ParseType();
    const auto k_End = Need(";");
    if (m_Stopped)
    {
        return;
    }
    structure.m_Fields.push_back({"repr", k_Repr, {k_ReprStart, k_End.m_Span.m_Start}, false});
    structure.m_Span.m_End = k_End.m_Span.m_End;
    m.m_Structures.push_back(std::move(structure));
}

void Parser::ParseCTypeDeclaration(Module& m, Function& f, bool cEnum, bool cOpaque)
{
    Structure structure;
    structure.m_Distinct = cEnum;
    structure.m_CEnum = cEnum;
    structure.m_COpaque = cOpaque;
    structure.m_Span.m_Start = f.m_Span.m_Start;
    const auto k_Declared = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    structure.m_Name = k_Declared.m_Text;
    Expect(Pending::Kind::Structure, structure.m_Name);
    structure.m_ModuleName = m.m_Name;
    structure.m_PublicSymbol = f.m_PublicSymbol;
    structure.m_TargetConditions = std::move(f.m_TargetConditions);
    AttachBuiltins(structure.m_Annotations, Annotations::Target::k_Distinct);
    if (m_Stopped)
    {
        return;
    }
    if (cOpaque)
    {
        structure.m_Span.m_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
        m.m_Structures.push_back(std::move(structure));
        return;
    }
    Span reprSpan = k_Declared.m_Span;
    Type repr{"c_int"};
    if (Eat(":"))
    {
        const auto k_ReprStart = Peek().m_Span.m_Start;
        repr = ParseType();
        if (m_Stopped)
        {
            return;
        }
        reprSpan = {k_ReprStart, m_Tokens[m_Position - 1].m_Span.m_End};
    }
    structure.m_Fields.push_back({"repr", repr, reprSpan, false});
    if (Eat("impl"))
    {
        ParseConformanceList(m, Type{structure.m_Name}, k_Declared.m_Span, false, structure.m_TargetConditions,
                             m.m_Structures.size());
        if (m_Stopped)
        {
            return;
        }
    }
    const auto k_Open = Need("{");
    if (m_Stopped)
    {
        return;
    }
    Mark(k_Open, SyntaxLayout::Role::Enum);
    while (!At("}") && Peek().m_Kind != Token::Kind::End)
    {
        const auto k_Member = ParseIdentifier();
        Need("=");
        if (m_Stopped)
        {
            return;
        }
        std::string value;
        if (At("-"))
        {
            Mark(Take(), SyntaxLayout::Role::Prefix);
            value = "-";
        }
        const auto k_Number = Take();
        if (k_Number.m_Kind != Token::Kind::Number)
        {
            Fail("E0003", "a c enum constant takes an integer literal", k_Number.m_Span);
            return;
        }
        value += k_Number.m_Text;
        structure.m_CEnumMembers.push_back({k_Member.m_Text, value, {k_Member.m_Span.m_Start, k_Number.m_Span.m_End}});
        if (!Eat(","))
        {
            break;
        }
    }
    structure.m_Span.m_End = Need("}").m_Span.m_End;
    if (m_Stopped)
    {
        return;
    }
    m.m_Structures.push_back(std::move(structure));
}

void Parser::ParseStructDeclaration(Module& m, Function& f, bool reflectStruct, bool cStruct, bool cUnion,
                                    bool refStruct, bool linearStruct)
{
    Structure structure;
    structure.m_CLayout = cStruct || cUnion;
    structure.m_CUnion = cUnion;
    structure.m_Reflect = reflectStruct;
    structure.m_RefStruct = refStruct;
    structure.m_Linear = linearStruct;
    structure.m_Span.m_Start = f.m_Span.m_Start;
    const auto k_StructureName = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    structure.m_Name = k_StructureName.m_Text;
    Expect(Pending::Kind::Structure, structure.m_Name);
    structure.m_ModuleName = m.m_Name;
    structure.m_PublicSymbol = f.m_PublicSymbol;
    structure.m_TargetConditions = std::move(f.m_TargetConditions);
    AttachBuiltins(structure.m_Annotations, cUnion    ? Annotations::Target::k_CUnion
                                            : cStruct ? Annotations::Target::k_CStruct
                                                      : Annotations::Target::k_Struct);
    if (m_Stopped)
    {
        return;
    }
    if (cUnion)
    {
        RefuseUnattached();
    }
    else
    {
        AttachUserAnnotations(structure.m_UserAnnotations);
    }
    structure.m_Generics = ParseGenericParams();
    if (m_Stopped)
    {
        return;
    }
    if (reflectStruct && !structure.m_Generics.empty())
    {
        Fail("E0901", "reflect of a generic struct is not implemented", k_StructureName.m_Span);
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026)
    {
        if (Eat(":"))
        {
            ParseConformanceList(m, Type{structure.m_Name}, k_StructureName.m_Span, false, structure.m_TargetConditions,
                                 m.m_Structures.size(), false, !cUnion);
            if (m_Stopped)
            {
                return;
            }
        }
        if (At("impl"))
        {
            Fail("E0003", "direct struct conformances use ':', not 'impl'; write 'struct Name: Interface'",
                 Peek().m_Span);
            return;
        }
    }
    else
    {
        if (At(":"))
        {
            // IS1 A2 (D706, D712): the legacy-list code is retired; `:` after a
            // type name is only a c enum representation.
            Fail("E0003", "legacy conformance list (`struct T: I`); write `struct T impl I`", Peek().m_Span);
            return;
        }
        if (Eat("impl"))
        {
            ParseConformanceList(m, Type{structure.m_Name}, k_StructureName.m_Span, false, structure.m_TargetConditions,
                                 m.m_Structures.size());
            if (m_Stopped)
            {
                return;
            }
        }
    }
    const auto k_Open = Need("{");
    if (m_Stopped)
    {
        return;
    }
    Mark(k_Open, SyntaxLayout::Role::Members);
    // RF2.d.2 (F-030): field types may project the struct's params
    // (`B.Device`).
    m_TypeParameterNames.clear();
    for (const auto& g : structure.m_Generics)
    {
        m_TypeParameterNames.push_back(g.m_Name);
    }
    const bool k_GpuRecord = std::any_of(structure.m_Annotations.begin(), structure.m_Annotations.end(),
                                         [](const BuiltinAnnotation& a)
                                         {
                                             return a.m_Space == "layout" && a.m_Name == "gpu";
                                         });
    while (!At("}") && Peek().m_Kind != Token::Kind::End)
    {
        std::vector<UserAnnotation> fieldUsers;
        auto fieldAnnotations = ParseFieldBuiltins(k_GpuRecord, cStruct && !cUnion, !cUnion, &fieldUsers);
        bool package = false;
        const bool k_Visible = ParseVisibility(nullptr, &package);
        auto name = ParseIdentifier();
        Need(":");
        const auto k_FieldType = ParseType();
        if (m_Stopped)
        {
            m_TypeParameterNames.clear();
            return;
        }
        E defaultValue;
        if (At("="))
        { // RF1.a: `name: T = const_expr;` (spec section 9)
            const Span k_EqSpan = Take().m_Span;
            defaultValue = ParseExpression();
            if (m_Stopped)
            {
                m_TypeParameterNames.clear();
                return;
            }
            if (!structure.m_Generics.empty() &&
                (TypeMentionsGeneric(structure.m_Generics, k_FieldType) ||
                 (defaultValue && ExprMentionsGeneric(structure.m_Generics, *defaultValue))))
            {
                m_TypeParameterNames.clear();
                Fail("E0901", "field defaults on a generic struct cannot depend on generic parameters yet", k_EqSpan);
                return;
            }
        }
        auto end = Need(";");
        if (m_Stopped)
        {
            m_TypeParameterNames.clear();
            return;
        }
        structure.m_Fields.push_back({name.m_Text, k_FieldType, {name.m_Span.m_Start, end.m_Span.m_End}, k_Visible});
        structure.m_Fields.back().m_PackageOnly = package;
        structure.m_Fields.back().m_Annotations = std::move(fieldAnnotations);
        structure.m_Fields.back().m_UserAnnotations = std::move(fieldUsers);
        if (defaultValue)
        {
            structure.m_Fields.back().m_HasDefault = true;
            const Span k_At = defaultValue->m_Span;
            m.m_Constants.push_back({DefaultConstantName(structure.m_Name, name.m_Text),
                                     {},
                                     k_FieldType,
                                     std::move(defaultValue),
                                     k_At,
                                     false});
            m.m_Constants.back().m_TargetConditions = structure.m_TargetConditions;
        }
    }
    m_TypeParameterNames.clear();
    structure.m_Span.m_End = Need("}").m_Span.m_End;
    if (m_Stopped)
    {
        return;
    }
    m.m_Structures.push_back(std::move(structure));
}

void Parser::ParseInterfaceMember(Interface& interface)
{
    auto conditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        return;
    }
    if (!conditions.empty())
    {
        Fail("E0122", "target annotations attach to top-level imports and declarations", conditions.front().m_Span);
        return;
    }
    if (Eat("type"))
    {
        RefuseUnattached();
        if (m_Stopped)
        {
            return;
        }
        const size_t k_Head = m_Tokens[m_Position - 1].m_Span.m_Start;
        auto assoc = ParseAssociatedType(false);
        if (m_Stopped)
        {
            return;
        }
        interface.m_Types.push_back(std::move(assoc));
        interface.m_Types.back().m_Head = k_Head;
        return;
    }
    // R4-11 (D1011): `const NAME: T;` (each conformance gives it).
    if (Eat("const"))
    {
        RefuseUnattached();
        if (m_Stopped)
        {
            return;
        }
        AssociatedConst c;
        c.m_Head = m_Tokens[m_Position - 1].m_Span.m_Start;
        const auto k_Name = ParseIdentifier();
        c.m_Name = k_Name.m_Text;
        c.m_Span = k_Name.m_Span;
        Need(":");
        c.m_Type = ParseType();
        if (m_Stopped)
        {
            return;
        }
        if (At("="))
        {
            Fail("E0901",
                 "a default value for an interface constant is not supported; each "
                 "conformance writes `const T." +
                     c.m_Name + ": .. = ..;`",
                 Peek().m_Span);
            return;
        }
        c.m_Span.m_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
        interface.m_Constants.push_back(std::move(c));
        return;
    }
    // DF.3b (D124): `ref type X;` lets a conformance's X borrow.
    if (At("ref") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "type")
    {
        RefuseUnattached();
        if (m_Stopped)
        {
            return;
        }
        const size_t k_Head = m_Tokens[m_Position].m_Span.m_Start;
        Take();
        Take();
        auto assoc = ParseAssociatedType(false);
        if (m_Stopped)
        {
            return;
        }
        interface.m_Types.push_back(std::move(assoc));
        interface.m_Types.back().m_Ref = true;
        interface.m_Types.back().m_Head = k_Head;
        return;
    }
    Function requirement;
    requirement.m_Span = Peek().m_Span;
    const auto k_IsReceiverMod = [](const std::string& w)
    {
        return w == "mut" || w == "move";
    };
    const auto k_ModThenFn = [&](size_t idx) -> bool
    {
        if (m_LanguageMode == LanguageMode::Beta2026)
        {
            while (idx < m_Tokens.size() && k_IsReceiverMod(m_Tokens[idx].m_Text))
            {
                ++idx;
            }
        }
        return idx < m_Tokens.size() && m_Tokens[idx].m_Text == "fn";
    };
    if (m_LanguageMode == LanguageMode::Beta2026 && At("static"))
    {
        size_t t = m_Position + 1;
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "async")
        {
            ++t;
        }
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "unsafe")
        {
            ++t;
        }
        if (k_ModThenFn(t))
        {
            Fail("E0003", "`static fn` is not supported; declare associated functions as `fn Self::name(...)`",
                 Peek().m_Span);
            return;
        }
    }
    bool reqAsync = false;
    if (At("async") && m_Position + 1 < m_Tokens.size() &&
        (k_ModThenFn(m_Position + 1) ||
         (m_Tokens[m_Position + 1].m_Text == "unsafe" &&
          (m_LanguageMode != LanguageMode::Beta2026 || k_ModThenFn(m_Position + 2))) ||
         (m_Tokens[m_Position + 1].m_Text == "gen" && m_Position + 2 < m_Tokens.size() &&
          m_Tokens[m_Position + 2].m_Text == "fn")))
    {
        const Span k_AsyncSpan = Take().m_Span;
        if (At("gen") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")
        {
            Span genSpan = k_AsyncSpan;
            genSpan.m_End = Take().m_Span.m_End;
            FailAsyncGenerator(genSpan, "`async gen fn` has been removed");
            return;
        }
        reqAsync = true;
    }
    requirement.m_UnsafeFunction = Eat("unsafe");
    if (!reqAsync && At("async") && m_Position + 1 < m_Tokens.size() &&
        (k_ModThenFn(m_Position + 1) || (m_Tokens[m_Position + 1].m_Text == "gen" && m_Position + 2 < m_Tokens.size() &&
                                         m_Tokens[m_Position + 2].m_Text == "fn")))
    {
        const Span k_AsyncSpan = Take().m_Span;
        if (At("gen") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")
        {
            Span genSpan = k_AsyncSpan;
            genSpan.m_End = Take().m_Span.m_End;
            FailAsyncGenerator(genSpan, "`async gen fn` has been removed");
            return;
        }
        reqAsync = true;
    }
    if (At("gen") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")
    {
        const Span k_GenSpan = Take().m_Span;
        FailNote("E0901", "`gen fn` has been removed", k_GenSpan,
                 "implement `std::iter::Iterator` with `type Item = ...;` instead");
        return;
    }
    bool reqHasModifier = false;
    if (m_LanguageMode == LanguageMode::Beta2026 && (At("mut") || At("move")) && k_ModThenFn(m_Position))
    {
        const auto k_FirstMod = Take();
        if (At("mut") || At("move"))
        {
            const auto k_SecondMod = Take();
            Fail("E0003",
                 "duplicate or conflicting receiver modifier '" + k_FirstMod.m_Text + " " + k_SecondMod.m_Text +
                     "' before 'fn'",
                 {k_FirstMod.m_Span.m_Start, k_SecondMod.m_Span.m_End});
            return;
        }
        requirement.m_WrittenReceiverMode = k_FirstMod.m_Text == "mut" ? Function::WrittenReceiverMode::Mutable
                                                                       : Function::WrittenReceiverMode::ByValue;
        reqHasModifier = true;
    }
    AttachBuiltins(requirement.m_Annotations, Annotations::Target::k_Function);
    if (m_Stopped)
    {
        return;
    }
    AttachUserAnnotations(requirement.m_UserAnnotations);
    if (m_Stopped)
    {
        return;
    }
    requirement.m_Builtin = std::ranges::any_of(requirement.m_Annotations,
                                                [](const auto& a)
                                                {
                                                    return a.m_Space == "runtime" && a.m_Name == "builtin";
                                                });
    bool taskPolicy = false;
    for (const auto& a : requirement.m_Annotations)
    {
        if (a.m_Space == "task")
        {
            if (!reqAsync)
            {
                Fail("E0801", DirectiveName(a) + " attaches to an async fn", a.m_Span);
                return;
            }
            if (taskPolicy)
            {
                Fail("E0803", "choose either @task::local or @task::no_share", a.m_Span);
                return;
            }
            taskPolicy = true;
        }
        if (a.m_Space == "codegen" && (a.m_Name == "inline" || a.m_Name == "noinline"))
        {
            if (!requirement.m_InlineHint.empty() && requirement.m_InlineHint != a.m_Name)
            {
                Fail("E0803", "choose either @codegen::inline or @codegen::noinline", a.m_Span);
                return;
            }
            requirement.m_InlineHint = a.m_Name;
        }
        if (a.m_Space == "codegen" && a.m_Name == "target_feature" && a.m_Text)
        {
            requirement.m_TargetFeatures.push_back(*a.m_Text);
            requirement.m_TargetFeatures.insert(requirement.m_TargetFeatures.end(), a.m_MoreTexts.begin(),
                                                a.m_MoreTexts.end());
        }
    }
    Need("fn");
    const auto k_Name = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && Eat("::"))
    {
        if (k_Name.m_Text != "Self")
        {
            Fail("E0003", "associated interface functions use `fn Self::name(...)`", k_Name.m_Span);
            return;
        }
        const auto k_Member = MemberName();
        if (m_Stopped)
        {
            return;
        }
        if (reqHasModifier)
        {
            Fail("E0003",
                 "receiver modifier is not allowed on associated interface function `fn Self::" + k_Member.m_Text + "`",
                 requirement.m_Span);
            return;
        }
        requirement.m_AssociatedSyntax = true;
        requirement.m_Name = k_Member.m_Text;
    }
    else
    {
        requirement.m_Name = k_Name.m_Text;
    }
    ParseSignature(requirement);
    if (m_Stopped)
    {
        return;
    }
    for (const auto& param : requirement.m_Parameters)
    {
        if (param.m_HasDefault)
        {
            Fail("E0003", "interface requirements cannot declare parameter defaults", param.m_DefaultSpan);
            return;
        }
    }
    if (!requirement.m_Parameters.empty() && requirement.m_Parameters.back().m_Params)
    {
        Fail("E0901", "a `params` interface requirement is not supported yet", requirement.m_Parameters.back().m_Span);
        return;
    }
    if (requirement.m_ReceiverViewWritten)
    {
        Fail("E0901", "interface requirements cannot declare a receiver view", requirement.m_ReceiverViewSpan);
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && !requirement.m_AssociatedSyntax)
    {
        const bool k_HasPinSelf = !requirement.m_Parameters.empty() && requirement.m_Parameters[0].m_Name == "self" &&
                                  requirement.m_Parameters[0].m_Pinning;
        if (k_HasPinSelf)
        {
            if (reqHasModifier)
            {
                Fail("E0003", "cannot combine receiver modifier with explicit pinned receiver", requirement.m_Span);
                return;
            }
            requirement.m_WrittenReceiverMode = Function::WrittenReceiverMode::Mutable;
        }
        else
        {
            for (const auto& p : requirement.m_Parameters)
            {
                if (p.m_Name == "self")
                {
                    Fail("E0003",
                         "implicit receiver already provides `self`; omit explicit `self` parameter and use `fn`, "
                         "`mut fn`, or `move fn`",
                         p.m_Span);
                    return;
                }
            }
            if (requirement.m_WrittenReceiverMode == Function::WrittenReceiverMode::None)
            {
                requirement.m_WrittenReceiverMode = Function::WrittenReceiverMode::Shared;
            }
            Parameter selfParam;
            selfParam.m_Name = "self";
            selfParam.m_Span = requirement.m_Span;
            switch (requirement.m_WrittenReceiverMode)
            {
            case Function::WrittenReceiverMode::Shared:
                selfParam.m_Type = Type::Compose(Type::Form::SharedReference, Type{"Self"});
                break;
            case Function::WrittenReceiverMode::Mutable:
                selfParam.m_Type = Type::Compose(Type::Form::MutableReference, Type{"Self"});
                break;
            case Function::WrittenReceiverMode::ByValue:
                selfParam.m_Type = Type{"Self"};
                break;
            case Function::WrittenReceiverMode::None:
            case Function::WrittenReceiverMode::FieldView:
                break;
            }
            requirement.m_Parameters.insert(requirement.m_Parameters.begin(), std::move(selfParam));
        }
    }
    if (At("{"))
    {
        requirement.m_Body = ParseBlock();
        if (m_Stopped)
        {
            return;
        }
        requirement.m_HasDefaultBody = true;
        requirement.m_Span.m_End = requirement.m_Body->m_Span.m_End;
    }
    else if (At("=>"))
    {
        requirement.m_Body = ParseExpressionBody(requirement);
        if (m_Stopped)
        {
            return;
        }
        requirement.m_HasDefaultBody = true;
        requirement.m_Span.m_End = requirement.m_Body->m_Span.m_End;
    }
    else
    {
        requirement.m_Span.m_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
    }
    requirement.m_AsyncFunction = reqAsync;
    // A requirement's `<T>` scopes its own signature/body, keeping
    // interface generics.
    m_TypeParameterNames.clear();
    for (const auto& g : interface.m_Generics)
    {
        m_TypeParameterNames.push_back(g.m_Name);
    }
    interface.m_Requirements.push_back(std::move(requirement));
}

void Parser::ParseInterfaceDeclaration(Module& m, Function& f, bool unsafeInterface)
{
    Interface interface;
    AttachBuiltins(interface.m_Annotations, Annotations::Target::k_Interface);
    if (m_Stopped)
    {
        return;
    }
    interface.m_UnsafeInterface = unsafeInterface;
    interface.m_Span.m_Start = f.m_Span.m_Start;
    interface.m_Name = ParseIdentifier().m_Text;
    interface.m_ModuleName = m.m_Name;
    interface.m_PublicSymbol = f.m_PublicSymbol;
    interface.m_TargetConditions = std::move(f.m_TargetConditions);
    interface.m_Generics = ParseGenericParams();
    if (m_Stopped)
    {
        return;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && Eat(":"))
    {
        if (At("{"))
        {
            Fail("E0003", "expected at least one parent interface after ':'", Peek().m_Span);
            return;
        }
        do
        {
            Interface::ParentInterface parent;
            parent.m_Span.m_Start = Peek().m_Span.m_Start;
            parent.m_Type = ParseType();
            if (m_Stopped)
            {
                return;
            }
            parent.m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
            if (At("("))
            {
                Fail("E0003", "field delegation is only valid in a struct conformance list, not on an interface parent",
                     Peek().m_Span);
                return;
            }
            if (At("+"))
            {
                Fail("E0003", "separate interface parents with ',', not '+'", Peek().m_Span);
                return;
            }
            interface.m_Parents.push_back(std::move(parent));
        } while (Eat(","));
    }
    const size_t k_Open = m_Position;
    const auto k_Lbrace = Need("{");
    if (m_Stopped)
    {
        return;
    }
    Mark(k_Lbrace, SyntaxLayout::Role::Members);
    while (!At("}") && Peek().m_Kind != Token::Kind::End)
    {
        const size_t k_MemberStart = m_Position;
        ParseInterfaceMember(interface);
        if (m_Stopped)
        {
            // c2 slice 4: a failed member resyncs to the next one; the
            // interface stays poisoned so impls and uses of it stay quiet.
            m_Builtins.clear();
            m_UserAnnotations.clear();
            m_TypeParameterNames.clear();
            for (const auto& g : interface.m_Generics)
            {
                m_TypeParameterNames.push_back(g.m_Name);
            }
            if (RecoverMember(k_Open, k_MemberStart) == Recovery::Propagate)
            {
                return;
            }
            m_Stopped = false;
            interface.m_Poisoned = interface.m_Placeholder = true;
        }
    }
    m_TypeParameterNames.clear();
    // An interface cut off by the end of input stays by name, poisoned (D227).
    if (!At("}"))
    {
        interface.m_Poisoned = interface.m_Placeholder = true;
    }
    m.m_Interfaces.push_back(std::move(interface));
    const auto k_Rbrace = Need("}");
    if (m_Stopped)
    {
        return;
    }
    m.m_Interfaces.back().m_Span.m_End = k_Rbrace.m_Span.m_End;
}

} // namespace Agni::SyntaxInternal
