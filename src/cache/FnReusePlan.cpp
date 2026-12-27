#include "cache/FnReusePlan.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/FnSummary.hpp"
#include "cache/RecordFields.hpp"
#include "cache/SummaryLimits.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{

using CacheInternal::HashField;

constexpr std::string_view k_BodyDomain = "agni-fn-body-1\n";
constexpr std::string_view k_UnitDeclDomain = "agni-fn-unit-decl-2\n";
constexpr std::string_view k_UpstreamDomain = "agni-fn-upstream-2\n";
constexpr std::string_view k_OwnershipDomain = "agni-fn-ownership-1\n";
constexpr size_t k_MaxTypeHashDepth = 128;

void HashU64(Hasher& hasher, uint64_t value)
{
    std::array<char, 8> bytes{};
    for (size_t i = 0; i < 8; ++i)
    {
        bytes[i] = static_cast<char>((value >> (i * 8U)) & 0xFFU);
    }
    hasher.Update(bytes.data(), bytes.size());
}

void HashBool(Hasher& hasher, bool value)
{
    const char k_Byte = value ? '\1' : '\0';
    hasher.Update(&k_Byte, 1);
}

void HashU8(Hasher& hasher, uint8_t value)
{
    const char k_Byte = static_cast<char>(value);
    hasher.Update(&k_Byte, 1);
}

void HashWide(Hasher& hasher, Wide value)
{
    using UnsignedWide = unsigned _BitInt(256);
    const auto k_Unsigned = static_cast<UnsignedWide>(value);
    std::array<char, 32> bytes{};
    for (size_t i = 0; i < 32; ++i)
    {
        bytes[i] = static_cast<char>(static_cast<uint8_t>((k_Unsigned >> (i * 8U)) & UnsignedWide(0xFFU)));
    }
    hasher.Update(bytes.data(), bytes.size());
}

void HashDouble(Hasher& hasher, double value)
{
    HashU64(hasher, std::bit_cast<uint64_t>(value));
}

auto HasSourceSlice(const Unit& unit, Span span) -> bool
{
    return unit.m_Source != nullptr && span.m_Start <= span.m_End && span.m_End <= unit.m_Source->m_Text.size();
}

auto HasNonEmptySourceSlice(const Unit& unit, Span span) -> bool
{
    return HasSourceSlice(unit, span) && span.m_End > span.m_Start;
}

auto SourceSlice(const Unit& unit, Span span) -> std::string_view
{
    return std::string_view(unit.m_Source->m_Text).substr(span.m_Start, span.m_End - span.m_Start);
}

void AppendIdField(std::string& out, std::string_view value)
{
    out += std::to_string(value.size());
    out.push_back(':');
    out += value;
    out.push_back('|');
}

auto IsSyntheticFunction(const Function& fn) -> bool
{
    return fn.m_Closure || fn.m_Instance || fn.m_AsyncBody != nullptr || fn.m_DefaultBodyTemplate;
}

auto IsSingleReturnShape(const Function& fn) -> bool
{
    return fn.m_Body != nullptr && fn.m_Body->m_Kind == Stmt::Kind::Block && fn.m_Body->m_Statements.size() == 1 &&
           fn.m_Body->m_Statements[0] != nullptr && fn.m_Body->m_Statements[0]->m_Kind == Stmt::Kind::Return;
}

auto IsSyntacticProjectionExpr(const Expr& expr) -> bool
{
    // Conservative pre-check match against InlineProjection (plus MethodCall, which
    // checking may lower into Length or PointerMethod).
    switch (expr.m_Kind)
    {
    case Expr::Kind::Name:
    case Expr::Kind::Dereference:
    case Expr::Kind::Member:
    case Expr::Kind::Cast:
    case Expr::Kind::Length:
    case Expr::Kind::PointerMethod:
    case Expr::Kind::MethodCall:
        return true;
    case Expr::Kind::Call:
        return expr.m_Text == "len" || expr.m_Text.ends_with(".len") || expr.m_Text.ends_with("::len");
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
        return false;
    }
    return true;
}

void HashTargetPredicate(Hasher& hasher, const TargetPredicate& pred, size_t depth)
{
    HashU8(hasher, static_cast<uint8_t>(pred.m_Kind));
    HashField(hasher, pred.m_Predicate);
    HashField(hasher, pred.m_Value);
    if (depth >= k_MaxTypeHashDepth)
    {
        HashField(hasher, "<depth>");
        return;
    }
    HashU64(hasher, pred.m_Children.size());
    for (const auto& child : pred.m_Children)
    {
        HashTargetPredicate(hasher, child, depth + 1);
    }
}

void HashTargetConditions(Hasher& hasher, const std::vector<TargetPredicate>& conditions)
{
    HashU64(hasher, conditions.size());
    for (const auto& pred : conditions)
    {
        HashTargetPredicate(hasher, pred, 0);
    }
}

void HashBuiltinAnnotations(Hasher& hasher, const std::vector<BuiltinAnnotation>& annotations)
{
    HashU64(hasher, annotations.size());
    for (const auto& ann : annotations)
    {
        HashField(hasher, ann.m_Space);
        HashField(hasher, ann.m_Name);
        HashBool(hasher, ann.m_Number.has_value());
        if (ann.m_Number.has_value())
        {
            HashU64(hasher, static_cast<uint64_t>(*ann.m_Number));
        }
        HashBool(hasher, ann.m_Text.has_value());
        if (ann.m_Text.has_value())
        {
            HashField(hasher, *ann.m_Text);
        }
        HashU64(hasher, ann.m_MoreTexts.size());
        for (const auto& more : ann.m_MoreTexts)
        {
            HashField(hasher, more);
        }
        HashBool(hasher, ann.m_Constant.has_value());
        if (const auto& constant = ann.m_Constant)
        {
            HashField(hasher, *constant);
        }
    }
}

void HashExprAst(Hasher& hasher, const Expr* root);

void HashUserAnnotations(Hasher& hasher, const std::vector<UserAnnotation>& annotations)
{
    HashU64(hasher, annotations.size());
    for (const auto& ann : annotations)
    {
        HashField(hasher, ann.m_Path);
        HashBool(hasher, ann.m_Init != nullptr);
        if (ann.m_Init != nullptr)
        {
            HashExprAst(hasher, ann.m_Init.get());
        }
    }
}

// Hashes parse-stable type representation, preferring written spelling over resolved name.
void HashParseStableType(Hasher& hasher, const Type& type, size_t depth)
{
    HashU8(hasher, static_cast<uint8_t>(type.m_Form));
    HashBool(hasher, type.m_SelfSpelled);
    const std::string_view k_Spell =
        !type.m_Spelling.Empty() ? std::string_view(type.m_Spelling.Str()) : std::string_view(type.m_Name.Str());
    HashField(hasher, k_Spell);
    HashU64(hasher, type.m_Length);
    HashField(hasher, type.m_LengthText.Str());
    if (depth >= k_MaxTypeHashDepth)
    {
        HashField(hasher, "<type_depth>");
        return;
    }
    HashBool(hasher, type.m_LengthExpr != nullptr);
    if (type.m_LengthExpr != nullptr)
    {
        HashExprAst(hasher, type.m_LengthExpr.get());
    }
    HashBool(hasher, type.m_Element != nullptr);
    if (type.m_Element != nullptr)
    {
        HashParseStableType(hasher, *type.m_Element, depth + 1);
    }
    HashBool(hasher, type.m_Error != nullptr);
    if (type.m_Error != nullptr)
    {
        HashParseStableType(hasher, *type.m_Error, depth + 1);
    }
    HashBool(hasher, type.m_Args != nullptr);
    if (type.m_Args != nullptr)
    {
        HashU64(hasher, type.m_Args->size());
        for (const auto& arg : *type.m_Args)
        {
            HashParseStableType(hasher, arg.m_Type, depth + 1);
            HashBool(hasher, arg.m_Value != nullptr);
            if (arg.m_Value != nullptr)
            {
                HashExprAst(hasher, arg.m_Value.get());
            }
        }
    }
    HashBool(hasher, type.m_Params != nullptr);
    if (type.m_Params != nullptr)
    {
        HashU64(hasher, type.m_Params->size());
        for (const auto& paramType : *type.m_Params)
        {
            HashParseStableType(hasher, paramType, depth + 1);
        }
    }
}

void HashOptionalType(Hasher& hasher, const OptionalType& type, size_t depth)
{
    HashBool(hasher, type.HasValue());
    if (type.HasValue())
    {
        HashParseStableType(hasher, *type, depth);
    }
}

void HashGenericParams(Hasher& hasher, const std::vector<GenericParam>& params, size_t depth)
{
    HashU64(hasher, params.size());
    if (depth >= k_MaxTypeHashDepth)
    {
        HashField(hasher, "<generic_depth>");
        return;
    }
    for (const auto& gp : params)
    {
        HashField(hasher, gp.m_Name);
        HashU64(hasher, gp.m_Bounds.size());
        for (const auto& bound : gp.m_Bounds)
        {
            HashField(hasher, bound);
        }
        HashOptionalType(hasher, gp.m_ConstType, depth + 1);
        HashBool(hasher, gp.m_Linear);
        HashBool(hasher, gp.m_Ref);
        HashOptionalType(hasher, gp.m_DefaultType, depth + 1);
        HashU64(hasher, gp.m_BoundArgs.size());
        for (const auto& args : gp.m_BoundArgs)
        {
            HashBool(hasher, args != nullptr);
            if (args != nullptr)
            {
                HashU64(hasher, args->size());
                for (const auto& arg : *args)
                {
                    HashParseStableType(hasher, arg.m_Type, depth + 1);
                    HashBool(hasher, arg.m_Value != nullptr);
                    if (arg.m_Value != nullptr)
                    {
                        HashExprAst(hasher, arg.m_Value.get());
                    }
                }
            }
        }
        HashOptionalType(hasher, gp.m_FnBound, depth + 1);
        HashBool(hasher, gp.m_FnBoundMutable);
        HashBool(hasher, gp.m_FnBoundOnce);
        HashBool(hasher, gp.m_FnBoundLending);
    }
}

void HashPattern(Hasher& hasher, const MatchPattern* pattern, size_t depth)
{
    HashBool(hasher, pattern != nullptr);
    if (pattern == nullptr)
    {
        return;
    }
    if (depth >= k_MaxTypeHashDepth)
    {
        HashField(hasher, "<pat_depth>");
        return;
    }
    HashU8(hasher, static_cast<uint8_t>(pattern->m_Kind));
    HashField(hasher, pattern->m_Name);
    HashOptionalType(hasher, pattern->m_StructType, 0);
    HashBool(hasher, pattern->m_BoolVal);
    HashU64(hasher, pattern->m_Arity);
    HashBool(hasher, pattern->m_Rest);
    HashU64(hasher, pattern->m_Values.size());
    for (const auto& val : pattern->m_Values)
    {
        HashBool(hasher, val.m_Exclusive);
        HashExprAst(hasher, val.m_Low.Get());
        HashExprAst(hasher, val.m_High.Get());
    }
    HashU64(hasher, pattern->m_Entries.size());
    for (const auto& entry : pattern->m_Entries)
    {
        HashField(hasher, entry.m_Key);
        HashPattern(hasher, entry.m_Sub.get(), depth + 1);
    }
}

void HashStmtAst(Hasher& hasher, const Stmt* root);

// Structural hash of an expression tree using parse-stable fields only (no source spans).
void HashExprAst(Hasher& hasher, const Expr* root)
{
    std::vector<const Expr*> stack;
    stack.push_back(root);
    size_t visited = 0;
    while (!stack.empty())
    {
        const Expr* expr = stack.back();
        stack.pop_back();
        ++visited;
        if (visited > 1'000'000)
        {
            HashField(hasher, "<expr_budget>");
            return;
        }
        HashBool(hasher, expr != nullptr);
        if (expr == nullptr)
        {
            continue;
        }
        HashU8(hasher, static_cast<uint8_t>(expr->m_Kind));
        HashField(hasher, expr->m_Text);
        HashU8(hasher, static_cast<uint8_t>(expr->m_Literal));
        HashBool(hasher, static_cast<bool>(expr->m_Constant));
        if (expr->m_Constant)
        {
            HashWide(hasher, *expr->m_Constant);
        }
        HashBool(hasher, expr->m_FloatingConstant.has_value());
        if (expr->m_FloatingConstant.has_value())
        {
            HashDouble(hasher, *expr->m_FloatingConstant);
        }
        HashBool(hasher, expr->m_CastType.Present());
        if (expr->m_CastType.Present())
        {
            HashParseStableType(hasher, expr->m_CastType.Get(), 0);
        }
        HashU64(hasher, expr->m_FieldNames.size());
        for (const auto& name : expr->m_FieldNames)
        {
            HashField(hasher, name);
        }
        HashBool(hasher, expr->m_TypeArgs != nullptr);
        if (expr->m_TypeArgs != nullptr)
        {
            HashU64(hasher, expr->m_TypeArgs->size());
            for (const auto& arg : *expr->m_TypeArgs)
            {
                HashParseStableType(hasher, arg.m_Type, 0);
                HashBool(hasher, arg.m_Value != nullptr);
                if (arg.m_Value != nullptr)
                {
                    stack.push_back(arg.m_Value.get());
                }
            }
        }
        HashBool(hasher, expr->m_OwnerTypeArgs != nullptr);
        if (expr->m_OwnerTypeArgs != nullptr)
        {
            HashU64(hasher, expr->m_OwnerTypeArgs->size());
            for (const auto& arg : *expr->m_OwnerTypeArgs)
            {
                HashParseStableType(hasher, arg.m_Type, 0);
                HashBool(hasher, arg.m_Value != nullptr);
                if (arg.m_Value != nullptr)
                {
                    stack.push_back(arg.m_Value.get());
                }
            }
        }
        HashBool(hasher, expr->m_RangeIndex);
        HashBool(hasher, expr->m_RestDefaults);
        HashBool(hasher, expr->m_TypeArgsOnType);
        HashBool(hasher, expr->m_SelfSpelled);
        HashBool(hasher, expr->m_TypeLevelPath);
        HashBool(hasher, expr->m_ContextualCall);
        HashBool(hasher, expr->m_FieldShorthand);
        HashU64(hasher, expr->m_ModuleSegments);
        HashBool(hasher, expr->m_Parenthesized);
        HashBool(hasher, expr->m_Count != nullptr);
        if (expr->m_Count != nullptr)
        {
            stack.push_back(expr->m_Count.get());
        }
        HashBool(hasher, expr->m_UpdateBase != nullptr);
        if (expr->m_UpdateBase != nullptr)
        {
            stack.push_back(expr->m_UpdateBase.Get());
        }
        HashU64(hasher, expr->m_Arms.size());
        for (const auto& arm : expr->m_Arms)
        {
            HashBool(hasher, arm != nullptr);
            if (arm == nullptr)
            {
                continue;
            }
            HashField(hasher, arm->m_Variant);
            HashBool(hasher, arm->m_Wildcard);
            HashBool(hasher, arm->m_Positional);
            HashBool(hasher, arm->m_IsStructPattern);
            HashU64(hasher, arm->m_Fields.size());
            for (const auto& field : arm->m_Fields)
            {
                HashField(hasher, field);
            }
            HashU64(hasher, arm->m_Bindings.size());
            for (const auto& binding : arm->m_Bindings)
            {
                HashField(hasher, binding);
            }
            HashU64(hasher, arm->m_Alternatives.size());
            for (const auto& alt : arm->m_Alternatives)
            {
                HashField(hasher, alt.m_Variant);
                HashBool(hasher, alt.m_Positional);
                HashU64(hasher, alt.m_Fields.size());
                for (const auto& field : alt.m_Fields)
                {
                    HashField(hasher, field);
                }
                HashU64(hasher, alt.m_Bindings.size());
                for (const auto& binding : alt.m_Bindings)
                {
                    HashField(hasher, binding);
                }
                HashU64(hasher, alt.m_PayloadPatterns.size());
                for (const auto& pat : alt.m_PayloadPatterns)
                {
                    HashPattern(hasher, pat.get(), 0);
                }
            }
            HashPattern(hasher, arm->m_Pattern.get(), 0);
            HashU64(hasher, arm->m_Values.size());
            for (const auto& val : arm->m_Values)
            {
                HashBool(hasher, val.m_Exclusive);
                stack.push_back(val.m_Low.Get());
                stack.push_back(val.m_High.Get());
            }
            HashTargetConditions(hasher, arm->m_TargetConditions);
            HashBool(hasher, arm->m_Guard != nullptr);
            if (arm->m_Guard != nullptr)
            {
                stack.push_back(arm->m_Guard.Get());
            }
            HashBool(hasher, arm->m_Expr != nullptr);
            if (arm->m_Expr != nullptr)
            {
                stack.push_back(arm->m_Expr.Get());
            }
            HashBool(hasher, arm->m_Body != nullptr);
            if (arm->m_Body != nullptr)
            {
                HashStmtAst(hasher, arm->m_Body.Get());
            }
        }
        HashU64(hasher, expr->m_Args.size());
        for (auto it = expr->m_Args.rbegin(); it != expr->m_Args.rend(); ++it)
        {
            stack.push_back(it->Get());
        }
    }
}

// Structural hash of a statement tree using parse-stable fields only (no source spans).
void HashStmtAst(Hasher& hasher, const Stmt* root)
{
    std::vector<const Stmt*> stack;
    stack.push_back(root);
    size_t visited = 0;
    while (!stack.empty())
    {
        const Stmt* stmt = stack.back();
        stack.pop_back();
        ++visited;
        if (visited > 1'000'000)
        {
            HashField(hasher, "<stmt_budget>");
            return;
        }
        HashBool(hasher, stmt != nullptr);
        if (stmt == nullptr)
        {
            continue;
        }
        HashU8(hasher, static_cast<uint8_t>(stmt->m_Kind));
        HashBool(hasher, stmt->m_MutableBinding);
        HashBool(hasher, stmt->m_ValueFirst);
        HashBool(hasher, stmt->m_UnsafeBlock);
        HashBool(hasher, stmt->m_IfLetPattern);
        HashBool(hasher, stmt->m_RangeFor);
        HashBool(hasher, stmt->m_ForIn);
        HashBool(hasher, stmt->m_ForExclusive);
        HashBool(hasher, stmt->m_ForEnumerate);
        HashBool(hasher, stmt->m_DestructurePart);
        HashBool(hasher, stmt->m_DestructureEnd);
        HashBool(hasher, stmt->m_ConsumeSelf);
        HashBool(hasher, stmt->m_AsyncLet);
        HashField(hasher, stmt->m_Name.Str());
        HashField(hasher, stmt->m_Op.Str());
        HashField(hasher, stmt->m_Label.Str());
        HashOptionalType(hasher, stmt->m_Annotation, 0);
        HashBool(hasher, stmt->m_Destructure != nullptr);
        if (stmt->m_Destructure != nullptr)
        {
            const auto& dest = *stmt->m_Destructure;
            HashParseStableType(hasher, dest.m_Type, 0);
            HashU64(hasher, dest.m_Arity);
            HashBool(hasher, dest.m_Rest);
            HashBool(hasher, dest.m_Tuple);
            HashBool(hasher, dest.m_AllowRef);
            HashU64(hasher, dest.m_Fields.size());
            for (const auto& field : dest.m_Fields)
            {
                HashField(hasher, field);
            }
            HashU64(hasher, dest.m_Names.size());
            for (const auto& name : dest.m_Names)
            {
                HashField(hasher, name);
            }
        }
        HashBool(hasher, stmt->m_ConstFor != nullptr);
        if (stmt->m_ConstFor != nullptr)
        {
            const auto& cf = *stmt->m_ConstFor;
            HashU8(hasher, static_cast<uint8_t>(cf.m_Kind));
            HashField(hasher, cf.m_VarName);
            HashField(hasher, cf.m_ParamName);
            HashGenericParams(hasher, cf.m_Bounds, 0);
            HashU64(hasher, cf.m_PrefixTypes.size());
            for (const auto& prefixType : cf.m_PrefixTypes)
            {
                HashParseStableType(hasher, prefixType, 0);
            }
            HashParseStableType(hasher, cf.m_TargetType, 0);
            HashParseStableType(hasher, cf.m_FieldType, 0);
        }
        HashExprAst(hasher, stmt->m_Expr.Get());
        HashExprAst(hasher, stmt->m_Condition.Get());
        HashExprAst(hasher, stmt->m_Place.Get());
        HashU64(hasher, stmt->m_Statements.size());
        for (auto it = stmt->m_Statements.rbegin(); it != stmt->m_Statements.rend(); ++it)
        {
            stack.push_back(it->Get());
        }
        stack.push_back(stmt->m_Body.Get());
        stack.push_back(stmt->m_Otherwise.Get());
        stack.push_back(stmt->m_Init.Get());
        stack.push_back(stmt->m_Increment.Get());
    }
}

void HashParseStableFnSignature(Hasher& hasher, const Function& fn)
{
    HashField(hasher, fn.m_Name);
    HashField(hasher, fn.m_InlineHint);
    HashField(hasher, fn.m_DestructorTarget);
    HashField(hasher, fn.m_BorrowFrom);
    HashU64(hasher, fn.m_BorrowFromFields.size());
    for (const auto& field : fn.m_BorrowFromFields)
    {
        HashField(hasher, field);
    }
    HashU64(hasher, fn.m_BorrowFromMore.size());
    for (const auto& name : fn.m_BorrowFromMore)
    {
        HashField(hasher, name);
    }
    HashU64(hasher, fn.m_ReceiverViewEntries.size());
    for (const auto& entry : fn.m_ReceiverViewEntries)
    {
        HashField(hasher, entry);
    }
    HashBool(hasher, fn.m_ReceiverViewWritten);
    HashBool(hasher, fn.m_PublicSymbol);
    HashBool(hasher, fn.m_PackageOnly);
    HashBool(hasher, fn.m_Receiver);
    HashU8(hasher, static_cast<uint8_t>(fn.m_WrittenReceiverMode));
    HashBool(hasher, fn.m_AssociatedSyntax);
    HashBool(hasher, fn.m_AmbiguousColonQualifier);
    HashBool(hasher, fn.m_UnsafeFunction);
    HashBool(hasher, fn.m_ConstFn);
    HashBool(hasher, fn.m_AsyncFunction);
    HashBool(hasher, fn.m_NeverResult);
    HashU8(hasher, static_cast<uint8_t>(fn.m_CAbi));
    HashBool(hasher, fn.m_CVariadic);
    HashU8(hasher, static_cast<uint8_t>(fn.m_Abi));
    HashBool(hasher, fn.m_Builtin);
    HashBool(hasher, fn.m_Test);
    HashBool(hasher, fn.m_Bench);
    HashBool(hasher, fn.m_PanicHook);
    HashBool(hasher, fn.m_ExpressionBody);
    HashU64(hasher, fn.m_TargetFeatures.size());
    for (const auto& feature : fn.m_TargetFeatures)
    {
        HashField(hasher, feature);
    }
    HashTargetConditions(hasher, fn.m_TargetConditions);
    HashBuiltinAnnotations(hasher, fn.m_Annotations);
    HashUserAnnotations(hasher, fn.m_UserAnnotations);
    HashGenericParams(hasher, fn.m_Generics, 0);
    HashGenericParams(hasher, fn.m_OwnerBounds, 0);
    HashOptionalType(hasher, fn.m_ReceiverPath, 0);
    HashOptionalType(hasher, fn.m_ConformanceQualifier, 0);
    HashParseStableType(hasher, fn.m_Result, 0);
    HashU64(hasher, fn.m_Parameters.size());
    for (const auto& param : fn.m_Parameters)
    {
        HashField(hasher, param.m_Name);
        HashParseStableType(hasher, param.m_Type, 0);
        HashBool(hasher, param.m_MutableBinding);
        HashBool(hasher, param.m_Params);
        HashBool(hasher, param.m_Pinning);
        HashBool(hasher, param.m_HasDefault);
        if (param.m_HasDefault)
        {
            HashExprAst(hasher, param.m_DefaultExpr.get());
        }
    }
}

void HashFunctionHeader(Hasher& hasher, const Unit& unit, const Function& fn)
{
    HashTargetConditions(hasher, fn.m_TargetConditions);
    HashBuiltinAnnotations(hasher, fn.m_Annotations);
    HashUserAnnotations(hasher, fn.m_UserAnnotations);
    const Span k_BodySpan =
        fn.m_Body != nullptr && fn.m_Body->m_Span.m_End > fn.m_Body->m_Span.m_Start ? fn.m_Body->m_Span : fn.m_LazyBody;
    if (HasNonEmptySourceSlice(unit, fn.m_Span) && HasSourceSlice(unit, k_BodySpan) &&
        fn.m_Span.m_Start <= k_BodySpan.m_Start && k_BodySpan.m_Start <= fn.m_Span.m_End)
    {
        HashField(hasher, "src_header");
        HashField(hasher, SourceSlice(unit, Span{fn.m_Span.m_Start, k_BodySpan.m_Start}));
        return;
    }
    HashField(hasher, "ast_header");
    HashParseStableFnSignature(hasher, fn);
}

void HashFunctionBodyPayload(Hasher& hasher, const Unit& unit, const Function& fn)
{
    // Use one canonical tag for both parsed and lazily skipped body slices.
    if (fn.m_Body != nullptr && HasNonEmptySourceSlice(unit, fn.m_Body->m_Span))
    {
        HashField(hasher, "body_slice");
        HashField(hasher, SourceSlice(unit, fn.m_Body->m_Span));
        return;
    }
    if (HasNonEmptySourceSlice(unit, fn.m_LazyBody))
    {
        HashField(hasher, "body_slice");
        HashField(hasher, SourceSlice(unit, fn.m_LazyBody));
        return;
    }
    if (fn.m_Body != nullptr)
    {
        HashField(hasher, "ast_body");
        HashStmtAst(hasher, fn.m_Body.Get());
        return;
    }
    HashField(hasher, "no_body");
}

void HashFieldDecl(Hasher& hasher, const Field& field)
{
    HashField(hasher, field.m_Name);
    HashParseStableType(hasher, field.m_Type, 0);
    HashBool(hasher, field.m_PublicSymbol);
    HashBool(hasher, field.m_PackageOnly);
    HashBool(hasher, field.m_HasDefault);
    HashBuiltinAnnotations(hasher, field.m_Annotations);
    HashUserAnnotations(hasher, field.m_UserAnnotations);
}

void HashMarkerNeeds(Hasher& hasher, const std::vector<uint8_t>& needs)
{
    HashU64(hasher, needs.size());
    if (!needs.empty())
    {
        hasher.Update(needs.data(), needs.size());
    }
}

void HashUnitRef(Hasher& hasher, const Program& program, size_t unitIdx)
{
    if (unitIdx >= program.m_Units.size() || program.m_Units[unitIdx] == nullptr)
    {
        HashField(hasher, "<invalid>");
        return;
    }
    const Unit& target = *program.m_Units[unitIdx];
    HashBool(hasher, target.m_ShippedStd);
    HashField(hasher, target.m_ShippedStd ? std::string_view{} : std::string_view(target.m_PackageId));
    HashField(hasher, target.m_Module.m_Name);
    HashField(hasher, target.m_Source != nullptr ? std::string_view(target.m_Source->m_Path) : std::string_view{});
}

auto IsMethodFn(const Function& fn) -> bool
{
    return fn.m_ReceiverPath.HasValue() || fn.m_Name.find('.') != std::string::npos;
}

auto BareMethodName(const Function& fn) -> std::string_view
{
    const size_t k_DotPos = fn.m_Name.rfind('.');
    if (k_DotPos != std::string::npos && k_DotPos + 1 < fn.m_Name.size())
    {
        return std::string_view(fn.m_Name).substr(k_DotPos + 1);
    }
    return fn.m_Name;
}

auto ExtractParseStableOwner(const Function& fn) -> std::string
{
    if (fn.m_ReceiverPath.HasValue())
    {
        const auto& rp = *fn.m_ReceiverPath;
        return std::string(!rp.m_Spelling.Empty() ? rp.m_Spelling.Str() : rp.m_Name.Str());
    }
    const size_t k_DotPos = fn.m_Name.rfind('.');
    if (k_DotPos != std::string::npos && k_DotPos > 0)
    {
        return fn.m_Name.substr(0, k_DotPos);
    }
    return {};
}

auto StripTypeQualifier(std::string_view name) -> std::string_view
{
    const size_t k_ColonPos = name.rfind("::");
    if (k_ColonPos != std::string_view::npos && k_ColonPos + 2 < name.size())
    {
        return name.substr(k_ColonPos + 2);
    }
    const size_t k_DotPos = name.rfind('.');
    if (k_DotPos != std::string_view::npos && k_DotPos + 1 < name.size())
    {
        return name.substr(k_DotPos + 1);
    }
    return name;
}

auto OwnerIsGenericOrConformance(const Unit& unit, const Function& fn) -> bool
{
    if (fn.m_ConformanceQualifier.HasValue() || fn.m_AmbiguousColonQualifier)
    {
        return true;
    }
    const std::string k_Owner = ExtractParseStableOwner(fn);
    if (k_Owner.empty())
    {
        return false;
    }
    const std::string_view k_BareOwner = StripTypeQualifier(k_Owner);
    std::string_view headOwner = k_Owner;
    if (const size_t k_Dot = headOwner.find('.'); k_Dot != std::string_view::npos)
    {
        headOwner = headOwner.substr(0, k_Dot);
    }
    if (const size_t k_Colon = headOwner.find("::"); k_Colon != std::string_view::npos)
    {
        headOwner = headOwner.substr(0, k_Colon);
    }
    const auto k_Matches = [&](std::string_view declName)
    {
        const std::string_view k_BareDecl = StripTypeQualifier(declName);
        return declName == k_Owner || k_BareDecl == k_BareOwner || k_BareDecl == headOwner;
    };
    const Module& module = unit.m_Module;
    for (const auto& st : module.m_Structures)
    {
        if (!st.m_Generics.empty() && k_Matches(st.m_Name))
        {
            return true;
        }
    }
    for (const auto& en : module.m_Enumerations)
    {
        if (!en.m_Generics.empty() && k_Matches(en.m_Name))
        {
            return true;
        }
    }
    for (const auto& iface : module.m_Interfaces)
    {
        if (!iface.m_Generics.empty() && k_Matches(iface.m_Name))
        {
            return true;
        }
    }
    for (const auto& conf : module.m_Conformances)
    {
        if (conf.m_Statement)
        {
            const std::string_view k_Target = !conf.m_Target.m_Spelling.Empty()
                                                  ? std::string_view(conf.m_Target.m_Spelling.Str())
                                                  : std::string_view(conf.m_Target.m_Name.Str());
            if (k_Matches(k_Target))
            {
                return true;
            }
        }
    }
    return false;
}

auto FunctionDeclKind(const Function& fn) -> std::string_view
{
    if (fn.m_DefaultBodyTemplate)
    {
        return "default_tmpl";
    }
    if (fn.m_Test)
    {
        return "test";
    }
    if (fn.m_Bench)
    {
        return "bench";
    }
    if (fn.m_PanicHook)
    {
        return "panic_hook";
    }
    if (fn.m_Builtin)
    {
        return "builtin";
    }
    if (fn.m_CAbi == Function::CAbi::Extern)
    {
        return "extern";
    }
    if (fn.m_CAbi == Function::CAbi::Export)
    {
        return "export";
    }
    if (fn.m_CAbi == Function::CAbi::Local)
    {
        return "local_abi";
    }
    if (fn.m_ConstFn)
    {
        return "const_fn";
    }
    if (fn.m_AsyncFunction)
    {
        return "async_fn";
    }
    if (IsMethodFn(fn))
    {
        return "method";
    }
    return "fn";
}

auto ExtraExclusionReason(const Function& fn) -> std::string_view
{
    if (fn.m_PartialBody)
    {
        return "partial_body";
    }
    if (fn.m_Placeholder)
    {
        return "placeholder";
    }
    if (fn.m_Poisoned)
    {
        return "poisoned";
    }
    if (fn.m_Builtin)
    {
        return "builtin";
    }
    if (fn.m_Test)
    {
        return "test";
    }
    if (fn.m_Bench)
    {
        return "bench";
    }
    if (fn.m_PanicHook)
    {
        return "panic_hook";
    }
    if (fn.m_DefaultBodyTemplate)
    {
        return "default_template";
    }
    if (fn.m_CAbi == Function::CAbi::Extern)
    {
        return "extern";
    }
    if (fn.m_AsyncBody != nullptr)
    {
        return "async_poll";
    }
    return {};
}

struct EligibilityResult
{
    bool m_Eligible = false;
    FnReuseStage m_Stage = FnReuseStage::LeafA;
    std::string_view m_Reason;
};

auto ClassifyFunctionEligibilityNoIds(const Unit& unit, const Function& fn) -> EligibilityResult
{
    if (unit.m_SnapshotHydrated)
    {
        return {false, FnReuseStage::LeafA, "snapshot_hydrated"};
    }
    if (fn.m_Name.starts_with("$drop."))
    {
        return {false, FnReuseStage::LeafA, "destructor"};
    }
    if (OwnerIsGenericOrConformance(unit, fn))
    {
        return {false, FnReuseStage::LeafA, "generic_or_conformance_owner"};
    }
    const std::string_view k_Extra = ExtraExclusionReason(fn);
    if (!k_Extra.empty())
    {
        return {false, FnReuseStage::LeafA, k_Extra};
    }
    const std::string_view k_Excl = SummaryExclusion(fn);
    if (k_Excl.empty())
    {
        return {true, FnReuseStage::LeafA, {}};
    }
    if (k_Excl == "single_return")
    {
        if (IsNonProjectionSingleReturn(fn))
        {
            return {true, FnReuseStage::NonProjectionSingleReturnC, {}};
        }
        return {false, FnReuseStage::NonProjectionSingleReturnC, "single_return_projection"};
    }
    return {false, FnReuseStage::LeafA, k_Excl};
}

auto ClassifyFunctionEligibility(const Unit& unit, const Function& fn, std::string_view stableId,
                                 const std::unordered_map<std::string, size_t>& idCounts) -> EligibilityResult
{
    if (unit.m_ShippedStd && fn.m_LazyBody.m_End != 0)
    {
        return {false, FnReuseStage::LeafA, "decl_only_std"};
    }
    if (stableId.empty())
    {
        return {false, FnReuseStage::LeafA, "no_stable_id"};
    }
    const auto k_CountIt = idCounts.find(std::string(stableId));
    if (k_CountIt != idCounts.end() && k_CountIt->second > 1)
    {
        return {false, FnReuseStage::LeafA, "ambiguous_id"};
    }
    return ClassifyFunctionEligibilityNoIds(unit, fn);
}

struct CalleeIndex
{
    std::unordered_map<size_t, std::unordered_map<std::string, std::vector<std::string>>> m_ByUnitAndName;
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<std::string>>> m_ByModuleAndName;
    std::unordered_map<size_t, std::unordered_map<std::string, std::vector<std::string>>> m_ByUnitAndMethod;
};

void AddUnique(std::vector<std::string>& out, const std::string& id)
{
    if (!id.empty() && std::find(out.begin(), out.end(), id) == out.end())
    {
        out.push_back(id);
    }
}

auto BuildCalleeIndex(const Program& program) -> CalleeIndex
{
    CalleeIndex index;
    for (size_t unitIdx = 0; unitIdx < program.m_Units.size(); ++unitIdx)
    {
        if (program.m_Units[unitIdx] == nullptr || program.m_Units[unitIdx]->m_SnapshotHydrated)
        {
            continue;
        }
        const Unit& unit = *program.m_Units[unitIdx];
        auto& byName = index.m_ByUnitAndName[unitIdx];
        auto& byModuleName = index.m_ByModuleAndName[unit.m_Module.m_Name];
        auto& byMethod = index.m_ByUnitAndMethod[unitIdx];
        for (const auto& fn : unit.m_Module.m_Functions)
        {
            const std::string k_Id = ComputeFnStableId(unit, fn);
            if (k_Id.empty() || fn.m_Name.empty())
            {
                continue;
            }
            if (IsMethodFn(fn))
            {
                AddUnique(byMethod[std::string(BareMethodName(fn))], k_Id);
            }
            AddUnique(byName[fn.m_Name], k_Id);
            AddUnique(byModuleName[fn.m_Name], k_Id);
        }
    }
    return index;
}

void AppendIds(const std::vector<std::string>& src, std::vector<std::string>& dst)
{
    dst.insert(dst.end(), src.begin(), src.end());
}

auto CollectReachableUpstreamUnits(const Program& program, size_t unitIndex) -> std::vector<size_t>
{
    if (unitIndex >= program.m_Units.size() || program.m_Units[unitIndex] == nullptr)
    {
        return {};
    }
    const Unit& root = *program.m_Units[unitIndex];
    std::vector<size_t> worklist;
    std::unordered_set<size_t> visited;
    visited.insert(unitIndex);
    const auto k_EnqueueUnit = [&](size_t depIdx)
    {
        if (depIdx < program.m_Units.size() && program.m_Units[depIdx] != nullptr && visited.insert(depIdx).second)
        {
            worklist.push_back(depIdx);
        }
    };
    const auto k_EnqueueImports = [&](const Unit& cur)
    {
        for (const auto& [k_Alias, k_DepIdx] : cur.m_Imports)
        {
            (void)k_Alias;
            k_EnqueueUnit(k_DepIdx);
        }
        for (const auto& [k_Path, k_DepIdx] : cur.m_ImportPaths)
        {
            (void)k_Path;
            k_EnqueueUnit(k_DepIdx);
        }
        for (const auto& [k_Alias, k_Sym] : cur.m_ImportedSymbols)
        {
            (void)k_Alias;
            k_EnqueueUnit(k_Sym.m_Unit);
        }
        for (const auto& [k_Path, k_Sym] : cur.m_SymbolPaths)
        {
            (void)k_Path;
            k_EnqueueUnit(k_Sym.m_Unit);
        }
    };
    k_EnqueueImports(root);

    std::vector<size_t> deps;
    while (!worklist.empty())
    {
        const size_t k_Cur = worklist.back();
        worklist.pop_back();
        deps.push_back(k_Cur);
        k_EnqueueImports(*program.m_Units[k_Cur]);
    }

    // Order imported units canonically (std, package id, module name, source path).
    std::ranges::sort(deps,
                      [&](size_t lhs, size_t rhs)
                      {
                          const Unit& a = *program.m_Units[lhs];
                          const Unit& b = *program.m_Units[rhs];
                          if (a.m_ShippedStd != b.m_ShippedStd)
                          {
                              return a.m_ShippedStd < b.m_ShippedStd;
                          }
                          if (a.m_PackageId != b.m_PackageId)
                          {
                              return a.m_PackageId < b.m_PackageId;
                          }
                          if (a.m_Module.m_Name != b.m_Module.m_Name)
                          {
                              return a.m_Module.m_Name < b.m_Module.m_Name;
                          }
                          const std::string_view k_PathA =
                              a.m_Source != nullptr ? a.m_Source->m_Path : std::string_view{};
                          const std::string_view k_PathB =
                              b.m_Source != nullptr ? b.m_Source->m_Path : std::string_view{};
                          return k_PathA < k_PathB;
                      });
    return deps;
}

void ResolveQualifiedCallee(const Program& program, const Unit& unit, size_t unitIdx,
                            const std::vector<size_t>& reachableDeps, const CalleeIndex& index,
                            std::string_view spelling, std::vector<std::string>& out)
{
    if (spelling.empty())
    {
        return;
    }

    // Split on "::" or "." into qualifier + bare name.
    std::string_view qualifier;
    std::string_view bareName = spelling;
    const size_t k_ColonPos = spelling.rfind("::");
    const size_t k_DotPos = spelling.rfind('.');
    if (k_ColonPos != std::string_view::npos && (k_DotPos == std::string_view::npos || k_ColonPos > k_DotPos))
    {
        qualifier = spelling.substr(0, k_ColonPos);
        bareName = spelling.substr(k_ColonPos + 2);
    }
    else if (k_DotPos != std::string_view::npos)
    {
        qualifier = spelling.substr(0, k_DotPos);
        bareName = spelling.substr(k_DotPos + 1);
    }
    if (bareName.empty())
    {
        return;
    }

    const std::string k_Bare(bareName);
    if (qualifier.empty())
    {
        if (const auto k_UnitIt = index.m_ByUnitAndName.find(unitIdx); k_UnitIt != index.m_ByUnitAndName.end())
        {
            if (const auto k_FnIt = k_UnitIt->second.find(k_Bare); k_FnIt != k_UnitIt->second.end())
            {
                AppendIds(k_FnIt->second, out);
            }
        }
        if (const auto k_SymIt = unit.m_ImportedSymbols.find(k_Bare); k_SymIt != unit.m_ImportedSymbols.end())
        {
            if (const auto k_UnitIt = index.m_ByUnitAndName.find(k_SymIt->second.m_Unit);
                k_UnitIt != index.m_ByUnitAndName.end())
            {
                if (const auto k_FnIt = k_UnitIt->second.find(k_SymIt->second.m_Name); k_FnIt != k_UnitIt->second.end())
                {
                    AppendIds(k_FnIt->second, out);
                }
            }
        }
        return;
    }

    const std::string k_Qual(qualifier);
    if (const auto k_ImpIt = unit.m_Imports.find(k_Qual); k_ImpIt != unit.m_Imports.end())
    {
        if (const auto k_UnitIt = index.m_ByUnitAndName.find(k_ImpIt->second); k_UnitIt != index.m_ByUnitAndName.end())
        {
            if (const auto k_FnIt = k_UnitIt->second.find(k_Bare); k_FnIt != k_UnitIt->second.end())
            {
                AppendIds(k_FnIt->second, out);
            }
        }
    }
    if (const auto k_PathIt = unit.m_ImportPaths.find(k_Qual); k_PathIt != unit.m_ImportPaths.end())
    {
        if (const auto k_UnitIt = index.m_ByUnitAndName.find(k_PathIt->second); k_UnitIt != index.m_ByUnitAndName.end())
        {
            if (const auto k_FnIt = k_UnitIt->second.find(k_Bare); k_FnIt != k_UnitIt->second.end())
            {
                AppendIds(k_FnIt->second, out);
            }
        }
    }
    if (const auto k_SymPathIt = unit.m_SymbolPaths.find(std::string(spelling));
        k_SymPathIt != unit.m_SymbolPaths.end())
    {
        if (const auto k_UnitIt = index.m_ByUnitAndName.find(k_SymPathIt->second.m_Unit);
            k_UnitIt != index.m_ByUnitAndName.end())
        {
            if (const auto k_FnIt = k_UnitIt->second.find(k_SymPathIt->second.m_Name); k_FnIt != k_UnitIt->second.end())
            {
                AppendIds(k_FnIt->second, out);
            }
        }
    }
    if (const auto k_ModIt = index.m_ByModuleAndName.find(k_Qual); k_ModIt != index.m_ByModuleAndName.end())
    {
        if (const auto k_FnIt = k_ModIt->second.find(k_Bare); k_FnIt != k_ModIt->second.end())
        {
            AppendIds(k_FnIt->second, out);
        }
    }
    if (const auto k_UnitIt = index.m_ByUnitAndMethod.find(unitIdx); k_UnitIt != index.m_ByUnitAndMethod.end())
    {
        if (const auto k_MethIt = k_UnitIt->second.find(k_Bare); k_MethIt != k_UnitIt->second.end())
        {
            AppendIds(k_MethIt->second, out);
        }
    }
    for (const size_t k_DepIdx : reachableDeps)
    {
        if (k_DepIdx < program.m_Units.size())
        {
            if (const auto k_UnitIt = index.m_ByUnitAndMethod.find(k_DepIdx); k_UnitIt != index.m_ByUnitAndMethod.end())
            {
                if (const auto k_MethIt = k_UnitIt->second.find(k_Bare); k_MethIt != k_UnitIt->second.end())
                {
                    AppendIds(k_MethIt->second, out);
                }
            }
        }
    }
}

// Parse-stable AST call-name extraction only (never reads checker-mutated m_LinkName or m_ReplacementCalls).
auto CollectCalleeIdsWithIndex(const Program& program, const Unit& unit, size_t unitIdx,
                               const std::vector<size_t>& reachableDeps, const Function& fn, const CalleeIndex& index)
    -> std::vector<std::string>
{
    std::vector<std::string> out;

    const auto k_CollectMethodName = [&](std::string_view methodName)
    {
        if (methodName.empty())
        {
            return;
        }
        const std::string k_Name(methodName);
        if (const auto k_UnitIt = index.m_ByUnitAndMethod.find(unitIdx); k_UnitIt != index.m_ByUnitAndMethod.end())
        {
            if (const auto k_MethIt = k_UnitIt->second.find(k_Name); k_MethIt != k_UnitIt->second.end())
            {
                AppendIds(k_MethIt->second, out);
            }
        }
        for (const size_t k_DepIdx : reachableDeps)
        {
            if (const auto k_UnitIt = index.m_ByUnitAndMethod.find(k_DepIdx); k_UnitIt != index.m_ByUnitAndMethod.end())
            {
                if (const auto k_MethIt = k_UnitIt->second.find(k_Name); k_MethIt != k_UnitIt->second.end())
                {
                    AppendIds(k_MethIt->second, out);
                }
            }
        }
    };

    std::vector<const Stmt*> stmtStack;
    std::vector<const Expr*> exprStack;
    if (fn.m_Body != nullptr)
    {
        stmtStack.push_back(fn.m_Body.Get());
    }
    for (const auto& param : fn.m_Parameters)
    {
        if (param.m_DefaultExpr != nullptr)
        {
            exprStack.push_back(param.m_DefaultExpr.get());
        }
    }

    size_t visitedStmts = 0;
    size_t visitedExprs = 0;
    while (!stmtStack.empty() || !exprStack.empty())
    {
        while (!stmtStack.empty())
        {
            const Stmt* stmt = stmtStack.back();
            stmtStack.pop_back();
            if (stmt == nullptr || ++visitedStmts > 1'000'000)
            {
                continue;
            }
            if (stmt->m_ForIn)
            {
                k_CollectMethodName("as_slice");
                k_CollectMethodName("as_mut_slice");
                k_CollectMethodName("iter");
                k_CollectMethodName("iter_mut");
                k_CollectMethodName("next");
            }
            if (stmt->m_Expr != nullptr)
            {
                exprStack.push_back(stmt->m_Expr.Get());
            }
            if (stmt->m_Condition != nullptr)
            {
                exprStack.push_back(stmt->m_Condition.Get());
            }
            if (stmt->m_Place != nullptr)
            {
                exprStack.push_back(stmt->m_Place.Get());
            }
            for (const auto& child : stmt->m_Statements)
            {
                if (child != nullptr)
                {
                    stmtStack.push_back(child.Get());
                }
            }
            if (stmt->m_Body != nullptr)
            {
                stmtStack.push_back(stmt->m_Body.Get());
            }
            if (stmt->m_Otherwise != nullptr)
            {
                stmtStack.push_back(stmt->m_Otherwise.Get());
            }
            if (stmt->m_Init != nullptr)
            {
                stmtStack.push_back(stmt->m_Init.Get());
            }
            if (stmt->m_Increment != nullptr)
            {
                stmtStack.push_back(stmt->m_Increment.Get());
            }
        }
        while (!exprStack.empty())
        {
            const Expr* expr = exprStack.back();
            exprStack.pop_back();
            if (expr == nullptr || ++visitedExprs > 1'000'000)
            {
                continue;
            }
            if (expr->m_Kind == Expr::Kind::Call)
            {
                if (!expr->m_Text.empty())
                {
                    ResolveQualifiedCallee(program, unit, unitIdx, reachableDeps, index, expr->m_Text, out);
                }
                if (!expr->m_Args.empty() && expr->m_Args[0] != nullptr)
                {
                    const Expr* callee = expr->m_Args[0].Get();
                    if ((callee->m_Kind == Expr::Kind::Name || callee->m_Kind == Expr::Kind::Member) &&
                        !callee->m_Text.empty())
                    {
                        ResolveQualifiedCallee(program, unit, unitIdx, reachableDeps, index, callee->m_Text, out);
                    }
                }
            }
            else if (expr->m_Kind == Expr::Kind::MethodCall)
            {
                if (!expr->m_Text.empty())
                {
                    k_CollectMethodName(expr->m_Text);
                }
            }
            else if (expr->m_Kind == Expr::Kind::Name && !expr->m_Text.empty())
            {
                ResolveQualifiedCallee(program, unit, unitIdx, reachableDeps, index, expr->m_Text, out);
            }
            if (expr->m_UpdateBase != nullptr)
            {
                exprStack.push_back(expr->m_UpdateBase.Get());
            }
            if (expr->m_Count != nullptr)
            {
                exprStack.push_back(expr->m_Count.get());
            }
            for (const auto& arg : expr->m_Args)
            {
                if (arg != nullptr)
                {
                    exprStack.push_back(arg.Get());
                }
            }
            for (const auto& arm : expr->m_Arms)
            {
                if (arm == nullptr)
                {
                    continue;
                }
                if (arm->m_Guard != nullptr)
                {
                    exprStack.push_back(arm->m_Guard.Get());
                }
                if (arm->m_Expr != nullptr)
                {
                    exprStack.push_back(arm->m_Expr.Get());
                }
                if (arm->m_Body != nullptr)
                {
                    stmtStack.push_back(arm->m_Body.Get());
                }
                for (const auto& val : arm->m_Values)
                {
                    if (val.m_Low != nullptr)
                    {
                        exprStack.push_back(val.m_Low.Get());
                    }
                    if (val.m_High != nullptr)
                    {
                        exprStack.push_back(val.m_High.Get());
                    }
                }
            }
        }
    }

    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

auto FindUnitIndex(const Program& program, const Unit& unit) -> size_t
{
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i].get() == &unit)
        {
            return i;
        }
    }
    return program.m_Units.size();
}

auto BuildIdCounts(const Program& program) -> std::unordered_map<std::string, size_t>
{
    std::unordered_map<std::string, size_t> counts;
    for (const auto& unitPtr : program.m_Units)
    {
        if (unitPtr == nullptr || unitPtr->m_SnapshotHydrated)
        {
            continue;
        }
        for (const auto& fn : unitPtr->m_Module.m_Functions)
        {
            if (IsSyntheticFunction(fn))
            {
                continue;
            }
            const std::string k_Id = ComputeFnStableId(*unitPtr, fn);
            if (!k_Id.empty())
            {
                ++counts[k_Id];
            }
        }
    }
    return counts;
}

auto FacetDigestFor(const PlannedFnMeta& info, FnDepFacet facet) -> Digest
{
    switch (facet)
    {
    case FnDepFacet::Declaration:
    case FnDepFacet::LookupSet:
    case FnDepFacet::Representation:
        return info.m_UnitDeclDigest;
    case FnDepFacet::Ownership:
        return info.m_OwnershipKey;
    case FnDepFacet::CompileTime:
    case FnDepFacet::CodeAvailability:
    {
        Hasher hasher;
        hasher.Update("agni-fn-facet-1\n");
        HashU8(hasher, static_cast<uint8_t>(facet));
        HashField(hasher, info.m_UnitDeclDigest);
        HashField(hasher, info.m_UpstreamDigest);
        HashField(hasher, info.m_BodyDigest);
        return hasher.GetDigest();
    }
    }
    return info.m_OwnershipKey;
}

auto IsLocalInvalidationReason(std::string_view reason) -> bool
{
    return reason == "body_changed" || reason == "decl_surface_changed" || reason == "upstream_changed" ||
           reason == "ownership_key_changed" || reason == "context_changed" || reason == "dep_changed" ||
           reason == "dep_missing" || reason == "no_previous_record" || reason == "is_projection" ||
           reason == "stage_changed";
}

auto CheckRecordMatch(const FnBodyRecord& rec, const Digest& contextDigest, const PlannedFnMeta& meta,
                      const std::unordered_map<std::string, size_t>& metaById,
                      const std::vector<PlannedFnMeta>& eligibleMetas) -> std::string_view
{
    if (rec.m_ContextDigest != contextDigest)
    {
        return "context_changed";
    }
    if (rec.m_UnitDeclDigest != meta.m_UnitDeclDigest)
    {
        return "decl_surface_changed";
    }
    if (rec.m_UpstreamDigest != meta.m_UpstreamDigest)
    {
        return "upstream_changed";
    }
    if (rec.m_BodyDigest != meta.m_BodyDigest)
    {
        return "body_changed";
    }
    if (rec.m_OwnershipKey != meta.m_OwnershipKey)
    {
        return "ownership_key_changed";
    }
    if (rec.m_IsProjection)
    {
        return "is_projection";
    }
    if (rec.m_Stage != meta.m_Stage)
    {
        return "stage_changed";
    }
    for (const auto& dep : rec.m_Dependencies)
    {
        const auto k_It = metaById.find(dep.m_TargetId);
        if (k_It == metaById.end())
        {
            return "dep_missing";
        }
        const Digest k_Actual = FacetDigestFor(eligibleMetas[k_It->second], dep.m_Facet);
        if (!DigestEqual(k_Actual, dep.m_Digest))
        {
            return "dep_changed";
        }
    }
    return {};
}

auto RecordWithinCodecBounds(const FnBodyRecord& rec) -> bool
{
    if (rec.m_StableId.empty() || rec.m_StableId.size() > k_SummaryNameLimit)
    {
        return false;
    }
    if (rec.m_ReplacesParameters.size() > k_SummaryParameterLimit)
    {
        return false;
    }
    if (rec.m_InferredReceiverView.m_Entries.size() > k_SummaryParameterLimit)
    {
        return false;
    }
    for (const auto& entry : rec.m_InferredReceiverView.m_Entries)
    {
        if (entry.m_FieldNames.size() > k_SummaryParameterLimit ||
            entry.m_FieldIndices.size() > k_SummaryParameterLimit)
        {
            return false;
        }
        for (const auto& fieldName : entry.m_FieldNames)
        {
            if (fieldName.size() > k_SummaryNameLimit)
            {
                return false;
            }
        }
        for (const size_t k_Idx : entry.m_FieldIndices)
        {
            if (k_Idx > k_SummaryParameterLimit)
            {
                return false;
            }
        }
    }
    if (rec.m_Dependencies.size() > k_FnSummaryDepLimit)
    {
        return false;
    }
    for (const auto& dep : rec.m_Dependencies)
    {
        if (dep.m_TargetId.empty() || dep.m_TargetId.size() > k_SummaryNameLimit)
        {
            return false;
        }
    }
    if (rec.m_Effects.size() > k_SummaryEffectLimit)
    {
        return false;
    }
    for (const auto& fx : rec.m_Effects)
    {
        if (!ValidateRecordedEffect(fx))
        {
            return false;
        }
    }
    return true;
}

void IndexUniquePreviousRecords(const FnSummaryFile* previous,
                                std::unordered_map<std::string, const FnBodyRecord*>& out)
{
    out.clear();
    if (previous == nullptr)
    {
        return;
    }
    std::unordered_set<std::string> duplicates;
    for (const auto& rec : previous->m_Records)
    {
        if (duplicates.contains(rec.m_StableId))
        {
            continue;
        }
        if (!out.emplace(rec.m_StableId, &rec).second)
        {
            out.erase(rec.m_StableId);
            duplicates.insert(rec.m_StableId);
        }
    }
}

} // namespace

auto ParseFnReuseMode(bool isCheckCommand) -> FnReuseMode
{
    const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_FN_REUSE");
    if (!k_Env || !*k_Env || (*k_Env)->empty())
    {
        if (isCheckCommand)
        {
            if (const auto k_Verify = TryEnvironmentValue("AGNI_VERIFY_HINTS"); k_Verify && *k_Verify == "1")
            {
                return FnReuseMode::Verify;
            }
            return FnReuseMode::Use;
        }
        return FnReuseMode::Off;
    }
    const std::string_view k_Value = **k_Env;
    if (k_Value == "off")
    {
        return FnReuseMode::Off;
    }
    if (k_Value == "observe")
    {
        return FnReuseMode::Observe;
    }
    if (k_Value == "verify")
    {
        return FnReuseMode::Verify;
    }
    if (k_Value == "use")
    {
        return FnReuseMode::Use;
    }
    return FnReuseMode::Off;
}

auto ComputeFnStableId(const Unit& unit, const Function& fn) -> std::string
{
    if (fn.m_Name.empty() || IsSyntheticFunction(fn) || fn.m_Placeholder || fn.m_Poisoned)
    {
        return {};
    }
    std::string id;
    id.reserve(128);
    AppendIdField(id, unit.m_ShippedStd ? "std" : "pkg");
    AppendIdField(id, unit.m_ShippedStd ? std::string_view{} : std::string_view(unit.m_PackageId));
    AppendIdField(id, unit.m_Module.m_Name);
    AppendIdField(id, IsMethodFn(fn) ? "1" : "0");
    AppendIdField(id, ExtractParseStableOwner(fn));
    if (fn.m_ConformanceQualifier.HasValue())
    {
        const auto& cq = *fn.m_ConformanceQualifier;
        AppendIdField(id, !cq.m_Spelling.Empty() ? cq.m_Spelling.Str() : cq.m_Name.Str());
    }
    else
    {
        AppendIdField(id, {});
    }
    AppendIdField(id, FunctionDeclKind(fn));
    AppendIdField(id, fn.m_Name);
    AppendIdField(id, std::to_string(fn.m_Parameters.size()));
    return id;
}

auto ComputeFnBodyDigest(const Digest& secret, const Unit& unit, const Function& fn) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_BodyDomain);
    HashFunctionHeader(hasher, unit, fn);
    HashFunctionBodyPayload(hasher, unit, fn);
    return hasher.GetDigest();
}

auto ComputeUnitDeclSurfaceDigest(const Digest& secret, const Unit& unit) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_UnitDeclDomain);
    const Module& module = unit.m_Module;

    HashBool(hasher, unit.m_ShippedStd);
    HashField(hasher, unit.m_ShippedStd ? std::string_view{} : std::string_view(unit.m_PackageId));
    HashField(hasher, module.m_Name);
    HashU8(hasher, static_cast<uint8_t>(module.m_LanguageMode));
    HashBool(hasher, module.m_Inactive);
    HashTargetConditions(hasher, module.m_TargetConditions);

    HashU64(hasher, module.m_ConditionInputs.size());
    for (const auto& input : module.m_ConditionInputs)
    {
        HashField(hasher, input);
    }

    HashU64(hasher, module.m_StdOnly.size());
    for (const auto& [k_Name, k_Span] : module.m_StdOnly)
    {
        (void)k_Span;
        HashField(hasher, k_Name);
    }
    HashU64(hasher, module.m_PkgOnly.size());
    for (const auto& [k_Name, k_Span] : module.m_PkgOnly)
    {
        (void)k_Span;
        HashField(hasher, k_Name);
    }

    HashU64(hasher, unit.m_Embedded.size());
    for (const auto& emb : unit.m_Embedded)
    {
        HashField(hasher, emb.m_Path);
        HashField(hasher, emb.m_Bytes);
    }

    // Parse-stable import declarations and load-time module bindings (raw unit indices are never
    // hashed here; canonical HashUnitRef is hashed by ComputeUpstreamSurfaceDigest).
    // Checker-populated m_ImportedSymbols / m_SymbolPaths / m_BuiltinTypes are omitted so pre-check
    // and post-check digests match identically; parsed module.m_Imports covers all symbol imports
    // and pub re-exports.
    HashU64(hasher, module.m_Imports.size());
    for (const auto& imp : module.m_Imports)
    {
        HashField(hasher, imp.m_Path);
        HashField(hasher, imp.m_Alias);
        HashBool(hasher, imp.m_PublicSymbol);
        HashField(hasher, imp.m_CHeader);
        HashTargetConditions(hasher, imp.m_TargetConditions);
    }

    HashU64(hasher, unit.m_Imports.size());
    for (const auto& [k_Alias, k_TargetIdx] : unit.m_Imports)
    {
        (void)k_TargetIdx;
        HashField(hasher, k_Alias);
    }
    HashU64(hasher, unit.m_ImportPaths.size());
    for (const auto& [k_Path, k_TargetIdx] : unit.m_ImportPaths)
    {
        (void)k_TargetIdx;
        HashField(hasher, k_Path);
    }

    HashU64(hasher, module.m_Structures.size());
    for (const auto& st : module.m_Structures)
    {
        HashTargetConditions(hasher, st.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, st.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, st.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashField(hasher, st.m_Name);
        HashField(hasher, st.m_ModuleName);
        HashBool(hasher, st.m_PublicSymbol);
        HashBool(hasher, st.m_CLayout);
        HashBool(hasher, st.m_Reflect);
        HashBool(hasher, st.m_CUnion);
        HashBool(hasher, st.m_RefStruct);
        HashBool(hasher, st.m_Tuple);
        HashBool(hasher, st.m_Linear);
        HashBool(hasher, st.m_Distinct);
        HashBool(hasher, st.m_CEnum);
        HashBool(hasher, st.m_COpaque);
        HashBool(hasher, st.m_UnsafeShare);
        HashBool(hasher, st.m_UnsafeTransfer);
        HashBool(hasher, st.m_UnsafeReloadSafe);
        HashBool(hasher, st.m_NotShare);
        HashBool(hasher, st.m_NotTransfer);
        HashBool(hasher, st.m_NotReloadSafe);
        HashBool(hasher, st.m_NotCopy);
        HashBool(hasher, st.m_PromisedCopy);
        HashBool(hasher, st.m_PromisedPlain);
        HashBool(hasher, st.HasDestructor());
        HashMarkerNeeds(hasher, st.m_ShareNeeds);
        HashMarkerNeeds(hasher, st.m_TransferNeeds);
        HashMarkerNeeds(hasher, st.m_ReloadSafeNeeds);
        HashMarkerNeeds(hasher, st.m_CopyNeeds);
        HashMarkerNeeds(hasher, st.m_PlainNeeds);
        HashBuiltinAnnotations(hasher, st.m_Annotations);
        HashUserAnnotations(hasher, st.m_UserAnnotations);
        HashGenericParams(hasher, st.m_Generics, 0);
        HashU64(hasher, st.m_Fields.size());
        for (const auto& field : st.m_Fields)
        {
            HashFieldDecl(hasher, field);
        }
        HashU64(hasher, st.m_CEnumMembers.size());
        for (const auto& member : st.m_CEnumMembers)
        {
            HashField(hasher, member.m_Name);
            HashField(hasher, member.m_Value);
        }
    }

    HashU64(hasher, module.m_Enumerations.size());
    for (const auto& en : module.m_Enumerations)
    {
        HashTargetConditions(hasher, en.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, en.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, en.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashField(hasher, en.m_Name);
        HashField(hasher, en.m_ModuleName);
        HashBool(hasher, en.m_PublicSymbol);
        HashOptionalType(hasher, en.m_ReprType, 0);
        HashOptionalType(hasher, en.m_ColonSingleTarget, 0);
        HashBool(hasher, en.m_RefEnum);
        HashBool(hasher, en.m_Linear);
        HashBool(hasher, en.m_UnsafeShare);
        HashBool(hasher, en.m_UnsafeTransfer);
        HashBool(hasher, en.m_UnsafeReloadSafe);
        HashBool(hasher, en.m_NotShare);
        HashBool(hasher, en.m_NotTransfer);
        HashBool(hasher, en.m_NotReloadSafe);
        HashBool(hasher, en.m_NotCopy);
        HashBool(hasher, en.m_PromisedCopy);
        HashBool(hasher, en.m_PromisedPlain);
        HashBool(hasher, en.HasDestructor());
        HashMarkerNeeds(hasher, en.m_ShareNeeds);
        HashMarkerNeeds(hasher, en.m_TransferNeeds);
        HashMarkerNeeds(hasher, en.m_ReloadSafeNeeds);
        HashMarkerNeeds(hasher, en.m_CopyNeeds);
        HashMarkerNeeds(hasher, en.m_PlainNeeds);
        HashBuiltinAnnotations(hasher, en.m_Annotations);
        HashUserAnnotations(hasher, en.m_UserAnnotations);
        HashGenericParams(hasher, en.m_Generics, 0);
        HashU64(hasher, en.m_Variants.size());
        for (const auto& var : en.m_Variants)
        {
            HashField(hasher, var.m_Name);
            HashBool(hasher, var.m_Wraps);
            HashBool(hasher, var.m_Inactive);
            HashBool(hasher, var.m_HasDiscriminant);
            if (var.m_HasDiscriminant)
            {
                HashExprAst(hasher, var.m_Discriminant.get());
            }
            HashTargetConditions(hasher, var.m_TargetConditions);
            HashUserAnnotations(hasher, var.m_UserAnnotations);
            HashU64(hasher, var.m_Fields.size());
            for (const auto& field : var.m_Fields)
            {
                HashFieldDecl(hasher, field);
            }
        }
    }

    HashU64(hasher, module.m_Interfaces.size());
    for (const auto& iface : module.m_Interfaces)
    {
        HashTargetConditions(hasher, iface.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, iface.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, iface.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashField(hasher, iface.m_Name);
        HashField(hasher, iface.m_ModuleName);
        HashBool(hasher, iface.m_PublicSymbol);
        HashBool(hasher, iface.m_UnsafeInterface);
        HashBuiltinAnnotations(hasher, iface.m_Annotations);
        HashGenericParams(hasher, iface.m_Generics, 0);
        HashU64(hasher, iface.m_Parents.size());
        for (const auto& parent : iface.m_Parents)
        {
            HashParseStableType(hasher, parent.m_Type, 0);
        }
        HashU64(hasher, iface.m_Requirements.size());
        for (const auto& req : iface.m_Requirements)
        {
            HashFunctionHeader(hasher, unit, req);
            HashBool(hasher, req.m_HasDefaultBody);
            if (req.m_HasDefaultBody || req.m_Body != nullptr)
            {
                HashFunctionBodyPayload(hasher, unit, req);
            }
        }
        HashU64(hasher, iface.m_Types.size());
        for (const auto& assoc : iface.m_Types)
        {
            HashField(hasher, assoc.m_Name);
            HashOptionalType(hasher, assoc.m_Type, 0);
            HashBool(hasher, assoc.m_Ref);
            HashGenericParams(hasher, assoc.m_Bound, 0);
        }
        HashU64(hasher, iface.m_Constants.size());
        for (const auto& assoc : iface.m_Constants)
        {
            HashField(hasher, assoc.m_Name);
            HashParseStableType(hasher, assoc.m_Type, 0);
        }
    }

    HashU64(hasher, module.m_Aliases.size());
    for (const auto& alias : module.m_Aliases)
    {
        HashTargetConditions(hasher, alias.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, alias.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, alias.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashField(hasher, alias.m_Name);
        HashBool(hasher, alias.m_PublicSymbol);
        HashGenericParams(hasher, alias.m_Generics, 0);
        HashParseStableType(hasher, alias.m_Target, 0);
    }

    HashU64(hasher, module.m_Constants.size());
    for (const auto& constant : module.m_Constants)
    {
        HashTargetConditions(hasher, constant.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, constant.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, constant.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashField(hasher, constant.m_Name);
        HashBool(hasher, constant.m_PublicSymbol);
        HashBool(hasher, constant.m_Late);
        HashParseStableType(hasher, constant.m_Type, 0);
        if (constant.m_Expr != nullptr && HasNonEmptySourceSlice(unit, constant.m_Expr->m_Span))
        {
            HashField(hasher, SourceSlice(unit, constant.m_Expr->m_Span));
        }
        else
        {
            HashExprAst(hasher, constant.m_Expr.Get());
        }
    }

    HashU64(hasher, module.m_Globals.size());
    for (const auto& global : module.m_Globals)
    {
        HashTargetConditions(hasher, global.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, global.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, global.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashField(hasher, global.m_Name);
        HashBool(hasher, global.m_PublicSymbol);
        HashBool(hasher, global.m_MutableBinding);
        HashBool(hasher, global.m_CExtern);
        HashBool(hasher, global.m_Dllimport);
        HashBool(hasher, global.m_IsStatic);
        HashBool(hasher, global.m_PerThread);
        HashParseStableType(hasher, global.m_Type, 0);
        HashOptionalType(hasher, global.m_Annotation, 0);
        HashBuiltinAnnotations(hasher, global.m_Annotations);
        HashUserAnnotations(hasher, global.m_UserAnnotations);
        if (global.m_Initializer != nullptr && HasNonEmptySourceSlice(unit, global.m_Initializer->m_Span))
        {
            HashField(hasher, SourceSlice(unit, global.m_Initializer->m_Span));
        }
        else
        {
            HashExprAst(hasher, global.m_Initializer.Get());
        }
    }

    HashU64(hasher, module.m_Conformances.size());
    for (const auto& conf : module.m_Conformances)
    {
        HashTargetConditions(hasher, conf.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, conf.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, conf.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashParseStableType(hasher, conf.m_InterfaceType, 0);
        HashParseStableType(hasher, conf.m_Target, 0);
        HashBool(hasher, conf.m_UnsafeMarker);
        HashBool(hasher, conf.m_Negated);
        HashBool(hasher, conf.m_Statement);
        HashField(hasher, conf.m_DelegateField);
        HashGenericParams(hasher, conf.m_StatementGenerics, 0);
    }

    HashU64(hasher, module.m_AssociatedDefinitions.size());
    for (const auto& def : module.m_AssociatedDefinitions)
    {
        HashTargetConditions(hasher, def.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, def.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, def.m_Span));
            continue;
        }
        HashField(hasher, "ast_decl");
        HashParseStableType(hasher, def.m_Owner, 0);
        HashOptionalType(hasher, def.m_Interface, 0);
        HashField(hasher, def.m_Name);
        HashParseStableType(hasher, def.m_Type, 0);
        HashBool(hasher, def.m_Statement);
    }

    HashU64(hasher, module.m_StaticAsserts.size());
    for (const auto& sa : module.m_StaticAsserts)
    {
        HashTargetConditions(hasher, sa.m_TargetConditions);
        if (HasNonEmptySourceSlice(unit, sa.m_Span))
        {
            HashField(hasher, "src_decl");
            HashField(hasher, SourceSlice(unit, sa.m_Span));
        }
        else if (sa.m_Expr != nullptr && HasNonEmptySourceSlice(unit, sa.m_Expr->m_Span))
        {
            HashField(hasher, SourceSlice(unit, sa.m_Expr->m_Span));
        }
        else
        {
            HashExprAst(hasher, sa.m_Expr.Get());
        }
    }

    // Hash all non-synthetic function headers. Hash bodies for ALL excluded functions
    // (generics, const fns, async fns, public single-return projections, const_for, etc.)
    // while omitting bodies of eligible plain and private non-projection single-return fns.
    size_t nonSyntheticCount = 0;
    for (const auto& fn : module.m_Functions)
    {
        if (!IsSyntheticFunction(fn))
        {
            ++nonSyntheticCount;
        }
    }
    HashU64(hasher, nonSyntheticCount);
    for (const auto& fn : module.m_Functions)
    {
        if (IsSyntheticFunction(fn))
        {
            continue;
        }
        HashFunctionHeader(hasher, unit, fn);
        if (unit.m_SnapshotHydrated)
        {
            HashBool(hasher, true);
            HashU64(hasher, fn.m_ReplacesParameters.size());
            for (const bool k_Rep : fn.m_ReplacesParameters)
            {
                HashBool(hasher, k_Rep);
            }
            HashBool(hasher, fn.m_InferredReceiverView.m_Active);
            HashU64(hasher, fn.m_InferredReceiverView.m_Entries.size());
            for (const auto& entry : fn.m_InferredReceiverView.m_Entries)
            {
                HashU64(hasher, entry.m_FieldNames.size());
                for (const auto& name : entry.m_FieldNames)
                {
                    HashField(hasher, name);
                }
                HashU64(hasher, entry.m_FieldIndices.size());
                for (const size_t k_Idx : entry.m_FieldIndices)
                {
                    HashU64(hasher, k_Idx);
                }
                HashBool(hasher, entry.m_Exclusive);
            }
        }
        else
        {
            HashBool(hasher, false);
        }
        const EligibilityResult k_Elig = ClassifyFunctionEligibilityNoIds(unit, fn);
        if (!k_Elig.m_Eligible)
        {
            HashFunctionBodyPayload(hasher, unit, fn);
        }
    }

    return hasher.GetDigest();
}

auto ComputeUpstreamSurfaceDigestWithCache(const Digest& secret, const Program& program, size_t unitIndex,
                                           const std::vector<size_t>& deps,
                                           const std::vector<Digest>* cachedDeclDigests) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_UpstreamDomain);
    if (unitIndex >= program.m_Units.size() || program.m_Units[unitIndex] == nullptr)
    {
        HashField(hasher, "invalid_unit");
        return hasher.GetDigest();
    }

    const Unit& root = *program.m_Units[unitIndex];
    // Hash root's own canonical import bindings, symbol alias bindings, and builtin type bindings.
    HashU64(hasher, root.m_Imports.size());
    for (const auto& [k_Alias, k_TargetIdx] : root.m_Imports)
    {
        HashField(hasher, k_Alias);
        HashUnitRef(hasher, program, k_TargetIdx);
    }
    HashU64(hasher, root.m_ImportPaths.size());
    for (const auto& [k_Path, k_TargetIdx] : root.m_ImportPaths)
    {
        HashField(hasher, k_Path);
        HashUnitRef(hasher, program, k_TargetIdx);
    }
    HashU64(hasher, root.m_ImportedSymbols.size());
    for (const auto& [k_Alias, k_Sym] : root.m_ImportedSymbols)
    {
        HashField(hasher, k_Alias);
        HashU8(hasher, static_cast<uint8_t>(k_Sym.m_Kind));
        HashUnitRef(hasher, program, k_Sym.m_Unit);
        HashField(hasher, k_Sym.m_Name);
        HashBool(hasher, k_Sym.m_Reexported);
    }
    HashU64(hasher, root.m_SymbolPaths.size());
    for (const auto& [k_Path, k_Sym] : root.m_SymbolPaths)
    {
        HashField(hasher, k_Path);
        HashU8(hasher, static_cast<uint8_t>(k_Sym.m_Kind));
        HashUnitRef(hasher, program, k_Sym.m_Unit);
        HashField(hasher, k_Sym.m_Name);
        HashBool(hasher, k_Sym.m_Reexported);
    }
    HashU64(hasher, root.m_BuiltinTypes.size());
    for (const auto& [k_Alias, k_Item] : root.m_BuiltinTypes)
    {
        HashField(hasher, k_Alias);
        HashU8(hasher, static_cast<uint8_t>(k_Item));
    }

    HashU64(hasher, deps.size());
    for (const size_t k_DepIdx : deps)
    {
        const Unit& depUnit = *program.m_Units[k_DepIdx];
        HashUnitRef(hasher, program, k_DepIdx);
        if (cachedDeclDigests != nullptr && k_DepIdx < cachedDeclDigests->size())
        {
            HashField(hasher, (*cachedDeclDigests)[k_DepIdx]);
        }
        else
        {
            HashField(hasher, ComputeUnitDeclSurfaceDigest(secret, depUnit));
        }
        uint64_t reexportCount = 0;
        for (const auto& imp : depUnit.m_Module.m_Imports)
        {
            if (imp.m_PublicSymbol)
            {
                ++reexportCount;
            }
        }
        HashU64(hasher, reexportCount);
        for (const auto& imp : depUnit.m_Module.m_Imports)
        {
            if (imp.m_PublicSymbol)
            {
                HashField(hasher, imp.m_Path);
                HashField(hasher, imp.m_Alias);
            }
        }
    }

    return hasher.GetDigest();
}

auto ComputeUpstreamSurfaceDigest(const Digest& secret, const Program& program, size_t unitIndex) -> Digest
{
    const std::vector<size_t> k_Deps = CollectReachableUpstreamUnits(program, unitIndex);
    return ComputeUpstreamSurfaceDigestWithCache(secret, program, unitIndex, k_Deps, nullptr);
}

auto ComputeFnOwnershipKey(const Digest& secret, const Digest& contextDigest, const Digest& bodyDigest,
                           const Digest& unitDeclDigest, const Digest& upstreamDigest, const Function& fn) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_OwnershipDomain);
    HashField(hasher, contextDigest);
    HashField(hasher, bodyDigest);
    HashField(hasher, unitDeclDigest);
    HashField(hasher, upstreamDigest);
    HashField(hasher, fn.m_Name);
    HashU64(hasher, fn.m_Parameters.size());
    for (const auto& param : fn.m_Parameters)
    {
        HashField(hasher, param.m_Name);
        HashBool(hasher, param.m_MutableBinding);
        HashBool(hasher, param.m_Params);
        HashBool(hasher, param.m_Pinning);
        HashBool(hasher, param.m_HasDefault);
    }
    // Parse-stable borrow policy fields only (bodyDigest already covers exact source header).
    HashField(hasher, fn.m_BorrowFrom);
    HashU64(hasher, fn.m_BorrowFromFields.size());
    for (const auto& field : fn.m_BorrowFromFields)
    {
        HashField(hasher, field);
    }
    HashU64(hasher, fn.m_BorrowFromMore.size());
    for (const auto& name : fn.m_BorrowFromMore)
    {
        HashField(hasher, name);
    }
    HashBool(hasher, fn.m_Receiver);
    HashU8(hasher, static_cast<uint8_t>(fn.m_WrittenReceiverMode));
    HashU64(hasher, fn.m_ReceiverViewEntries.size());
    for (const auto& entry : fn.m_ReceiverViewEntries)
    {
        HashField(hasher, entry);
    }
    HashBool(hasher, fn.m_ReceiverViewWritten);
    // Parse-stable safety / ABI / target policy fields.
    HashBool(hasher, fn.m_PublicSymbol);
    HashBool(hasher, fn.m_PackageOnly);
    HashBool(hasher, fn.m_UnsafeFunction);
    HashBool(hasher, fn.m_ConstFn);
    HashBool(hasher, fn.m_AsyncFunction);
    HashBool(hasher, fn.m_NeverResult);
    HashU8(hasher, static_cast<uint8_t>(fn.m_CAbi));
    HashBool(hasher, fn.m_CVariadic);
    HashU8(hasher, static_cast<uint8_t>(fn.m_Abi));
    HashBool(hasher, fn.m_Builtin);
    HashU64(hasher, fn.m_TargetFeatures.size());
    for (const auto& feat : fn.m_TargetFeatures)
    {
        HashField(hasher, feat);
    }
    HashTargetConditions(hasher, fn.m_TargetConditions);
    HashBuiltinAnnotations(hasher, fn.m_Annotations);
    HashUserAnnotations(hasher, fn.m_UserAnnotations);
    return hasher.GetDigest();
}

auto IsNonProjectionSingleReturn(const Function& fn) -> bool
{
    if (!IsSingleReturnShape(fn))
    {
        return false;
    }
    // Never mark a public, package-exported, C-exported, conformance-qualified, destructor, or
    // inline-hinted single-return function eligible for Stage C reuse.
    if (fn.m_PublicSymbol || fn.m_PackageOnly || fn.m_CAbi != Function::CAbi::None ||
        fn.m_ConformanceQualifier.HasValue() || fn.m_InlineHint == "inline" || fn.m_Name.starts_with("$drop."))
    {
        return false;
    }
    if (!fn.m_Generics.empty() || fn.m_ConstFn || fn.m_AsyncFunction || fn.m_Closure || fn.m_Instance ||
        fn.m_NeverResult || !ExtraExclusionReason(fn).empty() || ContainsConstFor(*fn.m_Body))
    {
        return false;
    }
    const Stmt& retStmt = *fn.m_Body->m_Statements[0];
    if (retStmt.m_Expr == nullptr)
    {
        return true;
    }
    // Purely syntactic check (identical before and after Check()).
    return !IsSyntacticProjectionExpr(*retStmt.m_Expr);
}

auto CollectDirectCalleeIds(const Program& program, const Unit& unit, const Function& fn) -> std::vector<std::string>
{
    const size_t k_UnitIdx = FindUnitIndex(program, unit);
    if (k_UnitIdx >= program.m_Units.size())
    {
        return {};
    }
    const CalleeIndex k_Index = BuildCalleeIndex(program);
    const std::vector<size_t> k_Reachable = CollectReachableUpstreamUnits(program, k_UnitIdx);
    return CollectCalleeIdsWithIndex(program, unit, k_UnitIdx, k_Reachable, fn, k_Index);
}

auto PropagateDirtyScc(const std::vector<FnReuseGraphNode>& nodes) -> std::unordered_map<std::string, std::string_view>
{
    struct CompactNode
    {
        std::string m_Id;
        bool m_LocallyDirty = false;
        std::vector<std::string> m_Deps;
    };

    std::vector<CompactNode> graph;
    graph.reserve(nodes.size());
    std::unordered_map<std::string, size_t> idToIndex;
    idToIndex.reserve(nodes.size());
    for (const auto& node : nodes)
    {
        const auto [k_It, k_Inserted] = idToIndex.emplace(node.m_Id, graph.size());
        if (k_Inserted)
        {
            graph.push_back({node.m_Id, node.m_LocallyDirty, node.m_Deps});
        }
        else
        {
            CompactNode& existing = graph[k_It->second];
            existing.m_LocallyDirty = existing.m_LocallyDirty || node.m_LocallyDirty;
            existing.m_Deps.insert(existing.m_Deps.end(), node.m_Deps.begin(), node.m_Deps.end());
        }
    }

    const size_t k_Count = graph.size();
    std::vector<std::vector<size_t>> adj(k_Count);
    std::vector<uint8_t> hasMissingDep(k_Count, 0);
    for (size_t u = 0; u < k_Count; ++u)
    {
        for (const auto& depId : graph[u].m_Deps)
        {
            const auto k_DepIt = idToIndex.find(depId);
            if (k_DepIt == idToIndex.end())
            {
                hasMissingDep[u] = 1;
            }
            else
            {
                adj[u].push_back(k_DepIt->second);
            }
        }
        std::ranges::sort(adj[u]);
        adj[u].erase(std::unique(adj[u].begin(), adj[u].end()), adj[u].end());
    }

    // Iterative Tarjan's SCC algorithm. Produces SCCs in reverse topological order:
    // for every cross-SCC edge u -> v, sccId[v] is popped before sccId[u].
    constexpr size_t k_Unvisited = static_cast<size_t>(-1);
    std::vector<size_t> disc(k_Count, k_Unvisited);
    std::vector<size_t> low(k_Count, 0);
    std::vector<uint8_t> onStack(k_Count, 0);
    std::vector<size_t> tarjanStack;
    tarjanStack.reserve(k_Count);
    std::vector<size_t> sccOf(k_Count, k_Unvisited);
    std::vector<std::vector<size_t>> sccs;

    struct CallFrame
    {
        size_t m_Node = 0;
        size_t m_NextEdge = 0;
    };
    std::vector<CallFrame> dfs;
    size_t nextDisc = 0;

    for (size_t start = 0; start < k_Count; ++start)
    {
        if (disc[start] != k_Unvisited)
        {
            continue;
        }
        disc[start] = low[start] = nextDisc++;
        tarjanStack.push_back(start);
        onStack[start] = 1;
        dfs.push_back({start, 0});

        while (!dfs.empty())
        {
            CallFrame& frame = dfs.back();
            const size_t k_U = frame.m_Node;
            if (frame.m_NextEdge < adj[k_U].size())
            {
                const size_t k_V = adj[k_U][frame.m_NextEdge++];
                if (disc[k_V] == k_Unvisited)
                {
                    disc[k_V] = low[k_V] = nextDisc++;
                    tarjanStack.push_back(k_V);
                    onStack[k_V] = 1;
                    dfs.push_back({k_V, 0});
                }
                else if (onStack[k_V])
                {
                    low[k_U] = std::min(low[k_U], disc[k_V]);
                }
                continue;
            }

            if (low[k_U] == disc[k_U])
            {
                const size_t k_SccIdx = sccs.size();
                std::vector<size_t> members;
                while (true)
                {
                    const size_t k_W = tarjanStack.back();
                    tarjanStack.pop_back();
                    onStack[k_W] = 0;
                    sccOf[k_W] = k_SccIdx;
                    members.push_back(k_W);
                    if (k_W == k_U)
                    {
                        break;
                    }
                }
                sccs.push_back(std::move(members));
            }
            dfs.pop_back();
            if (!dfs.empty())
            {
                const size_t k_Parent = dfs.back().m_Node;
                low[k_Parent] = std::min(low[k_Parent], low[k_U]);
            }
        }
    }

    std::vector<uint8_t> sccDirty(sccs.size(), 0);
    std::unordered_map<std::string, std::string_view> result;
    for (size_t sccIdx = 0; sccIdx < sccs.size(); ++sccIdx)
    {
        const auto& members = sccs[sccIdx];
        const bool k_IsCycle = members.size() > 1;
        bool hasLocal = false;
        bool hasMissing = false;
        bool hasDirtyDep = false;

        for (const size_t k_U : members)
        {
            if (graph[k_U].m_LocallyDirty)
            {
                hasLocal = true;
            }
            if (hasMissingDep[k_U])
            {
                hasMissing = true;
            }
            for (const size_t k_V : adj[k_U])
            {
                if (sccOf[k_V] != sccIdx && sccDirty[sccOf[k_V]])
                {
                    hasDirtyDep = true;
                }
            }
        }

        if (!hasLocal && !hasMissing && !hasDirtyDep)
        {
            continue;
        }
        sccDirty[sccIdx] = 1;
        for (const size_t k_U : members)
        {
            if (graph[k_U].m_LocallyDirty)
            {
                result.emplace(graph[k_U].m_Id, "locally_dirty");
            }
            else if (k_IsCycle)
            {
                result.emplace(graph[k_U].m_Id, "scc_dirty");
            }
            else if (hasMissingDep[k_U])
            {
                result.emplace(graph[k_U].m_Id, "dep_missing");
            }
            else
            {
                result.emplace(graph[k_U].m_Id, "callee_dirty");
            }
        }
    }

    return result;
}

auto PlanFunctionReuse(const Program& program, const Digest& secret, const Digest& contextDigest,
                       const FnSummaryFile* previous, FnReuseMode mode, bool materializingForBuild) -> FnReusePlan
{
    FnReusePlan plan;
    plan.m_Stats.m_Mode = mode;
    if (mode == FnReuseMode::Off)
    {
        return plan;
    }

    std::unordered_map<std::string, const FnBodyRecord*> previousById;
    IndexUniquePreviousRecords(previous, previousById);

    const auto k_IdCounts = BuildIdCounts(program);
    const CalleeIndex k_CalleeIndex = BuildCalleeIndex(program);

    const size_t k_UnitCount = program.m_Units.size();
    std::vector<Digest> unitDeclDigests(k_UnitCount);
    std::vector<std::vector<size_t>> unitReachableDeps(k_UnitCount);
    std::vector<Digest> upstreamDigests(k_UnitCount);
    for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
    {
        if (program.m_Units[unitIdx] == nullptr)
        {
            continue;
        }
        unitDeclDigests[unitIdx] = ComputeUnitDeclSurfaceDigest(secret, *program.m_Units[unitIdx]);
    }
    for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
    {
        if (program.m_Units[unitIdx] == nullptr || program.m_Units[unitIdx]->m_SnapshotHydrated)
        {
            continue;
        }
        unitReachableDeps[unitIdx] = CollectReachableUpstreamUnits(program, unitIdx);
        upstreamDigests[unitIdx] = ComputeUpstreamSurfaceDigestWithCache(secret, program, unitIdx,
                                                                         unitReachableDeps[unitIdx], &unitDeclDigests);
    }

    // Pass 1: classify all functions and compute parse-stable digests for eligible functions.
    std::vector<PlannedFnMeta> eligibleMetas;
    std::unordered_map<std::string, size_t> metaById;
    std::vector<size_t> decisionMetaIdx;
    for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
    {
        if (program.m_Units[unitIdx] == nullptr || program.m_Units[unitIdx]->m_SnapshotHydrated)
        {
            continue;
        }
        const Unit& unit = *program.m_Units[unitIdx];
        for (size_t fnIdx = 0; fnIdx < unit.m_Module.m_Functions.size(); ++fnIdx)
        {
            const Function& fn = unit.m_Module.m_Functions[fnIdx];
            if (IsSyntheticFunction(fn))
            {
                continue;
            }
            FnReuseDecision decision;
            decision.m_UnitIndex = unitIdx;
            decision.m_FnIndex = fnIdx;
            decision.m_StableId = ComputeFnStableId(unit, fn);

            const EligibilityResult k_Elig = ClassifyFunctionEligibility(unit, fn, decision.m_StableId, k_IdCounts);
            if (!k_Elig.m_Eligible)
            {
                decision.m_Reusable = false;
                decision.m_Stage = k_Elig.m_Stage;
                decision.m_Reason = k_Elig.m_Reason;
                ++plan.m_Stats.m_Excluded;
                if (!decision.m_StableId.empty())
                {
                    plan.m_DecisionById.emplace(decision.m_StableId, plan.m_Decisions.size());
                }
                plan.m_Decisions.push_back(std::move(decision));
                decisionMetaIdx.push_back(static_cast<size_t>(-1));
                continue;
            }

            std::vector<std::string> directCallees =
                CollectCalleeIdsWithIndex(program, unit, unitIdx, unitReachableDeps[unitIdx], fn, k_CalleeIndex);
            FnReuseStage stage = k_Elig.m_Stage;
            if (stage != FnReuseStage::NonProjectionSingleReturnC)
            {
                stage = directCallees.empty() ? FnReuseStage::LeafA : FnReuseStage::CallsB;
            }

            const Digest k_BodyDigest = ComputeFnBodyDigest(secret, unit, fn);
            const Digest k_OwnershipKey = ComputeFnOwnershipKey(secret, contextDigest, k_BodyDigest,
                                                                unitDeclDigests[unitIdx], upstreamDigests[unitIdx], fn);

            const size_t k_MetaIdx = eligibleMetas.size();
            metaById.emplace(decision.m_StableId, k_MetaIdx);
            eligibleMetas.push_back({unitIdx, fnIdx, decision.m_StableId, stage, unitDeclDigests[unitIdx],
                                     upstreamDigests[unitIdx], k_BodyDigest, k_OwnershipKey, std::move(directCallees)});

            decision.m_Stage = stage;
            ++plan.m_Stats.m_Eligible;
            plan.m_DecisionById.emplace(decision.m_StableId, plan.m_Decisions.size());
            plan.m_Decisions.push_back(std::move(decision));
            decisionMetaIdx.push_back(k_MetaIdx);
        }
    }

    // Pass 2: check local record matches and build SCC graph over eligible functions.
    std::vector<FnReuseGraphNode> graphNodes;
    graphNodes.reserve(eligibleMetas.size());
    std::vector<std::string_view> localReasons(eligibleMetas.size());
    std::vector<const FnBodyRecord*> matchedRecords(eligibleMetas.size(), nullptr);

    for (size_t i = 0; i < eligibleMetas.size(); ++i)
    {
        const PlannedFnMeta& meta = eligibleMetas[i];
        const auto k_PrevIt = previousById.find(meta.m_StableId);
        const FnBodyRecord* rec = k_PrevIt != previousById.end() ? k_PrevIt->second : nullptr;
        matchedRecords[i] = rec;

        std::string_view reason;
        if (rec == nullptr)
        {
            reason = "no_previous_record";
        }
        else if (!RecordWithinCodecBounds(*rec))
        {
            reason = "invalid_record";
        }
        else
        {
            reason = CheckRecordMatch(*rec, contextDigest, meta, metaById, eligibleMetas);
        }
        localReasons[i] = reason;

        FnReuseGraphNode node;
        node.m_Id = meta.m_StableId;
        node.m_LocallyDirty = !reason.empty() && reason != "dep_changed";
        for (const auto& calleeId : meta.m_DirectCallees)
        {
            if (calleeId != meta.m_StableId && metaById.contains(calleeId))
            {
                AddUnique(node.m_Deps, calleeId);
            }
        }
        if (rec != nullptr)
        {
            for (const auto& dep : rec->m_Dependencies)
            {
                if (dep.m_TargetId != meta.m_StableId && metaById.contains(dep.m_TargetId))
                {
                    AddUnique(node.m_Deps, dep.m_TargetId);
                }
            }
        }
        graphNodes.push_back(std::move(node));
    }

    // Pass 3: propagate dirty state across SCCs and downstream consumers.
    const auto k_DirtyMap = PropagateDirtyScc(graphNodes);

    for (size_t d = 0; d < plan.m_Decisions.size(); ++d)
    {
        const size_t k_MetaIdx = decisionMetaIdx[d];
        if (k_MetaIdx == static_cast<size_t>(-1))
        {
            continue;
        }
        FnReuseDecision& decision = plan.m_Decisions[d];
        const std::string_view k_LocalReason = localReasons[k_MetaIdx];
        const auto k_DirtyIt = k_DirtyMap.find(decision.m_StableId);

        if (k_LocalReason.empty() && k_DirtyIt == k_DirtyMap.end())
        {
            ++plan.m_Stats.m_PredictedHits;
            if (materializingForBuild)
            {
                decision.m_Reusable = false;
                decision.m_Reason = "materialized_for_build";
                decision.m_Record = nullptr;
                ++plan.m_Stats.m_MaterializedForLowering;
            }
            else
            {
                decision.m_Reusable = true;
                decision.m_Reason = "reusable";
                decision.m_Record = matchedRecords[k_MetaIdx];
            }
            continue;
        }

        decision.m_Reusable = false;
        decision.m_Record = nullptr;
        if (!k_LocalReason.empty() &&
            !(k_LocalReason == "dep_changed" && k_DirtyIt != k_DirtyMap.end() && k_DirtyIt->second == "scc_dirty"))
        {
            decision.m_Reason = k_LocalReason;
            if (k_LocalReason == "body_changed")
            {
                ++plan.m_Stats.m_BodyChanged;
            }
            else if (IsLocalInvalidationReason(k_LocalReason) || k_LocalReason == "invalid_record")
            {
                ++plan.m_Stats.m_DepInvalidated;
            }
        }
        else
        {
            decision.m_Reason = k_DirtyIt != k_DirtyMap.end() ? k_DirtyIt->second : k_LocalReason;
            if (decision.m_Reason == "scc_dirty")
            {
                ++plan.m_Stats.m_SccInvalidated;
            }
            else
            {
                ++plan.m_Stats.m_DepInvalidated;
            }
        }
    }

    plan.m_PreCheckMetas = std::move(eligibleMetas);
    return plan;
}

auto CollectFunctionSummaries(const Program& program, const Digest& secret, const Digest& contextDigest,
                              const FnReusePlan* appliedPlan, const FnSummaryFile* previous) -> FnSummaryFile
{
    FnSummaryFile file;

    std::unordered_map<std::string, const FnBodyRecord*> previousById;
    IndexUniquePreviousRecords(previous, previousById);

    const BodySummaries* summaries = program.m_BodySummaries;
    std::unordered_set<std::string> taintedFns;
    if (summaries != nullptr)
    {
        const std::lock_guard<std::mutex> k_Lock(summaries->m_TaintedFnsLock);
        taintedFns = summaries->m_TaintedFns;
    }

    std::vector<PlannedFnMeta> eligibleMetas;
    std::unordered_map<std::string, size_t> metaById;
    if (appliedPlan != nullptr && !appliedPlan->m_PreCheckMetas.empty())
    {
        eligibleMetas.reserve(appliedPlan->m_PreCheckMetas.size());
        metaById.reserve(appliedPlan->m_PreCheckMetas.size());
        for (const auto& pre : appliedPlan->m_PreCheckMetas)
        {
            if (pre.m_UnitIndex >= program.m_Units.size() || program.m_Units[pre.m_UnitIndex] == nullptr)
            {
                continue;
            }
            const auto& fns = program.m_Units[pre.m_UnitIndex]->m_Module.m_Functions;
            if (pre.m_FnIndex >= fns.size())
            {
                continue;
            }
            const Function& fn = fns[pre.m_FnIndex];
            if ((!fn.m_LinkName.empty() && taintedFns.contains(fn.m_LinkName)) || taintedFns.contains(pre.m_StableId))
            {
                continue;
            }
            const size_t k_MetaIdx = eligibleMetas.size();
            metaById.emplace(pre.m_StableId, k_MetaIdx);
            eligibleMetas.push_back(pre);
        }
    }
    else
    {
        const auto k_IdCounts = BuildIdCounts(program);
        const CalleeIndex k_CalleeIndex = BuildCalleeIndex(program);

        const size_t k_UnitCount = program.m_Units.size();
        std::vector<Digest> unitDeclDigests(k_UnitCount);
        std::vector<std::vector<size_t>> unitReachableDeps(k_UnitCount);
        std::vector<Digest> upstreamDigests(k_UnitCount);
        for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
        {
            if (program.m_Units[unitIdx] == nullptr)
            {
                continue;
            }
            unitDeclDigests[unitIdx] = ComputeUnitDeclSurfaceDigest(secret, *program.m_Units[unitIdx]);
        }
        for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
        {
            if (program.m_Units[unitIdx] == nullptr || program.m_Units[unitIdx]->m_SnapshotHydrated)
            {
                continue;
            }
            unitReachableDeps[unitIdx] = CollectReachableUpstreamUnits(program, unitIdx);
            upstreamDigests[unitIdx] = ComputeUpstreamSurfaceDigestWithCache(
                secret, program, unitIdx, unitReachableDeps[unitIdx], &unitDeclDigests);
        }

        for (size_t unitIdx = 0; unitIdx < k_UnitCount; ++unitIdx)
        {
            if (program.m_Units[unitIdx] == nullptr || program.m_Units[unitIdx]->m_SnapshotHydrated)
            {
                continue;
            }
            const Unit& unit = *program.m_Units[unitIdx];
            for (size_t fnIdx = 0; fnIdx < unit.m_Module.m_Functions.size(); ++fnIdx)
            {
                const Function& fn = unit.m_Module.m_Functions[fnIdx];
                if (IsSyntheticFunction(fn))
                {
                    continue;
                }
                const std::string k_StableId = ComputeFnStableId(unit, fn);
                const EligibilityResult k_Elig = ClassifyFunctionEligibility(unit, fn, k_StableId, k_IdCounts);
                if (!k_Elig.m_Eligible)
                {
                    continue;
                }
                if ((!fn.m_LinkName.empty() && taintedFns.contains(fn.m_LinkName)) || taintedFns.contains(k_StableId))
                {
                    continue;
                }

                std::vector<std::string> directCallees =
                    CollectCalleeIdsWithIndex(program, unit, unitIdx, unitReachableDeps[unitIdx], fn, k_CalleeIndex);
                FnReuseStage stage = k_Elig.m_Stage;
                if (stage != FnReuseStage::NonProjectionSingleReturnC)
                {
                    stage = directCallees.empty() ? FnReuseStage::LeafA : FnReuseStage::CallsB;
                }

                const Digest k_BodyDigest = ComputeFnBodyDigest(secret, unit, fn);
                const Digest k_OwnershipKey = ComputeFnOwnershipKey(
                    secret, contextDigest, k_BodyDigest, unitDeclDigests[unitIdx], upstreamDigests[unitIdx], fn);

                const size_t k_MetaIdx = eligibleMetas.size();
                metaById.emplace(k_StableId, k_MetaIdx);
                eligibleMetas.push_back({unitIdx, fnIdx, k_StableId, stage, unitDeclDigests[unitIdx],
                                         upstreamDigests[unitIdx], k_BodyDigest, k_OwnershipKey,
                                         std::move(directCallees)});
            }
        }
    }

    for (const auto& meta : eligibleMetas)
    {
        if (file.m_Records.size() >= k_FnSummaryRecordLimit)
        {
            break;
        }
        const Function& fn = program.m_Units[meta.m_UnitIndex]->m_Module.m_Functions[meta.m_FnIndex];
        if (fn.m_FnSummarySkipped)
        {
            const FnBodyRecord* carried = nullptr;
            if (appliedPlan != nullptr)
            {
                if (const auto k_It = appliedPlan->m_DecisionById.find(meta.m_StableId);
                    k_It != appliedPlan->m_DecisionById.end() && k_It->second < appliedPlan->m_Decisions.size())
                {
                    carried = appliedPlan->m_Decisions[k_It->second].m_Record;
                }
            }
            if (carried == nullptr)
            {
                if (const auto k_PrevIt = previousById.find(meta.m_StableId); k_PrevIt != previousById.end())
                {
                    carried = k_PrevIt->second;
                }
            }
            if (carried != nullptr && carried->m_StableId == meta.m_StableId && RecordWithinCodecBounds(*carried) &&
                CheckRecordMatch(*carried, contextDigest, meta, metaById, eligibleMetas).empty())
            {
                file.m_Records.push_back(*carried);
            }
            continue;
        }

        FnBodyRecord rec;
        rec.m_StableId = meta.m_StableId;
        rec.m_ContextDigest = contextDigest;
        rec.m_UnitDeclDigest = meta.m_UnitDeclDigest;
        rec.m_UpstreamDigest = meta.m_UpstreamDigest;
        rec.m_BodyDigest = meta.m_BodyDigest;
        rec.m_OwnershipKey = meta.m_OwnershipKey;
        rec.m_Stage = meta.m_Stage;
        rec.m_IsProjection = false;
        rec.m_ReplacesParameters = fn.m_ReplacesParameters;
        if (rec.m_ReplacesParameters.empty())
        {
            rec.m_ReplacesParameters.assign(fn.m_Parameters.size(), false);
        }
        rec.m_InferredReceiverView = fn.m_InferredReceiverView;

        for (const auto& calleeId : meta.m_DirectCallees)
        {
            if (calleeId == meta.m_StableId)
            {
                continue;
            }
            const auto k_CalleeIt = metaById.find(calleeId);
            if (k_CalleeIt == metaById.end())
            {
                continue;
            }
            const PlannedFnMeta& calleeMeta = eligibleMetas[k_CalleeIt->second];
            rec.m_Dependencies.push_back({FnDepFacet::Ownership, calleeId, calleeMeta.m_OwnershipKey});
            rec.m_Dependencies.push_back({FnDepFacet::Declaration, calleeId, calleeMeta.m_UnitDeclDigest});
        }
        std::ranges::sort(rec.m_Dependencies,
                          [](const FnDependency& a, const FnDependency& b)
                          {
                              if (a.m_Facet != b.m_Facet)
                              {
                                  return static_cast<uint8_t>(a.m_Facet) < static_cast<uint8_t>(b.m_Facet);
                              }
                              return a.m_TargetId < b.m_TargetId;
                          });
        rec.m_Dependencies.erase(std::unique(rec.m_Dependencies.begin(), rec.m_Dependencies.end()),
                                 rec.m_Dependencies.end());

        if (summaries != nullptr && !fn.m_LinkName.empty())
        {
            if (const auto k_FxIt = summaries->m_RecordedByFn.find(fn.m_LinkName);
                k_FxIt != summaries->m_RecordedByFn.end())
            {
                rec.m_Effects = k_FxIt->second;
            }
        }

        if (!RecordWithinCodecBounds(rec))
        {
            continue;
        }
        file.m_Records.push_back(std::move(rec));
    }

    std::ranges::sort(file.m_Records,
                      [](const FnBodyRecord& a, const FnBodyRecord& b)
                      {
                          return a.m_StableId < b.m_StableId;
                      });
    file.m_Records.erase(std::unique(file.m_Records.begin(), file.m_Records.end(),
                                     [](const FnBodyRecord& a, const FnBodyRecord& b)
                                     {
                                         return a.m_StableId == b.m_StableId;
                                     }),
                         file.m_Records.end());
    return file;
}

} // namespace Agni
