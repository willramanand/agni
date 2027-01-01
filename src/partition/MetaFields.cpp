#include <algorithm>
#include <cstdint>
#include <memory>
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
auto IsSideEffectFreeObjectArg(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Integer || e.m_Kind == Expr::Kind::Float ||
        e.m_Kind == Expr::Kind::Boolean || e.m_Kind == Expr::Kind::Null)
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Borrow || e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Dereference)
    {
        return e.m_Args.size() == 1 && e.m_Args[0] && IsSideEffectFreeObjectArg(*e.m_Args[0]);
    }
    return false;
}
} // namespace

auto Instantiator::RewriteMetaFieldCall(const Expr& e, const std::string& method, const MetaScope& scope) -> E
{
    const Field& fld = scope.m_Kind == MetaScope::Kind::VariantField
                           ? scope.m_Enumeration->m_Variants[scope.m_VariantIndex].m_Fields[scope.m_FieldIndex]
                           : scope.m_Structure->m_Fields[scope.m_FieldIndex];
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
    const auto k_MakeUsize = [&](uint64_t val)
    {
        auto u = MakeExpr();
        u->m_Kind = Expr::Kind::Integer;
        u->m_Literal = Expr::Literal::Number;
        u->m_Span = e.m_Span;
        u->m_Text = std::to_string(val);
        u->m_Constant = Wide{val};
        u->m_Type = Type{"usize"};
        return u;
    };
    const auto k_MakeBorrow = [&](bool isMut, const Type& refType)
    {
        auto deref = MakeExpr();
        deref->m_Kind = Expr::Kind::Dereference;
        deref->m_Span = e.m_Span;
        deref->m_Type = scope.m_TargetType;
        deref->m_IsPlace = true;
        deref->m_MutablePlace = isMut;
        deref->m_Args.push_back(Clone(*e.m_Args[1]));
        auto mem = MakeExpr();
        mem->m_Kind = Expr::Kind::Member;
        mem->m_Span = e.m_Span;
        mem->m_Text = fld.m_Name;
        mem->m_Type = scope.m_FieldType;
        mem->m_FieldIndices = {scope.m_FieldIndex};
        mem->m_IsPlace = true;
        mem->m_MutablePlace = isMut;
        mem->m_Args.push_back(std::move(deref));
        auto brw = MakeExpr();
        brw->m_Kind = Expr::Kind::Borrow;
        brw->m_Span = e.m_Span;
        brw->m_Text = isMut ? "&mut" : "&";
        brw->m_Type = refType;
        brw->m_MutablePlace = isMut;
        brw->m_Args.push_back(std::move(mem));
        return brw;
    };
    if (method == "Field.name")
    {
        auto s = MakeExpr();
        s->m_Kind = Expr::Kind::Integer;
        s->m_Literal = Expr::Literal::Text;
        s->m_Span = e.m_Span;
        s->m_Text = fld.m_Name;
        s->m_Type = Substitute(e.m_Type);
        return s;
    }
    if (method == "Field.index")
    {
        return k_MakeUsize(scope.m_FieldIndex);
    }
    if (method == "Field.offset")
    {
        const uint64_t k_Offset =
            scope.m_Kind == MetaScope::Kind::VariantField
                ? MetaVariantFieldOffset(m_Program, scope.m_TargetType, scope.m_VariantIndex, scope.m_FieldIndex)
                : MetaFieldOffset(m_Program, scope.m_TargetType, scope.m_FieldIndex);
        return k_MakeUsize(k_Offset);
    }
    if (method == "Field.has")
    {
        const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[2]);
        const bool k_Found = std::ranges::any_of(fld.m_UserAnnotations,
                                                 [&](const UserAnnotation& ua)
                                                 {
                                                     return ua.m_ResolvedStruct == k_Ann.m_Name.Str();
                                                 });
        return k_MakeBool(k_Found);
    }
    if (method == "Field.annotation")
    {
        const Type k_Ann = Substitute(e.m_InstanceCall->m_Args[2]);
        const Type k_OptType = Substitute(e.m_Type);
        for (const auto& ua : fld.m_UserAnnotations)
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
    if (method == "Field.is")
    {
        const Type k_Want = Substitute(e.m_InstanceCall->m_Args[2]);
        return k_MakeBool(scope.m_FieldType == k_Want);
    }
    if (method == "Field.has_default" || method == "Field.default")
    {
        const Structure* own =
            scope.m_Structure ? (scope.m_Structure->m_InstanceOf ? scope.m_Structure->m_InstanceOf : scope.m_Structure)
                              : nullptr;
        const bool k_HasDef = scope.m_Kind == MetaScope::Kind::StructField && own != nullptr &&
                              scope.m_FieldIndex < own->m_Fields.size() &&
                              own->m_Fields[scope.m_FieldIndex].m_HasDefault;
        if (method == "Field.has_default")
        {
            return k_MakeBool(k_HasDef);
        }
        if (!k_HasDef)
        {
            Fail(m_CurrentUnit, "E0102",
                 "`meta::Field.default` called on field '" + fld.m_Name + "' which has no default value", e.m_Span);
            return MakeExpr();
        }
        const std::string k_Cname = DefaultConstantName(own->m_Name, fld.m_Name);
        for (const auto& u : m_Program.m_Units)
        {
            if (u->m_Module.m_Name != own->m_ModuleName)
            {
                continue;
            }
            for (const auto& c : u->m_Module.m_Constants)
            {
                if (c.m_Name == k_Cname && c.m_Expr)
                {
                    auto out = CloneConstantExpr(*c.m_Expr, e.m_Span);
                    out->m_Type = Substitute(e.m_Type);
                    return out;
                }
            }
        }
        Fail(m_CurrentUnit, "E0102",
             "`meta::Field.default` could not resolve default value for field '" + fld.m_Name + "'", e.m_Span);
        return MakeExpr();
    }
    if (method == "Field.get" || method == "Field.get_mut")
    {
        const bool k_IsMut = method == "Field.get_mut";
        return k_MakeBorrow(k_IsMut, Substitute(e.m_Type));
    }
    if (method == "Field.get_in" || method == "Field.get_mut_in")
    {
        auto pm = MakeExpr();
        pm->m_Kind = Expr::Kind::PointerMethod;
        pm->m_Span = e.m_Span;
        pm->m_Text = method == "Field.get_mut_in" ? "meta_variant_field_mut" : "meta_variant_field";
        pm->m_Type = Substitute(e.m_Type);
        pm->m_Symbol = static_cast<int>(scope.m_VariantIndex);
        pm->m_FieldIndices = {scope.m_FieldIndex};
        pm->m_CastType = scope.m_TargetType;
        pm->m_Args.push_back(Clone(*e.m_Args[1]));
        return pm;
    }
    const auto k_MakeMismatchedNull = [&](const Type& optType) -> E
    {
        const auto k_MakeNull = [&]()
        {
            auto n = MakeExpr();
            n->m_Kind = Expr::Kind::Null;
            n->m_Span = e.m_Span;
            n->m_Type = optType;
            return n;
        };
        if (e.m_Args.size() <= 1 || !e.m_Args[1] || IsSideEffectFreeObjectArg(*e.m_Args[1]))
        {
            return k_MakeNull();
        }
        auto arg = Clone(*e.m_Args[1]);
        auto present = MakeExpr();
        present->m_Kind = Expr::Kind::Present;
        present->m_Span = e.m_Span;
        present->m_Type = Type::Compose(Type::Form::Optional, arg->m_Type);
        present->m_Args.push_back(std::move(arg));
        auto thenArm = MakeMatchArm();
        thenArm->m_Span = e.m_Span;
        thenArm->m_Symbols = {-1};
        thenArm->m_Types = {*present->m_Type.m_Element};
        thenArm->m_Expr = k_MakeNull();
        auto elseArm = MakeMatchArm();
        elseArm->m_Span = e.m_Span;
        elseArm->m_Wildcard = true;
        elseArm->m_Expr = k_MakeNull();
        auto m = MakeExpr();
        m->m_Kind = Expr::Kind::Match;
        m->m_Span = e.m_Span;
        m->m_Type = optType;
        m->m_Args.push_back(std::move(present));
        m->m_Arms.push_back(std::move(thenArm));
        m->m_Arms.push_back(std::move(elseArm));
        return m;
    };
    if (method == "Field.get_if_in" || method == "Field.get_mut_if_in")
    {
        const Type k_Want = Substitute(e.m_InstanceCall->m_Args[2]);
        const Type k_OptType = Substitute(e.m_Type);
        if (scope.m_FieldType == k_Want)
        {
            auto pm = MakeExpr();
            pm->m_Kind = Expr::Kind::PointerMethod;
            pm->m_Span = e.m_Span;
            pm->m_Text = method == "Field.get_mut_if_in" ? "meta_variant_field_mut" : "meta_variant_field";
            pm->m_Type = k_OptType;
            pm->m_Symbol = static_cast<int>(scope.m_VariantIndex);
            pm->m_FieldIndices = {scope.m_FieldIndex};
            pm->m_CastType = scope.m_TargetType;
            pm->m_Args.push_back(Clone(*e.m_Args[1]));
            return pm;
        }
        return k_MakeMismatchedNull(k_OptType);
    }
    const bool k_IsMut = method == "Field.get_mut_if";
    const Type k_Want = Substitute(e.m_InstanceCall->m_Args[2]);
    const Type k_OptType = Substitute(e.m_Type);
    if (scope.m_FieldType == k_Want)
    {
        auto p = MakeExpr();
        p->m_Kind = Expr::Kind::Present;
        p->m_Span = e.m_Span;
        p->m_Type = k_OptType;
        p->m_Args.push_back(k_MakeBorrow(k_IsMut, *k_OptType.m_Element));
        return p;
    }
    return k_MakeMismatchedNull(k_OptType);
}

} // namespace Agni
