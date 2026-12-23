#include "sema/passes/FunctionSignatures.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/Visibility.hpp"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/BorrowedResults.hpp"
#include "sema/body/NumericLiterals.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/Owner.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/passes/MethodSignatures.hpp"
#include "sema/passes/ResultBorrows.hpp"
#include "sema/passes/RuntimeSignatures.hpp"
#include "sema/passes/Signatures.hpp"
#include "sema/passes/Units.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/Facts.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
auto FirstGenericParameterName(const Program& program, const Type& t) -> std::optional<std::string>
{
    if (t.m_Form == Type::Form::Parameter)
    {
        return t.m_Name.Str();
    }
    if (t.m_Params)
    {
        for (const auto& param : *t.m_Params)
        {
            if (auto found = FirstGenericParameterName(program, param))
            {
                return found;
            }
        }
    }
    if (t.m_Form == Type::Form::Named && t.m_Traits && t.m_Traits->m_Parametric)
    {
        const std::vector<Type>* args = nullptr;
        if (const auto k_S = program.m_Structures->find(t.m_Name.Str()); k_S != program.m_Structures->end())
        {
            args = &k_S->second->m_InstanceArgs;
        }
        else if (const auto k_E = program.m_Enumerations->find(t.m_Name); k_E != program.m_Enumerations->end())
        {
            args = &k_E->second->m_InstanceArgs;
        }
        if (args)
        {
            for (const auto& arg : *args)
            {
                if (auto found = FirstGenericParameterName(program, arg))
                {
                    return found;
                }
            }
        }
    }
    if (t.m_Element)
    {
        if (auto found = FirstGenericParameterName(program, *t.m_Element))
        {
            return found;
        }
    }
    if (t.m_Error)
    {
        if (auto found = FirstGenericParameterName(program, *t.m_Error))
        {
            return found;
        }
    }
    return std::nullopt;
}

auto FlattenDefaultPath(const Expr& e, std::string& path, std::shared_ptr<const TypeArguments>& typeArgs,
                        bool& typeArgsOnType) -> bool
{
    if (e.m_Parenthesized)
    {
        return false;
    }
    if (e.m_Kind == Expr::Kind::Name && e.m_Args.empty())
    {
        path = e.m_Text;
        typeArgs = e.m_TypeArgs;
        typeArgsOnType = e.m_TypeArgsOnType;
        return !path.empty();
    }
    if (e.m_Kind == Expr::Kind::Member && e.m_Args.size() == 1 && e.m_Args[0] && !e.m_TypeArgs)
    {
        if (!FlattenDefaultPath(*e.m_Args[0], path, typeArgs, typeArgsOnType))
        {
            return false;
        }
        if (typeArgs)
        {
            typeArgsOnType = true;
        }
        path += '.';
        path += e.m_Text;
        return true;
    }
    return false;
}

auto MakeDefaultInt(Wide value, const Type& target, Span span, Expr::Literal literal = Expr::Literal::Number)
    -> std::shared_ptr<Expr>
{
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Integer;
    expr->m_Literal = literal;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_Constant = value;
    expr->m_Text = WideDecimal(value);
    return expr;
}

auto MakeDefaultBool(bool value, const Type& target, Span span) -> std::shared_ptr<Expr>
{
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Boolean;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_Constant = Wide(value ? 1 : 0);
    expr->m_Text = value ? "true" : "false";
    return expr;
}

auto MakeDefaultFloat(double value, const Type& target, Span span, std::string text) -> std::shared_ptr<Expr>
{
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Float;
    expr->m_Literal = Expr::Literal::Number;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_FloatingConstant = value;
    expr->m_Text = std::move(text);
    return expr;
}

auto MakeDefaultText(std::string text, const Type& target, Span span) -> std::shared_ptr<Expr>
{
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Integer;
    expr->m_Literal = Expr::Literal::Text;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_Text = std::move(text);
    return expr;
}

auto MakeDefaultNull(const Type& target, Span span) -> std::shared_ptr<Expr>
{
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Null;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_Text = "null";
    return expr;
}

auto CloneDefaultExprNode(const Expr& src) -> E
{
    auto copy = MakeExpr();
    copy->m_Kind = src.m_Kind;
    copy->m_Literal = src.m_Literal;
    copy->m_Span = src.m_Span;
    copy->m_Type = src.m_Type;
    copy->m_Constant = src.m_Constant;
    copy->m_FloatingConstant = src.m_FloatingConstant;
    copy->m_Symbol = src.m_Symbol;
    copy->m_Text = src.m_Text;
    copy->m_LinkName = src.m_LinkName;
    copy->m_FieldNames = src.m_FieldNames;
    copy->m_FieldIndices = src.m_FieldIndices;
    copy->m_RestDefaults = src.m_RestDefaults;
    copy->m_ModuleSegments = src.m_ModuleSegments;
    copy->m_TypeLevelPath = src.m_TypeLevelPath;
    copy->m_Count = src.m_Count;
    copy->m_UpdateBase = src.m_UpdateBase ? CloneDefaultExprNode(*src.m_UpdateBase) : E{};
    copy->m_UpdateBaseSpan = src.m_UpdateBaseSpan;
    copy->m_Args.reserve(src.m_Args.size());
    for (const auto& arg : src.m_Args)
    {
        copy->m_Args.push_back(arg ? CloneDefaultExprNode(*arg) : E{});
    }
    return copy;
}

auto MakeDefaultPresent(const std::shared_ptr<Expr>& inner, const Type& target, Span span) -> std::shared_ptr<Expr>
{
    const AstArenaPauseGuard k_Pause;
    auto child = CloneDefaultExprNode(*inner);
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Present;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_Args.push_back(std::move(child));
    return expr;
}

auto IsCompositeDefaultType(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Array || t.m_Form == Type::Form::Optional || t.m_Form == Type::Form::Tuple ||
           (t.m_Form == Type::Form::Named && t.Bits() == 0);
}

auto IsCompositeDefaultExpr(const Expr& e) -> bool
{
    return e.m_Kind == Expr::Kind::Initializer || e.m_Kind == Expr::Kind::ArrayLiteral ||
           e.m_Kind == Expr::Kind::ArrayRepeat || e.m_Kind == Expr::Kind::Variant || e.m_Kind == Expr::Kind::Present ||
           e.m_Kind == Expr::Kind::Null;
}

auto MakeDefaultConstRef(const Constant& constant, const Module& targetMod, const std::string& member,
                         const Type& valueType, Span span) -> std::shared_ptr<Expr>
{
    auto ref = std::make_shared<Expr>();
    ref->m_Kind = Expr::Kind::Name;
    ref->m_Span = span;
    ref->m_Type = valueType;
    ref->m_Text = member;
    ref->m_LinkName =
        constant.m_LinkName.empty() ? ("agni_const_" + targetMod.m_Name + '$' + member) : constant.m_LinkName;
    return ref;
}

auto CloneCheckedDefaultLeaf(const Expr& cExpr, const Type& target, Span defaultSpan) -> std::shared_ptr<Expr>
{
    if (cExpr.m_Constant)
    {
        if (target.m_Form == Type::Form::Named && target.m_Name == "bool")
        {
            return MakeDefaultBool(*cExpr.m_Constant != 0, target, defaultSpan);
        }
        if (target.m_Form == Type::Form::Named && target.Character())
        {
            return MakeDefaultInt(*cExpr.m_Constant, target, defaultSpan, Expr::Literal::Char);
        }
        return MakeDefaultInt(*cExpr.m_Constant, target, defaultSpan);
    }
    if (cExpr.m_FloatingConstant)
    {
        std::string text = cExpr.m_Text.empty() ? std::to_string(*cExpr.m_FloatingConstant) : cExpr.m_Text;
        return MakeDefaultFloat(*cExpr.m_FloatingConstant, target, defaultSpan, std::move(text));
    }
    if (cExpr.m_Kind == Expr::Kind::Integer && cExpr.m_Literal == Expr::Literal::Text && target.StringView())
    {
        return MakeDefaultText(cExpr.m_Text, target, defaultSpan);
    }
    if (cExpr.m_Kind == Expr::Kind::Variant && cExpr.m_Args.empty() && cExpr.m_Symbol >= 0)
    {
        auto copy = std::make_shared<Expr>();
        copy->m_Kind = Expr::Kind::Variant;
        copy->m_Span = defaultSpan;
        copy->m_Type = target;
        copy->m_Symbol = cExpr.m_Symbol;
        copy->m_Text = cExpr.m_Text;
        return copy;
    }
    if (cExpr.m_Kind == Expr::Kind::PointerMethod && cExpr.m_Text == "distinct_repr" && cExpr.m_Args.size() == 1 &&
        cExpr.m_Args[0] && cExpr.m_Args[0]->m_Constant)
    {
        return MakeDefaultInt(*cExpr.m_Args[0]->m_Constant, target, defaultSpan);
    }
    return nullptr;
}

auto MakeDefaultVariant(const Enumeration& en, size_t variantIndex, const Type& target, Span span)
    -> std::shared_ptr<Expr>
{
    auto expr = std::make_shared<Expr>();
    expr->m_Kind = Expr::Kind::Variant;
    expr->m_Span = span;
    expr->m_Type = target;
    expr->m_Symbol = static_cast<int>(variantIndex);
    expr->m_Text = en.m_Name + '.' + en.m_Variants[variantIndex].m_Name;
    return expr;
}

auto ResolveCEnumDefaultValue(const Structure& st, const Structure::CEnumMember& member, Source& diagSource, Span span)
    -> std::optional<Wide>
{
    if (st.m_Fields.empty())
    {
        return std::nullopt;
    }
    const bool k_Negative = member.m_Value.starts_with('-');
    Expr lit;
    lit.m_Kind = Expr::Kind::Integer;
    lit.m_Span = span;
    lit.m_Text = k_Negative ? member.m_Value.substr(1) : member.m_Value;
    const auto k_Val = IntegerLiteralValue(lit, st.m_Fields[0].m_Type, k_Negative, nullptr);
    if (!k_Val)
    {
        (void)FailNonThrowing(diagSource, "E0102",
                              "c enum member '" + st.m_Name + "::" + member.m_Name + "' is outside the range of '" +
                                  DisplayType(st.m_Fields[0].m_Type) + "'",
                              span);
        return std::nullopt;
    }
    return k_Val;
}

auto ResolveEnumVariantDefault(const Enumeration& en, const std::string& tag, const Type& target, Source& diagSource,
                               Span span, std::shared_ptr<Expr>& out) -> SemaBailKind
{
    if (en.m_Type != target)
    {
        return FailNonThrowing(diagSource, "E0102",
                               "parameter default has type '" + DisplayType(en.m_Type) + "', expected '" +
                                   DisplayType(target) + "'",
                               span);
    }
    for (size_t i = 0; i < en.m_Variants.size(); ++i)
    {
        const auto& variant = en.m_Variants[i];
        if (variant.m_Name != tag)
        {
            continue;
        }
        if (variant.m_Inactive)
        {
            return FailNonThrowing(diagSource, "E0100", "enum variant '" + tag + "' is inactive in this configuration",
                                   span);
        }
        if (!variant.m_Fields.empty())
        {
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default enum variant '" + tag + "' cannot carry a payload", span);
        }
        out = MakeDefaultVariant(en, i, target, span);
        return SemaBailKind::None;
    }
    return FailNonThrowing(diagSource, "E0100", "unknown enum variant '" + tag + "'", span);
}

auto ResolveCEnumMemberDefault(const Structure& st, const std::string& memberName, const Type& target,
                               Source& diagSource, Span span, std::shared_ptr<Expr>& out) -> SemaBailKind
{
    if (st.m_Poisoned || st.m_Fields.empty())
    {
        return SemaBailKind::Poisoned;
    }
    if (st.m_Type != target)
    {
        return FailNonThrowing(diagSource, "E0102",
                               "parameter default has type '" + DisplayType(st.m_Type) + "', expected '" +
                                   DisplayType(target) + "'",
                               span);
    }
    for (const auto& member : st.m_CEnumMembers)
    {
        if (member.m_Name == memberName)
        {
            const auto k_Val = ResolveCEnumDefaultValue(st, member, diagSource, span);
            if (!k_Val)
            {
                return SemaBailKind::Poisoned;
            }
            out = MakeDefaultInt(*k_Val, target, span);
            return SemaBailKind::None;
        }
    }
    return FailNonThrowing(diagSource, "E0100", "c enum '" + st.m_Name + "' has no constant '" + memberName + "'",
                           span);
}

auto ResolveDefaultExpr(Program& program, Unit& exprUnit, Source& diagSource, const Function* ownerFn, const Expr& expr,
                        const Type& target, Span defaultSpan, std::set<const Constant*>& visited,
                        std::shared_ptr<Expr>& out) -> SemaBailKind
{
    if (target.m_Form == Type::Form::Optional && target.m_Element && target.m_Element->m_Form != Type::Form::Optional &&
        expr.m_Kind != Expr::Kind::Null && expr.m_Kind != Expr::Kind::Name && expr.m_Kind != Expr::Kind::Member)
    {
        std::shared_ptr<Expr> innerOut;
        if (const auto k_Bail = ResolveDefaultExpr(program, exprUnit, diagSource, ownerFn, expr, *target.m_Element,
                                                   defaultSpan, visited, innerOut);
            k_Bail != SemaBailKind::None)
        {
            return k_Bail;
        }
        out = MakeDefaultPresent(innerOut, target, defaultSpan);
        return SemaBailKind::None;
    }
    if (expr.m_Kind == Expr::Kind::Unary && expr.m_Text == "-")
    {
        if (expr.m_Args.size() != 1 || !expr.m_Args[0])
        {
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default must be a constant literal, null, payload-free enum variant, "
                                   "or named constant",
                                   defaultSpan);
        }
        const Expr& inner = *expr.m_Args[0];
        if (inner.m_Kind == Expr::Kind::Integer && inner.m_Literal == Expr::Literal::Number)
        {
            if (target.m_Form == Type::Form::Named && target.Integer())
            {
                const auto k_Val = IntegerLiteralValue(inner, target, true, nullptr);
                if (!k_Val)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default integer literal is outside the range of '" +
                                               DisplayType(target) + "'",
                                           defaultSpan);
                }
                out = MakeDefaultInt(*k_Val, target, defaultSpan);
                return SemaBailKind::None;
            }
            if (target.m_Form == Type::Form::Named && target.Floating())
            {
                const auto k_Val = FloatingLiteralValue(program, inner, target, nullptr);
                if (!k_Val)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default numeric literal is outside the range of '" +
                                               DisplayType(target) + "'",
                                           defaultSpan);
                }
                out = MakeDefaultFloat(-*k_Val, target, defaultSpan, '-' + inner.m_Text);
                return SemaBailKind::None;
            }
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default integer literal cannot initialize parameter of type '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        }
        if (inner.m_Kind == Expr::Kind::Float)
        {
            if (target.m_Form == Type::Form::Named && target.Floating())
            {
                const auto k_Val = FloatingLiteralValue(program, inner, target, nullptr);
                if (!k_Val)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default floating literal is outside the range of '" +
                                               DisplayType(target) + "'",
                                           defaultSpan);
                }
                out = MakeDefaultFloat(-*k_Val, target, defaultSpan, '-' + inner.m_Text);
                return SemaBailKind::None;
            }
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default float literal requires a floating-point parameter type, got '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        }
        return FailNonThrowing(diagSource, "E0102",
                               "parameter default must be a constant literal, null, payload-free enum variant, or "
                               "named constant",
                               defaultSpan);
    }

    if (expr.m_Kind == Expr::Kind::Integer)
    {
        switch (expr.m_Literal)
        {
        case Expr::Literal::Number:
            if (target.m_Form == Type::Form::Named && target.Integer())
            {
                const auto k_Val = IntegerLiteralValue(expr, target, false, nullptr);
                if (!k_Val)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default integer literal is outside the range of '" +
                                               DisplayType(target) + "'",
                                           defaultSpan);
                }
                out = MakeDefaultInt(*k_Val, target, defaultSpan);
                return SemaBailKind::None;
            }
            if (target.m_Form == Type::Form::Named && target.Floating())
            {
                const auto k_Val = FloatingLiteralValue(program, expr, target, nullptr);
                if (!k_Val)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default numeric literal is outside the range of '" +
                                               DisplayType(target) + "'",
                                           defaultSpan);
                }
                out = MakeDefaultFloat(*k_Val, target, defaultSpan, expr.m_Text);
                return SemaBailKind::None;
            }
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default integer literal cannot initialize parameter of type '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        case Expr::Literal::Char:
            if (!(target.m_Form == Type::Form::Named && target.Character()))
            {
                return FailNonThrowing(diagSource, "E0102",
                                       "parameter default char literal requires parameter type 'char', got '" +
                                           DisplayType(target) + "'",
                                       defaultSpan);
            }
            if (const auto k_Val = IntegerLiteralValue(expr, Type{"u32"}, false, nullptr))
            {
                out = MakeDefaultInt(*k_Val, target, defaultSpan, Expr::Literal::Char);
                return SemaBailKind::None;
            }
            return FailNonThrowing(diagSource, "E0102", "parameter default char literal is out of range", defaultSpan);
        case Expr::Literal::Byte:
            if (!(target.m_Form == Type::Form::Named && target.m_Name == "u8"))
            {
                return FailNonThrowing(diagSource, "E0102",
                                       "parameter default byte literal requires parameter type 'u8', got '" +
                                           DisplayType(target) + "'",
                                       defaultSpan);
            }
            if (const auto k_Val = IntegerLiteralValue(expr, target, false, nullptr))
            {
                out = MakeDefaultInt(*k_Val, target, defaultSpan, Expr::Literal::Byte);
                return SemaBailKind::None;
            }
            return FailNonThrowing(diagSource, "E0102", "parameter default byte literal is out of range for 'u8'",
                                   defaultSpan);
        case Expr::Literal::Text:
            if (!target.StringView())
            {
                return FailNonThrowing(diagSource, "E0102",
                                       "parameter default string literal requires parameter type 'StringView', got '" +
                                           DisplayType(target) + "'",
                                       defaultSpan);
            }
            out = MakeDefaultText(expr.m_Text, target, defaultSpan);
            return SemaBailKind::None;
        case Expr::Literal::Bytes:
        case Expr::Literal::CText:
        case Expr::Literal::WText:
        case Expr::Literal::DirEntries:
            return FailNonThrowing(diagSource, "E0102", "unsupported literal kind in parameter default", defaultSpan);
        }
    }

    if (expr.m_Kind == Expr::Kind::Float)
    {
        if (!(target.m_Form == Type::Form::Named && target.Floating()))
        {
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default float literal requires a floating-point parameter type, got '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        }
        const auto k_Val = FloatingLiteralValue(program, expr, target, nullptr);
        if (!k_Val)
        {
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default floating literal is outside the range of '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        }
        out = MakeDefaultFloat(*k_Val, target, defaultSpan, expr.m_Text);
        return SemaBailKind::None;
    }

    if (expr.m_Kind == Expr::Kind::Boolean)
    {
        if (!(target.m_Form == Type::Form::Named && target.m_Name == "bool"))
        {
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default bool literal requires parameter type 'bool', got '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        }
        out = MakeDefaultBool(expr.m_Text == "true", target, defaultSpan);
        return SemaBailKind::None;
    }

    if (expr.m_Kind == Expr::Kind::Null)
    {
        if (target.m_Form != Type::Form::Optional)
        {
            return FailNonThrowing(diagSource, "E0102",
                                   "parameter default 'null' requires an optional parameter type, got '" +
                                       DisplayType(target) + "'",
                                   defaultSpan);
        }
        out = MakeDefaultNull(target, defaultSpan);
        return SemaBailKind::None;
    }

    if (expr.m_Kind == Expr::Kind::Variant)
    {
        if (!expr.m_Args.empty())
        {
            return FailNonThrowing(diagSource, "E0102", "parameter default enum variant cannot carry a payload",
                                   defaultSpan);
        }
        if (expr.m_Text.empty() || expr.m_Text[0] != '.')
        {
            return FailNonThrowing(diagSource, "E0102", "invalid enum variant in parameter default", defaultSpan);
        }
        const std::string k_Tag = expr.m_Text.substr(1);
        if (target.m_Form == Type::Form::Named)
        {
            if (const auto k_EnIt = program.m_Enumerations->find(target.m_Name);
                k_EnIt != program.m_Enumerations->end())
            {
                if (k_EnIt->second->m_Poisoned)
                {
                    return SemaBailKind::Poisoned;
                }
                return ResolveEnumVariantDefault(*k_EnIt->second, k_Tag, target, diagSource, defaultSpan, out);
            }
            if (const auto k_StIt = program.m_Structures->find(target.m_Name);
                k_StIt != program.m_Structures->end() && k_StIt->second->m_CEnum)
            {
                if (k_StIt->second->m_Poisoned || k_StIt->second->m_Fields.empty())
                {
                    return SemaBailKind::Poisoned;
                }
                return ResolveCEnumMemberDefault(*k_StIt->second, k_Tag, target, diagSource, defaultSpan, out);
            }
        }
        return FailNonThrowing(diagSource, "E0102",
                               "contextual enum variant default requires an enum parameter type, got '" +
                                   DisplayType(target) + "'",
                               defaultSpan);
    }

    std::string path;
    std::shared_ptr<const TypeArguments> typeArgs;
    bool typeArgsOnType = false;
    if (FlattenDefaultPath(expr, path, typeArgs, typeArgsOnType))
    {
        const auto k_Root = path.substr(0, path.find('.'));
        if (ownerFn)
        {
            if (k_Root == "self")
            {
                return FailNonThrowing(diagSource, "E0102", "parameter default cannot reference 'self'", defaultSpan);
            }
            for (const auto& param : ownerFn->m_Parameters)
            {
                if (param.m_Name == k_Root)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default cannot reference parameter '" + k_Root + "'",
                                           defaultSpan);
                }
            }
        }

        const Module* targetMod = &exprUnit.m_Module;
        std::string member = path;
        if (const auto k_Selected = FindModuleMember(program, exprUnit, path))
        {
            targetMod = k_Selected->first;
            member = k_Selected->second;
        }

        // 1. Named constant (local, imported, or associated `Type.CONST`).
        if (const Constant* constant = LookupConstantOrAbort(*targetMod, member))
        {
            if (targetMod != &exprUnit.m_Module && !constant->m_PublicSymbol)
            {
                return FailNonThrowing(diagSource, "E0111",
                                       "constant '" + path + "' is private to module " + targetMod->m_Name,
                                       defaultSpan);
            }
            RequireVisibleMember(program, exprUnit, *targetMod, member, path, defaultSpan);
            if (HasThreadBail())
            {
                return CurrentThreadBail();
            }
            if (constant->m_Poisoned || constant->m_Placeholder)
            {
                return SemaBailKind::Poisoned;
            }
            Unit* constUnit = FindDeclaringUnit(program, *targetMod);
            if (!constUnit || !constant->m_Expr)
            {
                return FailNonThrowing(diagSource, "E0102",
                                       "constant '" + path + "' is not a supported parameter default value",
                                       defaultSpan);
            }
            Type constType = constant->m_Type;
            if (constant->m_Late && !constUnit->m_SnapshotHydrated)
            {
                const ScopedUnitVisit k_Visiting(program, constUnit);
                constType = ResolveType(program, *constUnit, constant->m_Type, constant->m_Span);
                if (HasThreadBail())
                {
                    return CurrentThreadBail();
                }
            }
            Type valueType = target;
            std::vector<Type> optWrappers;
            while (valueType.m_Form == Type::Form::Optional && valueType.m_Element && valueType != constType)
            {
                optWrappers.push_back(valueType);
                valueType = *valueType.m_Element;
            }
            if (constType != valueType)
            {
                return FailNonThrowing(diagSource, "E0102",
                                       "parameter default constant '" + path + "' has type '" + DisplayType(constType) +
                                           "', expected '" + DisplayType(target) + "'",
                                       defaultSpan);
            }
            const auto k_WrapOptionals = [&](std::shared_ptr<Expr> value) -> std::shared_ptr<Expr>
            {
                for (auto it = optWrappers.rbegin(); it != optWrappers.rend(); ++it)
                {
                    value = MakeDefaultPresent(value, *it, defaultSpan);
                }
                return value;
            };
            const Expr& cExpr = *constant->m_Expr;
            if (auto leaf = CloneCheckedDefaultLeaf(cExpr, valueType, defaultSpan))
            {
                out = k_WrapOptionals(std::move(leaf));
                return SemaBailKind::None;
            }
            if (cExpr.m_Kind == Expr::Kind::Null && constType.m_Form == Type::Form::Optional)
            {
                out = k_WrapOptionals(MakeDefaultNull(valueType, defaultSpan));
                return SemaBailKind::None;
            }
            if (cExpr.m_Kind == Expr::Kind::Present && cExpr.m_Args.size() == 1 && cExpr.m_Args[0] &&
                constType.m_Form == Type::Form::Optional && constType.m_Element)
            {
                if (const auto k_InnerLeaf =
                        CloneCheckedDefaultLeaf(*cExpr.m_Args[0], *constType.m_Element, defaultSpan))
                {
                    out = k_WrapOptionals(MakeDefaultPresent(k_InnerLeaf, valueType, defaultSpan));
                    return SemaBailKind::None;
                }
            }
            if (IsCompositeDefaultType(valueType) && IsCompositeDefaultExpr(cExpr))
            {
                auto ref = MakeDefaultConstRef(*constant, *targetMod, member, valueType, defaultSpan);
                out = k_WrapOptionals(std::move(ref));
                return SemaBailKind::None;
            }
            if (constant->m_Late && !constUnit->m_SnapshotHydrated)
            {
                if (!visited.insert(constant).second)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "cyclic constant dependency in parameter default '" + path + "'",
                                           defaultSpan);
                }
                const ScopedUnitVisit k_Visiting(program, constUnit);
                Source& nestedSource = constUnit->m_Source ? *constUnit->m_Source : diagSource;
                const Span k_NestedSpan =
                    constUnit->m_Source && cExpr.m_Span.m_End > cExpr.m_Span.m_Start ? cExpr.m_Span : defaultSpan;
                std::shared_ptr<Expr> resolved;
                const auto k_Bail = ResolveDefaultExpr(program, *constUnit, nestedSource, nullptr, cExpr, constType,
                                                       k_NestedSpan, visited, resolved);
                visited.erase(constant);
                if (k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (resolved)
                {
                    resolved->m_Span = defaultSpan;
                }
                out = k_WrapOptionals(std::move(resolved));
                return SemaBailKind::None;
            }
            return FailNonThrowing(diagSource, "E0102",
                                   "constant '" + path + "' is not a supported parameter default value", defaultSpan);
        }

        // 2. Reject references to static / global storage.
        for (const auto& g : targetMod->m_Globals)
        {
            if (g.m_Name == member)
            {
                if (g.m_MutableBinding)
                {
                    return FailNonThrowing(diagSource, "E0102",
                                           "parameter default cannot reference mutable storage '" + path + "'",
                                           defaultSpan);
                }
                return FailNonThrowing(diagSource, "E0102",
                                       "parameter default cannot reference non-constant global '" + path + "'",
                                       defaultSpan);
            }
        }

        // 3. Qualified enum variant or C enum member (`Direction::north`, `mod::Direction::north`, `CEnum::ok`).
        if (const auto k_LastDot = path.rfind('.'); k_LastDot != std::string::npos)
        {
            const std::string k_OwnerPath = path.substr(0, k_LastDot);
            const std::string k_MemberName = path.substr(k_LastDot + 1);
            Module* ownerMod = &exprUnit.m_Module;
            std::string ownerMember = k_OwnerPath;
            if (const auto k_Selected = FindModuleMember(program, exprUnit, k_OwnerPath))
            {
                ownerMod = k_Selected->first;
                ownerMember = k_Selected->second;
            }
            std::string typeKey = ownerMod->m_Name + '.' + ownerMember;
            if (FindAlias(*ownerMod, ownerMember))
            {
                Type written{k_OwnerPath};
                if (typeArgs && typeArgsOnType)
                {
                    written.m_Args = typeArgs;
                }
                const Type k_Resolved = ResolveType(program, exprUnit, written, defaultSpan);
                if (HasThreadBail())
                {
                    return CurrentThreadBail();
                }
                if (k_Resolved.m_Form == Type::Form::Named)
                {
                    typeKey = k_Resolved.m_Name.Str();
                }
            }
            const bool k_WrapEnumOpt = target.m_Form == Type::Form::Optional && target.m_Element &&
                                       target.m_Element->m_Form != Type::Form::Optional;
            const Type& enumTarget = k_WrapEnumOpt ? *target.m_Element : target;
            if (const auto k_EnIt = program.m_Enumerations->find(typeKey); k_EnIt != program.m_Enumerations->end())
            {
                const Enumeration* en = k_EnIt->second;
                if (en->m_ModuleName != exprUnit.m_Module.m_Name && !en->m_PublicSymbol)
                {
                    return FailNonThrowing(diagSource, "E0111",
                                           "enum '" + k_OwnerPath + "' is private to module " + en->m_ModuleName,
                                           defaultSpan);
                }
                if (const auto k_EnUnit = FindDeclaringUnit(program, *ownerMod))
                {
                    RequireVisibleMember(program, exprUnit, k_EnUnit->m_Module, ownerMember, k_OwnerPath, defaultSpan);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                if (en->m_Poisoned)
                {
                    return SemaBailKind::Poisoned;
                }
                if (!en->m_Generics.empty())
                {
                    if (typeArgs && typeArgsOnType)
                    {
                        Type written{k_OwnerPath};
                        written.m_Args = std::move(typeArgs);
                        const Type k_Instance = ResolveType(program, exprUnit, written, defaultSpan);
                        if (HasThreadBail())
                        {
                            return CurrentThreadBail();
                        }
                        if (const auto k_InstIt = program.m_Enumerations->find(k_Instance.m_Name);
                            k_InstIt != program.m_Enumerations->end())
                        {
                            en = k_InstIt->second;
                        }
                    }
                    else if (enumTarget.m_Form == Type::Form::Named)
                    {
                        if (const auto k_TargetIt = program.m_Enumerations->find(enumTarget.m_Name);
                            k_TargetIt != program.m_Enumerations->end() && k_TargetIt->second->m_InstanceOf == en)
                        {
                            en = k_TargetIt->second;
                        }
                        else
                        {
                            return FailNonThrowing(diagSource, "E0102",
                                                   "generic enum '" + k_OwnerPath +
                                                       "' requires type arguments in parameter default",
                                                   defaultSpan);
                        }
                    }
                    else
                    {
                        return FailNonThrowing(diagSource, "E0102",
                                               "generic enum '" + k_OwnerPath +
                                                   "' requires type arguments in parameter default",
                                               defaultSpan);
                    }
                }
                std::shared_ptr<Expr> enumOut;
                if (const auto k_Bail =
                        ResolveEnumVariantDefault(*en, k_MemberName, enumTarget, diagSource, defaultSpan, enumOut);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                out = k_WrapEnumOpt ? MakeDefaultPresent(enumOut, target, defaultSpan) : std::move(enumOut);
                return SemaBailKind::None;
            }
            if (const auto k_StIt = program.m_Structures->find(typeKey);
                k_StIt != program.m_Structures->end() && k_StIt->second->m_CEnum)
            {
                const Structure* st = k_StIt->second;
                if (st->m_ModuleName != exprUnit.m_Module.m_Name && !st->m_PublicSymbol)
                {
                    return FailNonThrowing(diagSource, "E0111",
                                           "c enum '" + k_OwnerPath + "' is private to module " + st->m_ModuleName,
                                           defaultSpan);
                }
                if (const auto k_StUnit = FindDeclaringUnit(program, *ownerMod))
                {
                    RequireVisibleMember(program, exprUnit, k_StUnit->m_Module, ownerMember, k_OwnerPath, defaultSpan);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                if (st->m_Poisoned)
                {
                    return SemaBailKind::Poisoned;
                }
                std::shared_ptr<Expr> cEnumOut;
                if (const auto k_Bail =
                        ResolveCEnumMemberDefault(*st, k_MemberName, enumTarget, diagSource, defaultSpan, cEnumOut);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                out = k_WrapEnumOpt ? MakeDefaultPresent(cEnumOut, target, defaultSpan) : std::move(cEnumOut);
                return SemaBailKind::None;
            }
        }

        return FailNonThrowing(diagSource, "E0100",
                               "unknown constant or enum variant '" + path + "' in parameter default", defaultSpan);
    }

    return FailNonThrowing(diagSource, "E0102",
                           "parameter default must be a constant literal, null, payload-free enum variant, or "
                           "named constant",
                           defaultSpan);
}

auto ResolveParameterDefaults(Program& program, Unit& unit, Function& f) -> SemaBailKind
{
    if (!HasParameterDefaults(f))
    {
        return SemaBailKind::None;
    }
    const bool k_AnyParamsPack = std::ranges::any_of(f.m_Parameters,
                                                     [](const Parameter& param)
                                                     {
                                                         return param.m_Params;
                                                     });
    bool sawDefault = false;
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        Parameter& p = f.m_Parameters[i];
        if (!p.m_HasDefault)
        {
            if (sawDefault)
            {
                return FailNonThrowing(*unit.m_Source, "E0102",
                                       "non-default parameter '" + p.m_Name +
                                           "' cannot follow a parameter with a default value",
                                       p.m_Span);
            }
            continue;
        }
        sawDefault = true;
        const Span k_Span = p.m_DefaultSpan.m_End > p.m_DefaultSpan.m_Start ? p.m_DefaultSpan : p.m_Span;
        if (f.m_CAbi != Function::CAbi::None)
        {
            return FailNonThrowing(*unit.m_Source, "E0102",
                                   "parameter defaults are not allowed on extern or export C functions", k_Span);
        }
        if (f.m_CVariadic)
        {
            return FailNonThrowing(*unit.m_Source, "E0102",
                                   "parameter defaults are not allowed on variadic C functions", k_Span);
        }
        if (f.m_Closure)
        {
            return FailNonThrowing(*unit.m_Source, "E0102", "parameter defaults are not allowed on closures", k_Span);
        }
        if (!f.m_DestructorTarget.empty())
        {
            return FailNonThrowing(*unit.m_Source, "E0102", "parameter defaults are not allowed on destructors",
                                   k_Span);
        }
        if (f.m_Receiver && i == 0)
        {
            return FailNonThrowing(*unit.m_Source, "E0102", "parameter defaults are not allowed on the 'self' receiver",
                                   k_Span);
        }
        if (p.m_Params)
        {
            return FailNonThrowing(*unit.m_Source, "E0102", "parameter defaults are not allowed on 'params' parameters",
                                   k_Span);
        }
        if (k_AnyParamsPack)
        {
            return FailNonThrowing(*unit.m_Source, "E0102",
                                   "parameter defaults cannot be combined with a 'params' parameter", k_Span);
        }
        if (const auto k_GenParam = FirstGenericParameterName(program, p.m_Type))
        {
            return FailNonThrowing(*unit.m_Source, "E0102",
                                   "parameter default cannot depend on unconstrained generic type parameter '" +
                                       *k_GenParam + "'",
                                   k_Span);
        }
        if (!p.m_DefaultExpr)
        {
            return FailNonThrowing(*unit.m_Source, "E0102", "missing parameter default expression", k_Span);
        }
        std::set<const Constant*> visited;
        std::shared_ptr<Expr> folded;
        if (const auto k_Bail = ResolveDefaultExpr(program, unit, *unit.m_Source, &f, *p.m_DefaultExpr, p.m_Type,
                                                   k_Span, visited, folded);
            k_Bail != SemaBailKind::None)
        {
            return k_Bail;
        }
        p.m_DefaultExpr = std::move(folded);
    }
    return SemaBailKind::None;
}
} // namespace

void ResolveFunctionSignatures(Program& program, Unit& unit, DeclarationRecovery& recovery,
                               LexicalBinders& lexicalBinders, bool prepareOperations)
{
    // Impl targets first: their methods' signatures need the implementing type.
    for (auto& impl : unit.m_Module.m_StatementRecords)
    {
        recovery.Check(*unit.m_Source, impl,
                       [&]() -> SemaBailKind
                       {
                           auto target = ResolveStatementTargetNonThrowing(program, unit, impl);
                           if (!target)
                           {
                               return target.error();
                           }
                           impl.m_ResolvedTarget = std::move(*target);
                           return SemaBailKind::None;
                       });
    }
    const auto k_ResolveFunction = [&](Function& f)
    {
        recovery.Check(
            *unit.m_Source, f,
            [&]() -> SemaBailKind
            {
                const DeprecatedSuppressGuard k_FnDep(FindDeprecation(f.m_Annotations).has_value());
                const void* sigOwner = nullptr;
                if (const auto k_Dot = f.m_ConformanceStatement ? f.m_Name.rfind('.') : f.m_Name.find('.');
                    k_Dot != std::string::npos && !f.m_DefaultBodyTemplate)
                {
                    const std::string k_Key = unit.m_Module.m_Name + '.' + f.m_Name.substr(0, k_Dot);
                    if (const auto k_St = program.m_Structures->find(k_Key); k_St != program.m_Structures->end())
                    {
                        sigOwner = k_St->second;
                    }
                    else if (const auto k_En = program.m_Enumerations->find(k_Key);
                             k_En != program.m_Enumerations->end())
                    {
                        sigOwner = k_En->second;
                    }
                }
                const DeprecatedOwnerGuard k_OwnerGuard(sigOwner);
                const auto k_Binding = f.m_Generics.empty() ? lexicalBinders.end() : lexicalBinders.find(&f);
                const auto* parent = k_Binding == lexicalBinders.end() ? nullptr : k_Binding->second.m_Parent;
                if (parent)
                {
                    // The parser emits parents first. A failed bound has no
                    // usable resolution. Other signature errors do not affect
                    // the binder or prevent a literal's own diagnostics.
                    if (!lexicalBinders.at(parent).m_BoundsReady)
                    {
                        return SemaBailKind::Poisoned;
                    }
                    f.m_Generics = parent->m_Generics;
                }
                const TypeParameters k_Scope(program, f);
                if (!parent)
                {
                    ResolveBounds(program, unit, f.m_Generics, BoundSite::Function);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                if (k_Binding != lexicalBinders.end())
                {
                    k_Binding->second.m_BoundsReady = true;
                }
                if (f.m_DestructorTarget.empty() && !f.m_DefaultBodyTemplate && !f.m_ConformanceStatement)
                {
                    if (const auto k_Dot = f.m_Name.find('.'); k_Dot != std::string::npos)
                    {
                        const auto k_Owner = f.m_Name.substr(0, k_Dot);
                        const auto k_Method = f.m_Name.substr(k_Dot + 1);
                        const std::string k_Key = unit.m_Module.m_Name + '.' + k_Owner;
                        const bool k_LocalOwner =
                            program.m_Structures->contains(k_Key) || program.m_Enumerations->contains(k_Key);
                        const SealedOwner k_Sealed =
                            f.m_ConformanceQualifier || k_LocalOwner || k_Method.find('.') != std::string::npos
                                ? SealedOwner::None
                                : ClassifySealedOwner(program, unit, k_Owner);
                        if (k_Sealed == SealedOwner::None && (k_Method.find('.') != std::string::npos || !k_LocalOwner))
                        {
                            if (f.m_ConformanceQualifier)
                            {
                                return FailNonThrowing(*unit.m_Source, "E0413",
                                                       "'" + QualifiedMemberName(f) +
                                                           "' is not a requirement of a conformance of " + k_Owner +
                                                           " (qualifier names no conformance statement here)",
                                                       f.m_Span);
                            }
                            return FailNonThrowing(*unit.m_Source, "E0111",
                                                   "methods must be defined on a type in its defining module",
                                                   f.m_Span);
                        }
                    }
                }
                std::vector<Type> written;
                if (f.m_CAbi != Function::CAbi::None)
                {
                    for (const auto& parameter : f.m_Parameters)
                    {
                        written.push_back(parameter.m_Type);
                    }
                    written.push_back(f.m_Result);
                }
                for (auto& parameter : f.m_Parameters)
                {
                    if (f.m_Closure && parameter.m_Type.m_Form == Type::Form::Named && parameter.m_Type.m_Name.Empty())
                    {
                        continue;
                    }
                    parameter.m_Type = ResolveType(program, unit, parameter.m_Type, parameter.m_Span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                    if (parameter.m_Type.m_Name == "void")
                    {
                        return FailNonThrowing(*unit.m_Source, "E0102", "parameters cannot have type void",
                                               parameter.m_Span);
                    }
                    if (ReferencesBorrowing(parameter.m_Type) &&
                        (!parameter.m_Type.Reference() || ReferencesBorrowing(*parameter.m_Type.m_Element)))
                    {
                        auto d =
                            DiagnosticRules::Error(*unit.m_Source, DiagnosticRules::k_NestedParameter, parameter.m_Span,
                                                   "a reference to a ref struct is supported only as a whole "
                                                   "parameter type",
                                                   "declare-parameter",
                                                   "The checker cannot track inner loans through this wrapper. "
                                                   "Pass a reference to the record as a separate parameter.");
                        d.m_Facts->m_Place = parameter.m_Name;
                        if (parameter.m_Span.m_Start < parameter.m_Span.m_End &&
                            parameter.m_Span.m_End <= unit.m_Source->m_Text.size())
                        {
                            d.m_Facts->m_Origin.push_back({"declaration", unit.m_Source->Locate(parameter.m_Span),
                                                           "this parameter nests a reference to a value carrying "
                                                           "borrows"});
                        }
                        return RecordStop(*unit.m_Source, std::move(d));
                    }
                }
                // H2.1d: `never` is a result marker only, not a type (spec 7).
                if (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "never" && !f.m_Result.m_Args)
                {
                    f.m_NeverResult = true;
                    f.m_Result = CanonicalType("void");
                }
                else if (f.m_Closure && f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty())
                {
                    // Omitted block closure result type: filled at literal use site.
                }
                else
                {
                    f.m_Result = ResolveType(program, unit, f.m_Result, f.m_Span);
                    if (HasThreadBail())
                    {
                        return CurrentThreadBail();
                    }
                }
                // LC5 (D1032 / D1034): sealed FreshLoan / CarriedView results carry the
                // referent's loans without needing a named-module special case.
                const auto k_Contract = program.ContractRole(f);
                const bool k_SealedCarrier =
                    k_Contract == ContractRole::FreshLoan || k_Contract == ContractRole::CarriedView ||
                    (k_Contract == ContractRole::StaticEmptySlice && f.m_Result.m_Form == Type::Form::SharedReference &&
                     f.m_Result.Slice()) ||
                    (program.BuiltinFamily(f) == BuiltinFamily::Meta && f.m_Name.starts_with("Field."));
                bool hasBorrowedInput = false;
                for (const auto& parameter : f.m_Parameters)
                {
                    if (parameter.m_Type.ContainsBorrow())
                    {
                        hasBorrowedInput = true;
                        break;
                    }
                }
                const bool k_StaticSliceResult =
                    !hasBorrowedInput && f.m_Result.Slice() && !ReferencesBorrowing(*f.m_Result.m_Element);
                const bool k_AllowedSharedResult =
                    f.m_Result.m_Form == Type::Form::SharedReference &&
                    ((f.m_Result.m_Element->m_Form == Type::Form::Named && f.m_Result.m_Element->RefStruct() &&
                      !TupleStructure(program, *f.m_Result.m_Element)) ||
                     (f.m_Result.m_Element->m_Form == Type::Form::SharedReference &&
                      !ReferencesBorrowing(*f.m_Result.m_Element)));
                if (ReferencesBorrowing(f.m_Result) && !k_SealedCarrier && !k_StaticSliceResult &&
                    !IsDeferredParamRefResult(f) && !k_AllowedSharedResult)
                {
                    auto d = DiagnosticRules::Error(*unit.m_Source, DiagnosticRules::k_NestedResult, f.m_Span,
                                                    "only a top-level shared reference to a ref struct or ref enum can "
                                                    "be "
                                                    "returned",
                                                    "declare-result",
                                                    "The checker cannot track nested loans in this result. Return the "
                                                    "borrowed record by value or a direct shared reference with only "
                                                    "shared loans.");
                    const Span k_Sig = DiagnosticRules::Signature(f);
                    if (k_Sig.m_Start < k_Sig.m_End && k_Sig.m_End <= unit.m_Source->m_Text.size())
                    {
                        d.m_Facts->m_Origin.push_back({"contract", unit.m_Source->Locate(k_Sig),
                                                       "this result requires tracking a reference carrying other "
                                                       "loans"});
                    }
                    return RecordStop(*unit.m_Source, std::move(d));
                }
                if (const auto k_Bail = CheckClosureParameters(program, *unit.m_Source, f);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (const auto k_Bail = ValidateCallerParameters(program, *unit.m_Source, f.m_Parameters,
                                                                 f.m_CAbi != Function::CAbi::None);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (f.m_CAbi != Function::CAbi::None)
                {
                    if (const auto k_Bail = CheckCSignature(program, unit, f, written); k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                }
                if (!f.m_DestructorTarget.empty())
                {
                    if (const auto k_Bail = ResolveParameterDefaults(program, unit, f); k_Bail != SemaBailKind::None)
                    {
                        return k_Bail;
                    }
                    return ResolveDestructor(program, unit, f);
                }
                if (const auto k_Bail = ResolveMethod(program, unit, f); k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (const auto k_Bail = ResolveParameterDefaults(program, unit, f); k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                if (const auto k_Bail = ResolveRuntimeSignature(program, unit, f, k_Contract);
                    k_Bail != SemaBailKind::None)
                {
                    return k_Bail;
                }
                return ResolveResultBorrows(program, *unit.m_Source, f, k_Contract);
            });
    };
    for (auto& f : unit.m_Module.m_Functions)
    {
        k_ResolveFunction(f);
    }
    if (const auto k_Bail = CheckScopeEntries(program, unit); k_Bail != SemaBailKind::None)
    {
        recovery.Stop(k_Bail);
        return;
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (fp->m_DefaultBodyTemplate)
        {
            k_ResolveFunction(*fp);
            if (fp->m_AsyncFunction && prepareOperations)
            {
                EnsureAsyncOperation(program, unit, *unit.m_Source, *fp);
                if (HasThreadBail())
                {
                    recovery.Stop(CurrentThreadBail());
                    return;
                }
            }
        }
    }
}

} // namespace Agni
