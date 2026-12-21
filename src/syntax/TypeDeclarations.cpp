#include <algorithm>
#include <cstddef>
#include <string>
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

void Parser::ParseConstDeclaration(Module& m, Function& f)
{
    bool assocConst = false;
    auto name = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    if (At("."))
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
    if (At(".") || At("::"))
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
            if (!structure.m_Generics.empty())
            {
                m_TypeParameterNames.clear();
                Fail("E0901", "field defaults on a generic struct are not supported yet", Peek().m_Span);
                return;
            }
            Take();
            defaultValue = ParseExpression();
            if (m_Stopped)
            {
                m_TypeParameterNames.clear();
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
    if (Eat("type"))
    {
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
    bool reqAsync = false;
    if (At("async") && m_Position + 1 < m_Tokens.size() &&
        (m_Tokens[m_Position + 1].m_Text == "fn" || m_Tokens[m_Position + 1].m_Text == "unsafe" ||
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
        (m_Tokens[m_Position + 1].m_Text == "fn" ||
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
    if (At("gen") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")
    {
        const Span k_GenSpan = Take().m_Span;
        FailNote("E0901", "`gen fn` has been removed", k_GenSpan,
                 "implement `std::iter::Iterator` with `type Item = ...;` instead");
        return;
    }
    Need("fn");
    const auto k_Name = ParseIdentifier();
    if (m_Stopped)
    {
        return;
    }
    requirement.m_Name = k_Name.m_Text;
    ParseSignature(requirement);
    if (m_Stopped)
    {
        return;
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
