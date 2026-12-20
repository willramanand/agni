#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "ir/Reflection.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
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

auto Instantiator::Clone(const Expr& e) -> E
{
    if (Bailed())
    {
        return MakeExpr();
    }
    const bool k_KeepPlace = m_PreservePlace;
    m_PreservePlace = false;
    if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "meta_has_hidden")
    {
        const Type k_SubT = Substitute(e.m_CastType);
        const bool k_Hidden = MetaHasHidden(m_Program, k_SubT, m_Program.m_Units[m_CurrentUnit]->m_Module.m_Name);
        auto b = MakeExpr();
        b->m_Kind = Expr::Kind::Boolean;
        b->m_Span = e.m_Span;
        b->m_Text = k_Hidden ? "true" : "false";
        b->m_Constant = Wide{k_Hidden ? 1 : 0};
        b->m_Type = Type{"bool"};
        return b;
    }
    if (e.m_Kind == Expr::Kind::Boolean && e.m_LinkName == k_DeferredStaticAssertMark && e.m_Args.size() == 2 &&
        e.m_Args[0])
    {
        CheckDeferredAssert(e);
        auto b = MakeExpr();
        b->m_Kind = Expr::Kind::Boolean;
        b->m_Span = e.m_Span;
        b->m_Text = "true";
        b->m_Constant = Wide{1};
        b->m_Type = Type{"bool"};
        return b;
    }
    if (e.m_Kind == Expr::Kind::PointerMethod &&
        (e.m_Text == "meta_fn_annotation" || e.m_Text == "meta_fn_has_annotation"))
    {
        const Type k_Ann = Substitute(e.m_CastType);
        const Structure* foundSt = k_Ann.m_Form == Type::Form::Named ? FindStructure(k_Ann.m_Name) : nullptr;
        if (!foundSt || foundSt->m_MetaAnnotationTargets == 0)
        {
            Fail(m_CurrentUnit, "E0801",
                 "type " + DisplayDiagnosticType(m_Program, k_Ann) + " is not a `@meta::annotation` struct", e.m_Span);
            return MakeExpr();
        }
        const UserAnnotation* hit = nullptr;
        for (const auto& u : m_Program.m_Units)
        {
            for (const auto& fnItem : u->m_Module.m_Functions)
            {
                if (fnItem.m_LinkName == e.m_LinkName)
                {
                    for (const auto& ua : fnItem.m_UserAnnotations)
                    {
                        if (ua.m_ResolvedStruct == k_Ann.m_Name.Str())
                        {
                            hit = &ua;
                            break;
                        }
                    }
                    break;
                }
            }
            if (hit)
            {
                break;
            }
        }
        if (e.m_Text == "meta_fn_has_annotation")
        {
            const bool k_FoundAnn = hit != nullptr;
            auto b = MakeExpr();
            b->m_Kind = Expr::Kind::Boolean;
            b->m_Span = e.m_Span;
            b->m_Text = k_FoundAnn ? "true" : "false";
            b->m_Constant = Wide{k_FoundAnn ? 1 : 0};
            b->m_Type = Type{"bool"};
            return b;
        }
        const Type k_OptType = Type::Compose(Type::Form::Optional, k_Ann);
        if (hit && hit->m_Evaluated)
        {
            auto p = MakeExpr();
            p->m_Kind = Expr::Kind::Present;
            p->m_Span = e.m_Span;
            p->m_Type = k_OptType;
            p->m_Args.push_back(CloneConstantExpr(*hit->m_Evaluated, e.m_Span));
            return p;
        }
        auto n = MakeExpr();
        n->m_Kind = Expr::Kind::Null;
        n->m_Span = e.m_Span;
        n->m_Type = k_OptType;
        return n;
    }
    if (e.m_Kind == Expr::Kind::PointerMethod &&
        (e.m_Text == "reflect_type_annotation" || e.m_Text == "reflect_field_annotation" ||
         e.m_Text == "reflect_variant_annotation"))
    {
        const Type k_Target = Substitute(e.m_CastType);
        const Type k_OptType = Substitute(e.m_Type);
        const Type& ann = *k_OptType.m_Element;
        const Structure* foundSt = ann.m_Form == Type::Form::Named ? FindStructure(ann.m_Name) : nullptr;
        if (!foundSt || foundSt->m_MetaAnnotationTargets == 0)
        {
            Fail(m_CurrentUnit, "E0801",
                 "type " + DisplayDiagnosticType(m_Program, ann) + " is not a `@meta::annotation` struct", e.m_Span);
            return MakeExpr();
        }
        if (e.m_Text == "reflect_field_annotation")
        {
            std::string why;
            if (!ReflectDescriptor(m_Program, k_Target, why))
            {
                Fail(m_CurrentUnit, "E0102", why, e.m_Span);
                return MakeExpr();
            }
        }
        else if (e.m_Text == "reflect_variant_annotation" && !IsMetaEnum(m_Program, k_Target))
        {
            Fail(m_CurrentUnit, "E0102",
                 "type " + DisplayDiagnosticType(m_Program, k_Target) + " is not an enum (expected an `enum`)",
                 e.m_Span);
            return MakeExpr();
        }
    }
    if (e.m_Kind == Expr::Kind::Call && e.m_InstanceCall && e.m_InstanceCall->m_Generic &&
        e.m_InstanceCall->m_Generic->m_Builtin)
    {
        if (m_Program.BuiltinFamily(*e.m_InstanceCall->m_Generic) == BuiltinFamily::Meta)
        {
            if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Field."))
            {
                const MetaScope* scope = e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
                if (!scope || scope->m_Kind == MetaScope::Kind::Variant)
                {
                    Fail(m_CurrentUnit, "E0805", "`meta::Field` method has no enclosing `const for` iteration",
                         e.m_Span);
                    return MakeExpr();
                }
                const MetaScope k_ScopeCopy = *scope;
                return RewriteMetaFieldCall(e, e.m_InstanceCall->m_Generic->m_Name, k_ScopeCopy);
            }
            if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Variant."))
            {
                const MetaScope* scope = e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
                if (!scope || scope->m_Kind != MetaScope::Kind::Variant)
                {
                    Fail(m_CurrentUnit, "E0805", "`meta::Variant` method has no enclosing `const for` iteration",
                         e.m_Span);
                    return MakeExpr();
                }
                const MetaScope k_ScopeCopy = *scope;
                return RewriteMetaVariantCall(e, e.m_InstanceCall->m_Generic->m_Name, k_ScopeCopy);
            }
            if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Method."))
            {
                const MetaScope* scope = e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
                if (!scope || scope->m_Kind != MetaScope::Kind::Method || !scope->m_Method)
                {
                    Fail(m_CurrentUnit, "E0805", "`meta::Method` method has no enclosing `const for` iteration",
                         e.m_Span);
                    return MakeExpr();
                }
                const MetaScope k_ScopeCopy = *scope;
                return RewriteMetaMethodCall(e, e.m_InstanceCall->m_Generic->m_Name, k_ScopeCopy);
            }
            if (e.m_InstanceCall->m_Generic->m_Name.starts_with("Type.") && !e.m_Args.empty())
            {
                const std::string& method = e.m_InstanceCall->m_Generic->m_Name;
                const Type k_RecvType = Substitute(e.m_Args[0]->m_Type);
                Type target = k_RecvType;
                if (k_RecvType.m_Form == Type::Form::Named)
                {
                    if (const Structure* st = FindStructure(k_RecvType.m_Name); st && !st->m_InstanceArgs.empty())
                    {
                        target = st->m_InstanceArgs[0];
                    }
                }
                if (method == "Type.name")
                {
                    auto s = MakeExpr();
                    s->m_Kind = Expr::Kind::Integer;
                    s->m_Literal = Expr::Literal::Text;
                    s->m_Span = e.m_Span;
                    if (target.m_Form == Type::Form::Named)
                    {
                        if (const Structure* st = FindStructure(target.m_Name))
                        {
                            s->m_Text = st->m_Name;
                        }
                        else if (const Enumeration* en = FindEnumeration(target.m_Name))
                        {
                            s->m_Text = en->m_Name;
                        }
                    }
                    if (s->m_Text.empty())
                    {
                        s->m_Text = DisplayType(target);
                    }
                    s->m_Type = Substitute(e.m_Type);
                    return s;
                }
                const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[1]);
                const Structure* foundSt = k_Ann.m_Form == Type::Form::Named ? FindStructure(k_Ann.m_Name) : nullptr;
                if (!foundSt || foundSt->m_MetaAnnotationTargets == 0)
                {
                    Fail(m_CurrentUnit, "E0801",
                         "type " + DisplayDiagnosticType(m_Program, k_Ann) + " is not a `@meta::annotation` struct",
                         e.m_Span);
                    return MakeExpr();
                }
                const std::vector<UserAnnotation>* list = nullptr;
                if (target.m_Form == Type::Form::Named)
                {
                    if (const Structure* st = FindStructure(target.m_Name))
                    {
                        list = &st->m_UserAnnotations;
                    }
                    else if (const Enumeration* en = FindEnumeration(target.m_Name))
                    {
                        list = &en->m_UserAnnotations;
                    }
                }
                const UserAnnotation* hit = nullptr;
                if (list)
                {
                    for (const auto& ua : *list)
                    {
                        if (ua.m_ResolvedStruct == k_Ann.m_Name.Str())
                        {
                            hit = &ua;
                            break;
                        }
                    }
                }
                if (method == "Type.has")
                {
                    const bool k_FoundAnn = hit != nullptr;
                    auto b = MakeExpr();
                    b->m_Kind = Expr::Kind::Boolean;
                    b->m_Span = e.m_Span;
                    b->m_Text = k_FoundAnn ? "true" : "false";
                    b->m_Constant = Wide{k_FoundAnn ? 1 : 0};
                    b->m_Type = Type{"bool"};
                    return b;
                }
                const Type k_OptType = Substitute(e.m_Type);
                if (hit && hit->m_Evaluated)
                {
                    auto p = MakeExpr();
                    p->m_Kind = Expr::Kind::Present;
                    p->m_Span = e.m_Span;
                    p->m_Type = k_OptType;
                    p->m_Args.push_back(CloneConstantExpr(*hit->m_Evaluated, e.m_Span));
                    return p;
                }
                auto n = MakeExpr();
                n->m_Kind = Expr::Kind::Null;
                n->m_Span = e.m_Span;
                n->m_Type = k_OptType;
                return n;
            }
        }
    }
    if (e.m_Kind == Expr::Kind::Member && !k_KeepPlace && e.m_Args.size() == 1 &&
        e.m_Args[0]->m_Kind == Expr::Kind::Name)
    {
        const int k_BoundSym = RemapSymbol(e.m_Args[0]->m_Symbol);
        if (const auto k_Found = m_ConstStructBindings.find(k_BoundSym); k_Found != m_ConstStructBindings.end())
        {
            const Expr* init = k_Found->second;
            std::optional<size_t> idx;
            if (!e.m_FieldIndices.empty() && e.m_FieldIndices[0] < init->m_Args.size())
            {
                idx = e.m_FieldIndices[0];
            }
            else
            {
                for (size_t i = 0; i < init->m_FieldNames.size() && i < init->m_Args.size(); ++i)
                {
                    if (init->m_FieldNames[i] == e.m_Text)
                    {
                        idx = i;
                        break;
                    }
                }
            }
            if (idx)
            {
                return CloneConstantExpr(*init->m_Args[*idx], e.m_Span);
            }
        }
    }
    static const std::map<std::string, std::string, std::less<>> k_OrderingTests = {
        {"is_lt", "<"}, {"is_le", "<="}, {"is_gt", ">"}, {"is_ge", ">="}};
    const auto k_Test = (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) && e.m_Args.size() == 1 &&
                                StdOpsCall(*e.m_Args[0]) && e.m_Args[0]->m_Text == "compare"
                            ? k_OrderingTests.find(e.m_Text)
                            : k_OrderingTests.end();
    if (k_Test != k_OrderingTests.end())
    {
        m_OrderingCompare = e.m_Args[0].Get();
        auto inner = Clone(*e.m_Args[0]);
        m_OrderingCompare = nullptr;
        if (inner->m_LinkName.StartsWith("crux_bound$"))
        { // a scalar T: kept for here
            return BuiltinOperator(inner, k_Test->second, true);
        }
        // A user type: the ordering test call on its compare result, as written.
        auto c = CloneNode(e);
        c->m_Args.push_back(std::move(inner));
        return FinishClone(e, std::move(c));
    }
    const bool k_WrappedCompare = &e == m_OrderingCompare;
    auto c = CloneNode(e);
    for (size_t i = 0; i < e.m_Args.size(); ++i)
    {
        if (i == 0 && (e.m_Kind == Expr::Kind::Borrow ||
                       (k_KeepPlace && (e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index))))
        {
            m_PreservePlace = true;
        }
        c->m_Args.push_back(Clone(*e.m_Args[i]));
        m_PreservePlace = false;
        if (Bailed())
        {
            return MakeExpr();
        }
    }
    if (StdOpsCall(e) && !StatementConformance(e, *c))
    {
        const bool k_IsEq = m_Program.IsLangItem(LangItem::Eq, e.m_BoundInterface) && e.m_Text == "eq";
        const bool k_BackedEq = [&]
        {
            if (!k_IsEq || c->m_Args.empty() || !m_Program.m_Enumerations)
            {
                return false;
            }
            Type t = c->m_Args[0]->m_Type;
            while (t.Reference())
            {
                t = *t.m_Element;
            }
            if (t.m_Form != Type::Form::Named)
            {
                return false;
            }
            const Enumeration* en = FindEnumeration(t.m_Name);
            return en != nullptr && en->HasBackingInt();
        }();
        if (ScalarReceiver(*c) || k_BackedEq)
        {
            static const std::map<std::string, std::string, std::less<>> k_Operators = {
                {"add", "+"},    {"sub", "-"},   {"mul", "*"},    {"div", "/"},  {"rem", "%"},
                {"bitand", "&"}, {"bitor", "|"}, {"bitxor", "^"}, {"shl", "<<"}, {"shr", ">>"},
                {"eq", "=="},    {"neg", "-"},   {"bitnot", "~"}};
            if (const auto k_Op = k_Operators.find(e.m_Text); k_Op != k_Operators.end())
            {
                return BuiltinOperator(c, k_Op->second, e.m_Text == "eq");
            }
            if (ScalarReceiver(*c))
            {
                if (e.m_Text == "compare" && k_WrappedCompare)
                {
                    c->m_LinkName = e.m_LinkName; // the enclosing ordering test lowers it
                    return c;
                }
                if (e.m_Text == "compare")
                {
                    Type self = c->m_Args[0]->m_Type;
                    while (self.Reference())
                    {
                        self = *self.m_Element;
                    }
                    const std::string k_TargetName = self.m_Name.Str() + ".compare";
                    for (const auto& u : m_Program.m_Units)
                    {
                        if (std::ranges::none_of(u->m_Module.m_Interfaces,
                                                 [&](const Interface& i)
                                                 {
                                                     return &i == e.m_BoundInterface;
                                                 }))
                        {
                            continue;
                        }
                        for (const auto& fn : u->m_Module.m_Functions)
                        {
                            if (fn.m_Name == k_TargetName)
                            {
                                c->m_Kind = Expr::Kind::Call;
                                c->m_LinkName = fn.m_LinkName;
                                c->m_BoundInterface = nullptr;
                                c->m_BoundArguments.reset();
                                return FinishClone(e, std::move(c));
                            }
                        }
                    }
                }
                Fail(m_CurrentUnit, "E0901",
                     "'" + e.m_Text + "' on builtin " + DisplayDiagnosticType(m_Program, c->m_Args[0]->m_Type) +
                         " in a generic instance is not implemented; use the operator",
                     e.m_Span);
                return MakeExpr();
            }
        }
    }
    return FinishClone(e, std::move(c));
}

} // namespace Agni
