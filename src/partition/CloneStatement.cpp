#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/ConstStructFold.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
static auto EvalMetaConstBool(const Expr& e) -> std::optional<bool>
{
    if (e.m_Kind == Expr::Kind::Boolean && e.m_Constant)
    {
        return *e.m_Constant != 0;
    }
    if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "!" && e.m_Args.size() == 1 && e.m_Args[0])
    {
        if (const auto k_Inner = EvalMetaConstBool(*e.m_Args[0]))
        {
            return !*k_Inner;
        }
        return std::nullopt;
    }
    if (e.m_Kind == Expr::Kind::Binary && e.m_Args.size() == 2 && e.m_Args[0] && e.m_Args[1])
    {
        if (e.m_Text == "&&")
        {
            const auto k_L = EvalMetaConstBool(*e.m_Args[0]);
            if (k_L && !*k_L)
            {
                return false;
            }
            const auto k_R = EvalMetaConstBool(*e.m_Args[1]);
            if (k_L && k_R)
            {
                return *k_L && *k_R;
            }
            return std::nullopt;
        }
        if (e.m_Text == "||")
        {
            const auto k_L = EvalMetaConstBool(*e.m_Args[0]);
            if (k_L && *k_L)
            {
                return true;
            }
            const auto k_R = EvalMetaConstBool(*e.m_Args[1]);
            if (k_L && k_R)
            {
                return *k_L || *k_R;
            }
            return std::nullopt;
        }
        const auto k_IsIntOrBool = [](const Expr& x)
        {
            return (x.m_Kind == Expr::Kind::Integer || x.m_Kind == Expr::Kind::Boolean) && x.m_Constant;
        };
        if (k_IsIntOrBool(*e.m_Args[0]) && k_IsIntOrBool(*e.m_Args[1]))
        {
            const Wide& l = *e.m_Args[0]->m_Constant;
            const Wide& r = *e.m_Args[1]->m_Constant;
            if (e.m_Text == "==")
            {
                return l == r;
            }
            if (e.m_Text == "!=")
            {
                return l != r;
            }
            if (e.m_Text == "<")
            {
                return l < r;
            }
            if (e.m_Text == "<=")
            {
                return l <= r;
            }
            if (e.m_Text == ">")
            {
                return l > r;
            }
            if (e.m_Text == ">=")
            {
                return l >= r;
            }
        }
    }
    return std::nullopt;
}
auto ExtractDiscardedMetaObject(Expr& cond) -> E
{
    if (cond.m_Kind != Expr::Kind::Match || cond.m_Args.size() != 1 || !cond.m_Args[0] ||
        cond.m_Args[0]->m_Kind != Expr::Kind::Present || cond.m_Args[0]->m_Args.size() != 1 ||
        !cond.m_Args[0]->m_Args[0] || cond.m_Arms.size() != 2)
    {
        return {};
    }
    for (const auto& arm : cond.m_Arms)
    {
        if (!arm || arm->m_Guard || arm->m_Body || !arm->m_Expr || arm->m_Expr->m_Kind != Expr::Kind::Null ||
            (!arm->m_Symbols.empty() && arm->m_Symbols[0] >= 0))
        {
            return {};
        }
    }
    return std::move(cond.m_Args[0]->m_Args[0]);
}
} // namespace
auto Instantiator::Clone(const Stmt& s) -> S
{
    if (Bailed())
    {
        return MakeStmt();
    }
    if (s.m_Kind == Stmt::Kind::ConstFor && s.m_ConstFor && s.m_Body)
    {
        const std::string& siteModule = m_Program.m_Units[m_CurrentUnit]->m_Module.m_Name;
        auto out = MakeStmt();
        out->m_Kind = Stmt::Kind::ConstFor;
        out->m_Span = s.m_Span;
        out->m_Name = s.m_Name;
        out->m_Label = s.m_Label;
        out->m_Type = Type{"void"};
        out->m_Symbol = s.m_Symbol;
        if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Variants)
        {
            const Type k_Target = Substitute(s.m_ConstFor->m_TargetType);
            if (!IsMetaEnum(m_Program, k_Target))
            {
                Fail(m_RequestUnit, "E0102",
                     "type " + DisplayDiagnosticType(m_Program, k_Target) +
                         " does not implement meta::Enum (expected an `enum`)",
                     s.m_Span);
                return out;
            }
            const Enumeration* en = FindEnumeration(k_Target.m_Name);
            if (!en)
            {
                Fail(m_RequestUnit, "E0102",
                     "type " + DisplayDiagnosticType(m_Program, k_Target) + " is not a concrete enum", s.m_Span);
                return out;
            }
            for (size_t i = 0; i < en->m_Variants.size(); ++i)
            {
                if (en->m_Variants[i].m_Inactive)
                {
                    continue;
                }
                MetaScope scope;
                scope.m_Kind = MetaScope::Kind::Variant;
                scope.m_VarSymbol = s.m_Symbol;
                scope.m_TargetType = k_Target;
                scope.m_Enumeration = en;
                scope.m_VariantIndex = i;
                scope.m_SiteModule = siteModule;
                m_MetaScopes.push_back(std::move(scope));
                m_SymbolRemaps.emplace_back();
                out->m_Statements.push_back(Clone(*s.m_Body));
                m_SymbolRemaps.pop_back();
                m_MetaScopes.pop_back();
            }
            return out;
        }
        if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::VariantFields)
        {
            const MetaScope* parent = FindMetaScope(s.m_ConstFor->m_ParentVariantSymbol);
            if (!parent || parent->m_Kind != MetaScope::Kind::Variant || !parent->m_Enumeration)
            {
                Fail(m_RequestUnit, "E0805", "`v.fields()` has no enclosing `meta::variants<E>()` iteration", s.m_Span);
                return out;
            }
            const Enumeration* parentEnum = parent->m_Enumeration;
            const size_t k_ParentVariantIndex = parent->m_VariantIndex;
            const Type k_ParentTarget = parent->m_TargetType;
            const Variant& var = parentEnum->m_Variants[k_ParentVariantIndex];
            for (size_t i = 0; i < var.m_Fields.size(); ++i)
            {
                const Field& field = var.m_Fields[i];
                if (!s.m_ConstFor->m_Bounds.empty())
                {
                    if (!k_WritableProgram)
                    {
                        RequestSerialBail();
                        return out;
                    }
                    if (const auto k_Why = ConstForBoundMiss(MutableProgram(), s.m_ConstFor->m_Bounds[0], field.m_Type);
                        !k_Why.empty())
                    {
                        std::string chain;
                        for (const auto& step : m_InstantiationStack)
                        {
                            chain += (chain.empty() ? " (instantiation chain: " : " -> ") + step;
                        }
                        if (!chain.empty())
                        {
                            chain += ')';
                        }
                        std::string message = "variant '" + var.m_Name;
                        message.append("' field '").append(field.m_Name).append("' of ");
                        message.append(DisplayDiagnosticType(m_Program, k_ParentTarget));
                        message.append(" does not satisfy `const for` bound '");
                        message.append(s.m_ConstFor->m_Bounds[0].m_Name).append("': ");
                        message.append(k_Why).append(chain);
                        Fail(m_RequestUnit, "E0806", message, m_RequestSpan);
                        return out;
                    }
                }
                MetaScope scope;
                scope.m_Kind = MetaScope::Kind::VariantField;
                scope.m_VarSymbol = s.m_Symbol;
                scope.m_ParamName = s.m_ConstFor->m_ParamName;
                scope.m_TargetType = k_ParentTarget;
                scope.m_Enumeration = parentEnum;
                scope.m_VariantIndex = k_ParentVariantIndex;
                scope.m_FieldIndex = i;
                scope.m_FieldType = field.m_Type;
                scope.m_SiteModule = siteModule;
                if (!s.m_ConstFor->m_Bounds.empty())
                {
                    scope.m_BoundParam = s.m_ConstFor->m_Bounds[0];
                }
                m_MetaScopes.push_back(std::move(scope));
                m_SymbolRemaps.emplace_back();
                out->m_Statements.push_back(Clone(*s.m_Body));
                m_SymbolRemaps.pop_back();
                m_MetaScopes.pop_back();
            }
            return out;
        }
        if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::MethodSig)
        {
            out->m_Symbol = -1;
            const MetaScope* parent = FindMetaScope(s.m_ConstFor->m_ParentVariantSymbol);
            if (!parent || parent->m_Kind != MetaScope::Kind::Method || !parent->m_Method)
            {
                Fail(m_RequestUnit, "E0805", "`m.match_fn*()` has no enclosing `meta::methods<T>()` iteration",
                     s.m_Span);
                return out;
            }
            const MetaScope k_ParentCopy = *parent;
            std::vector<Type> mParams;
            Type mRet;
            std::shared_ptr<const InstanceCall> mCall;
            ResolveMetaMethodSig(k_ParentCopy, mParams, mRet, mCall);
            const size_t k_PrefixN = s.m_ConstFor->m_PrefixTypes.size();
            const size_t k_BoundsN = s.m_ConstFor->m_Bounds.size();
            if (k_BoundsN == 0)
            {
                return out;
            }
            const size_t k_TrailingN = k_BoundsN - 1;
            if (mParams.size() != k_PrefixN + k_TrailingN)
            {
                return out;
            }
            for (size_t k = 0; k < k_PrefixN; ++k)
            {
                if (Substitute(s.m_ConstFor->m_PrefixTypes[k]) != mParams[k])
                {
                    return out;
                }
            }
            if (!MethodCanBecomeFnPtr(*k_ParentCopy.m_Method, mRet))
            {
                Fail(m_RequestUnit, "E0901",
                     "method '" + k_ParentCopy.m_MethodShortName + "' cannot become a function pointer", s.m_Span);
                return out;
            }
            const auto k_BuildChain = [&]()
            {
                std::string chain;
                for (const auto& step : m_InstantiationStack)
                {
                    chain += (chain.empty() ? " (instantiation chain: " : " -> ") + step;
                }
                if (!chain.empty())
                {
                    chain += ')';
                }
                return chain;
            };
            for (size_t j = 0; j < k_TrailingN; ++j)
            {
                if (!k_WritableProgram)
                {
                    RequestSerialBail();
                    return out;
                }
                if (const auto k_Why =
                        ConstForBoundMiss(MutableProgram(), s.m_ConstFor->m_Bounds[j], mParams[k_PrefixN + j]);
                    !k_Why.empty())
                {
                    const std::string k_Message = "method '" + k_ParentCopy.m_MethodShortName + "' parameter " +
                                                  std::to_string(k_PrefixN + j) + " of " +
                                                  DisplayDiagnosticType(m_Program, k_ParentCopy.m_TargetType) +
                                                  " does not satisfy `const for` bound '" +
                                                  s.m_ConstFor->m_Bounds[j].m_Name + "': " + k_Why + k_BuildChain();
                    Fail(m_RequestUnit, "E0806", k_Message, m_RequestSpan);
                    return out;
                }
            }
            if (!k_WritableProgram)
            {
                RequestSerialBail();
                return out;
            }
            if (const auto k_Why = ConstForBoundMiss(MutableProgram(), s.m_ConstFor->m_Bounds.back(), mRet);
                !k_Why.empty())
            {
                const std::string k_Message = "method '" + k_ParentCopy.m_MethodShortName + "' return type of " +
                                              DisplayDiagnosticType(m_Program, k_ParentCopy.m_TargetType) +
                                              " does not satisfy `const for` bound '" +
                                              s.m_ConstFor->m_Bounds.back().m_Name + "': " + k_Why + k_BuildChain();
                Fail(m_RequestUnit, "E0806", k_Message, m_RequestSpan);
                return out;
            }
            MetaScope scope;
            scope.m_Kind = MetaScope::Kind::MethodSig;
            scope.m_VarSymbol = s.m_Symbol;
            scope.m_TargetType = k_ParentCopy.m_TargetType;
            scope.m_Structure = k_ParentCopy.m_Structure;
            scope.m_Method = k_ParentCopy.m_Method;
            scope.m_MethodIndex = k_ParentCopy.m_MethodIndex;
            scope.m_MethodShortName = k_ParentCopy.m_MethodShortName;
            scope.m_MethodUnit = k_ParentCopy.m_MethodUnit;
            scope.m_SiteModule = siteModule;
            for (size_t j = 0; j < k_TrailingN; ++j)
            {
                scope.m_TypeBindings.emplace_back(s.m_ConstFor->m_Bounds[j].m_Name, mParams[k_PrefixN + j]);
                scope.m_BoundParams.push_back(s.m_ConstFor->m_Bounds[j]);
            }
            scope.m_TypeBindings.emplace_back(s.m_ConstFor->m_Bounds.back().m_Name, mRet);
            scope.m_BoundParams.push_back(s.m_ConstFor->m_Bounds.back());
            m_MetaScopes.push_back(std::move(scope));
            m_SymbolRemaps.emplace_back();
            const Type k_ConcreteFn = Type::FunctionPointer(std::move(mParams), mRet);
            const int k_FSym = DeclareRemappedSymbol(s.m_Symbol);
            auto bindStmt = MakeStmt();
            bindStmt->m_Kind = Stmt::Kind::Binding;
            bindStmt->m_Span = s.m_Span;
            bindStmt->m_Name = s.m_Name;
            bindStmt->m_Type = k_ConcreteFn;
            bindStmt->m_Symbol = k_FSym;
            bindStmt->m_Expr = MakeFunctionPointer(k_ParentCopy, k_ConcreteFn, mCall, s.m_Span);
            auto iterBlock = MakeStmt();
            iterBlock->m_Kind = Stmt::Kind::Block;
            iterBlock->m_Span = s.m_Span;
            iterBlock->m_Type = Type{"void"};
            iterBlock->m_Statements.push_back(std::move(bindStmt));
            iterBlock->m_Statements.push_back(Clone(*s.m_Body));
            out->m_Statements.push_back(std::move(iterBlock));
            m_SymbolRemaps.pop_back();
            m_MetaScopes.pop_back();
            return out;
        }
        const Type k_Target = Substitute(s.m_ConstFor->m_TargetType);
        if (!IsMetaRecord(m_Program, k_Target))
        {
            Fail(m_RequestUnit, "E0102",
                 "type " + DisplayDiagnosticType(m_Program, k_Target) +
                     " does not implement meta::Record (expected a `struct` or `c "
                     "struct`)",
                 s.m_Span);
            return out;
        }
        const Structure* st = FindStructure(k_Target.m_Name);
        if (!st)
        {
            Fail(m_RequestUnit, "E0102",
                 "type " + DisplayDiagnosticType(m_Program, k_Target) + " is not a concrete struct", s.m_Span);
            return out;
        }
        if (s.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Methods)
        {
            const auto k_Methods = MetaCollectMethods(m_Program, *st, siteModule);
            for (size_t i = 0; i < k_Methods.size(); ++i)
            {
                MetaScope scope;
                scope.m_Kind = MetaScope::Kind::Method;
                scope.m_VarSymbol = s.m_Symbol;
                scope.m_TargetType = k_Target;
                scope.m_Structure = st;
                scope.m_Method = k_Methods[i].m_Fn;
                scope.m_MethodIndex = i;
                scope.m_MethodShortName = k_Methods[i].m_ShortName;
                scope.m_MethodUnit = k_Methods[i].m_UnitIndex;
                scope.m_SiteModule = siteModule;
                m_MetaScopes.push_back(std::move(scope));
                m_SymbolRemaps.emplace_back();
                out->m_Statements.push_back(Clone(*s.m_Body));
                m_SymbolRemaps.pop_back();
                m_MetaScopes.pop_back();
            }
            return out;
        }
        for (size_t i = 0; i < st->m_Fields.size(); ++i)
        {
            const Field& field = st->m_Fields[i];
            if (!MetaFieldVisible(*st, field, siteModule))
            {
                continue;
            }
            if (!s.m_ConstFor->m_Bounds.empty())
            {
                if (!k_WritableProgram)
                {
                    RequestSerialBail();
                    return out;
                }
                if (const auto k_Why = ConstForBoundMiss(MutableProgram(), s.m_ConstFor->m_Bounds[0], field.m_Type);
                    !k_Why.empty())
                {
                    std::string chain;
                    for (const auto& step : m_InstantiationStack)
                    {
                        chain += (chain.empty() ? " (instantiation chain: " : " -> ") + step;
                    }
                    if (!chain.empty())
                    {
                        chain += ')';
                    }
                    std::string message = "field '" + field.m_Name;
                    message.append("' of ").append(DisplayDiagnosticType(m_Program, k_Target));
                    message.append(" does not satisfy `const for` bound '");
                    message.append(s.m_ConstFor->m_Bounds[0].m_Name).append("': ");
                    message.append(k_Why).append(chain);
                    Fail(m_RequestUnit, "E0806", message, m_RequestSpan);
                    return out;
                }
            }
            MetaScope scope;
            scope.m_Kind = MetaScope::Kind::StructField;
            scope.m_VarSymbol = s.m_Symbol;
            scope.m_ParamName = s.m_ConstFor->m_ParamName;
            scope.m_TargetType = k_Target;
            scope.m_Structure = st;
            scope.m_FieldIndex = i;
            scope.m_FieldType = field.m_Type;
            scope.m_SiteModule = siteModule;
            if (!s.m_ConstFor->m_Bounds.empty())
            {
                scope.m_BoundParam = s.m_ConstFor->m_Bounds[0];
            }
            m_MetaScopes.push_back(std::move(scope));
            m_SymbolRemaps.emplace_back();
            out->m_Statements.push_back(Clone(*s.m_Body));
            m_SymbolRemaps.pop_back();
            m_MetaScopes.pop_back();
        }
        return out;
    }
    E preclonedCond;
    if (!m_MetaScopes.empty() && (s.m_Kind == Stmt::Kind::If || s.m_Kind == Stmt::Kind::IfLet) && s.m_Condition)
    {
        preclonedCond = Clone(*s.m_Condition);
        if (s.m_Kind == Stmt::Kind::If && preclonedCond)
        {
            if (const auto k_B = EvalMetaConstBool(*preclonedCond))
            {
                if (!*k_B)
                {
                    if (s.m_Otherwise)
                    {
                        return Clone(*s.m_Otherwise);
                    }
                }
                else if (s.m_Body)
                {
                    return Clone(*s.m_Body);
                }
                auto empty = MakeStmt();
                empty->m_Kind = Stmt::Kind::Block;
                empty->m_Span = s.m_Span;
                empty->m_Type = Type{"void"};
                return empty;
            }
        }
        if (s.m_Kind == Stmt::Kind::IfLet && preclonedCond)
        {
            if (preclonedCond->m_Kind == Expr::Kind::Null)
            {
                if (s.m_Otherwise)
                {
                    return Clone(*s.m_Otherwise);
                }
                auto empty = MakeStmt();
                empty->m_Kind = Stmt::Kind::Block;
                empty->m_Span = s.m_Span;
                empty->m_Type = Type{"void"};
                return empty;
            }
            if (auto discarded = ExtractDiscardedMetaObject(*preclonedCond))
            {
                auto block = MakeStmt();
                block->m_Kind = Stmt::Kind::Block;
                block->m_Span = s.m_Span;
                block->m_Type = Type{"void"};
                auto eval = MakeStmt();
                eval->m_Kind = Stmt::Kind::Expression;
                eval->m_Span = discarded->m_Span;
                eval->m_Type = discarded->m_Type;
                eval->m_Expr = std::move(discarded);
                block->m_Statements.push_back(std::move(eval));
                if (s.m_Otherwise)
                {
                    block->m_Statements.push_back(Clone(*s.m_Otherwise));
                }
                return block;
            }
        }
    }
    auto c = MakeStmt();
    c->m_Kind = s.m_Kind;
    c->m_Span = s.m_Span;
    c->m_Name = s.m_Name;
    c->m_Op = s.m_Op;
    c->m_Label = s.m_Label;
    c->m_LoopDepth = s.m_LoopDepth;
    c->m_MutableBinding = s.m_MutableBinding;
    c->m_UnsafeBlock = s.m_UnsafeBlock;
    c->m_RangeFor = s.m_RangeFor;
    c->m_ForIn = s.m_ForIn;
    c->m_ForExclusive = s.m_ForExclusive;
    c->m_ForEnumerate = s.m_ForEnumerate;
    c->m_DestructurePart = s.m_DestructurePart;
    c->m_DestructureEnd = s.m_DestructureEnd;
    c->m_ConsumeSelf = s.m_ConsumeSelf;
    c->m_AsyncLet = s.m_AsyncLet;
    if (s.m_Destructure)
    {
        auto pat = std::make_shared<Stmt::Destructure>(*s.m_Destructure);
        pat->m_Type = Substitute(pat->m_Type);
        c->m_Destructure = std::move(pat);
    }
    c->m_ConstFor = s.m_ConstFor;
    c->m_ValueFirst = s.m_ValueFirst;
    if (s.m_Annotation)
    {
        c->m_Annotation = Substitute(*s.m_Annotation);
    }
    c->m_Type = Substitute(s.m_Type);
    c->m_Symbol = (s.m_Kind == Stmt::Kind::Binding || s.m_Kind == Stmt::Kind::IfLet) ? DeclareRemappedSymbol(s.m_Symbol)
                                                                                     : s.m_Symbol;
    c->m_Expr = s.m_Expr ? Clone(*s.m_Expr) : nullptr;
    if (s.m_Place)
    {
        m_PreservePlace = (s.m_Kind == Stmt::Kind::Assign);
        c->m_Place = Clone(*s.m_Place);
        m_PreservePlace = false;
    }
    const bool k_ScopeLoopInit = s.m_Init != nullptr && !m_SymbolRemaps.empty();
    struct LoopRemapGuard
    {
        std::vector<std::unordered_map<int, int>>& m_Stack;
        bool m_Active = false;
        explicit LoopRemapGuard(std::vector<std::unordered_map<int, int>>& stack, bool active) : m_Stack(stack)
        {
            if (active)
            {
                m_Stack.emplace_back();
                m_Active = true;
            }
        }
        ~LoopRemapGuard()
        {
            if (m_Active)
            {
                m_Stack.pop_back();
            }
        }
        void Pop()
        {
            if (m_Active)
            {
                m_Stack.pop_back();
                m_Active = false;
            }
        }
    } loopRemapGuard{m_SymbolRemaps, k_ScopeLoopInit};
    if (s.m_Init)
    {
        c->m_Init = Clone(*s.m_Init);
    }
    c->m_Condition = preclonedCond ? std::move(preclonedCond) : (s.m_Condition ? Clone(*s.m_Condition) : nullptr);
    const bool k_SurroundingUnsafe = m_InUnsafeBlock;
    m_InUnsafeBlock = m_InUnsafeBlock || s.m_UnsafeBlock;
    for (const auto& child : s.m_Statements)
    {
        c->m_Statements.push_back(Clone(*child));
    }
    m_InUnsafeBlock = k_SurroundingUnsafe;
    if (s.m_Body)
    {
        bool boundConstStruct = false;
        std::optional<const Expr*> prevBinding;
        if (s.m_Kind == Stmt::Kind::IfLet && !s.m_MutableBinding && c->m_Condition &&
            c->m_Condition->m_Kind == Expr::Kind::Present && !c->m_Condition->m_Type.Reference() &&
            c->m_Condition->m_Args.size() == 1 && c->m_Condition->m_Args[0] &&
            c->m_Condition->m_Args[0]->m_Kind == Expr::Kind::Initializer && !c->m_Condition->m_Args[0]->m_UpdateBase &&
            IsPureConstantExpr(*c->m_Condition->m_Args[0]))
        {
            if (const auto k_Prev = m_ConstStructBindings.find(c->m_Symbol); k_Prev != m_ConstStructBindings.end())
            {
                prevBinding = k_Prev->second;
            }
            m_ConstStructBindings[c->m_Symbol] = c->m_Condition->m_Args[0].Get();
            boundConstStruct = true;
        }
        c->m_Body = Clone(*s.m_Body);
        if (boundConstStruct)
        {
            if (prevBinding)
            {
                m_ConstStructBindings[c->m_Symbol] = *prevBinding;
            }
            else
            {
                m_ConstStructBindings.erase(c->m_Symbol);
            }
        }
    }
    c->m_Increment = s.m_Increment ? Clone(*s.m_Increment) : nullptr;
    loopRemapGuard.Pop();
    c->m_Otherwise = s.m_Otherwise ? Clone(*s.m_Otherwise) : nullptr;
    return c;
}
} // namespace Agni
