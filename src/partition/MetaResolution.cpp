#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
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

auto Instantiator::StdOpsCall(const Expr& e) const -> bool
{
    // The checker resolves the method call to a Call node.
    return (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) &&
           e.m_LinkName.StartsWith("agni_bound$") && m_Program.OperatorRole(e.m_BoundInterface) != LangItem::Count;
}

auto Instantiator::ScalarReceiver(const Expr& c) -> bool
{
    if (c.m_Args.empty())
    {
        return false;
    }
    Type type = c.m_Args[0]->m_Type;
    while (type.Reference())
    {
        type = *type.m_Element;
    }
    return type.m_Form == Type::Form::Named && (type.Numeric() || type.m_Name == "bool" || type.Character());
}

auto Instantiator::StatementConformance(const Expr& e, const Expr& c) const -> bool
{
    if (!e.m_BoundArguments || c.m_Args.empty() || !c.m_Args[0])
    {
        return false;
    }
    Type self = c.m_Args[0]->m_Type;
    while (self.Reference())
    {
        self = *self.m_Element;
    }
    return std::ranges::any_of(*e.m_BoundArguments,
                               [&](const Type& a)
                               {
                                   return Substitute(a) != self;
                               });
}

auto Instantiator::OperandValue(E e) -> E
{
    if (e->m_Kind == Expr::Kind::Borrow)
    {
        e = std::move(e->m_Args[0]);
        if (e->m_Kind == Expr::Kind::Temporary)
        {
            e = std::move(e->m_Args[0]);
        }
        return e;
    }
    while (e->m_Type.Reference())
    {
        auto deref = MakeExpr();
        deref->m_Kind = Expr::Kind::Dereference;
        deref->m_Span = e->m_Span;
        deref->m_Type = *e->m_Type.m_Element;
        deref->m_IsPlace = true;
        deref->m_Args.push_back(std::move(e));
        e = std::move(deref);
    }
    return e;
}

auto Instantiator::BuiltinOperator(E& call, const std::string& op, bool compare) -> E
{
    auto b = MakeExpr();
    b->m_Span = call->m_Span;
    b->m_Text = op;
    for (auto& a : call->m_Args)
    {
        b->m_Args.push_back(OperandValue(std::move(a)));
    }
    b->m_Kind = b->m_Args.size() == 1 ? Expr::Kind::Unary : Expr::Kind::Binary;
    b->m_Type = compare ? Type{"bool"} : b->m_Args[0]->m_Type;
    return b;
}

auto Instantiator::FindMetaScope(int symbol) const -> const Instantiator::MetaScope*
{
    for (auto it = m_MetaScopes.rbegin(); it != m_MetaScopes.rend(); ++it)
    {
        if (it->m_VarSymbol == symbol)
        {
            return &*it;
        }
    }
    return nullptr;
}

auto Instantiator::RewriteMetaVariantCall(const Expr& e, const std::string& method, const MetaScope& scope) -> E
{
    const Variant& var = scope.m_Enumeration->m_Variants[scope.m_VariantIndex];
    const auto k_MakeBool = [&](bool val)
    {
        auto b = MakeExpr();
        b->m_Kind = Expr::Kind::Boolean;
        b->m_Span = e.m_Span;
        b->m_Text = val ? "true" : "false";
        b->m_Constant = Wide{val ? 1 : 0};
        b->m_Type = Type{"bool"};
        return b;
    };
    if (method == "Variant.name")
    {
        auto s = MakeExpr();
        s->m_Kind = Expr::Kind::Integer;
        s->m_Literal = Expr::Literal::Text;
        s->m_Span = e.m_Span;
        s->m_Text = var.m_Name;
        s->m_Type = Substitute(e.m_Type);
        return s;
    }
    if (method == "Variant.tag")
    {
        auto u = MakeExpr();
        u->m_Kind = Expr::Kind::Integer;
        u->m_Literal = Expr::Literal::Number;
        u->m_Span = e.m_Span;
        u->m_Text = std::to_string(scope.m_VariantIndex);
        u->m_Constant = Wide{scope.m_VariantIndex};
        u->m_Type = Type{"usize"};
        return u;
    }
    if (method == "Variant.has")
    {
        const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[1]);
        const bool k_Found = std::ranges::any_of(var.m_UserAnnotations,
                                                 [&](const UserAnnotation& ua)
                                                 {
                                                     return ua.m_ResolvedStruct == k_Ann.m_Name.Str();
                                                 });
        return k_MakeBool(k_Found);
    }
    if (method == "Variant.annotation")
    {
        const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[1]);
        const Type k_OptType = Substitute(e.m_Type);
        for (const auto& ua : var.m_UserAnnotations)
        {
            if (ua.m_ResolvedStruct == k_Ann.m_Name.Str() && ua.m_Evaluated)
            {
                auto p = MakeExpr();
                p->m_Kind = Expr::Kind::Present;
                p->m_Span = e.m_Span;
                p->m_Type = k_OptType;
                p->m_Args.push_back(CloneConstantExpr(*ua.m_Evaluated, e.m_Span));
                return p;
            }
        }
        auto n = MakeExpr();
        n->m_Kind = Expr::Kind::Null;
        n->m_Span = e.m_Span;
        n->m_Type = k_OptType;
        return n;
    }
    // Variant.is(e: &E): bool
    auto p = MakeExpr();
    p->m_Kind = Expr::Kind::PointerMethod;
    p->m_Span = e.m_Span;
    p->m_Text = "meta_variant_is";
    p->m_Type = Type{"bool"};
    p->m_Symbol = static_cast<int>(scope.m_VariantIndex);
    p->m_CastType = scope.m_TargetType;
    p->m_Args.push_back(Clone(*e.m_Args[1]));
    return p;
}

} // namespace Agni
