#include "sema/const_eval/Internal.hpp"

#include "sema/Reflection.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Agni::ConstEval::Internal
{

auto Machine::AnnotationLookup(const std::vector<UserAnnotation>* list, const Type& ann, bool hasOnly) -> Value
{
    const UserAnnotation* hit = nullptr;
    if (list)
    {
        for (const auto& ua : *list)
        {
            if (ua.m_ResolvedStruct == ann.m_Name.Str())
            {
                hit = &ua;
                break;
            }
        }
    }
    if (hasOnly)
    {
        return Value{Wide{hit ? 1 : 0}};
    }
    if (hit && hit->m_Evaluated)
    {
        Value out(1);
        out.m_Parts.push_back(Eval(*hit->m_Evaluated));
        return out;
    }
    return Value{0};
}

auto Machine::MetaCall(const Expr& e) -> Value
{
    if (!m_Generics || !m_Generics->m_Program)
    {
        Fail("std::meta queries cannot run here at compile time", e.m_Span);
        return {};
    }
    const Program& prog = *m_Generics->m_Program;
    const std::string& method = e.m_InstanceCall->m_Generic->m_Name;
    if (method.starts_with("Field."))
    {
        const MetaScope* scope = e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
        if (!scope || (scope->m_Kind != MetaScope::Kind::StructField && scope->m_Kind != MetaScope::Kind::VariantField))
        {
            Fail("`meta::Field` method has no enclosing `const for` iteration", e.m_Span);
            return {};
        }
        const Field& fld = scope->m_Kind == MetaScope::Kind::VariantField
                               ? scope->m_Enumeration->m_Variants[scope->m_VariantIndex].m_Fields[scope->m_Index]
                               : scope->m_Structure->m_Fields[scope->m_Index];
        if (method == "Field.name")
        {
            if (!Charge(std::max<uint64_t>(1, fld.m_Name.size()), e.m_Span))
            {
                return {};
            }
            Value v;
            v.m_Text = fld.m_Name;
            return v;
        }
        if (method == "Field.index")
        {
            return Value{Wide(scope->m_Index)};
        }
        if (method == "Field.offset")
        {
            const uint64_t k_Offset =
                scope->m_Kind == MetaScope::Kind::VariantField
                    ? MetaVariantFieldOffset(prog, scope->m_TargetType, scope->m_VariantIndex, scope->m_Index)
                    : MetaFieldOffset(prog, scope->m_TargetType, scope->m_Index);
            return Value{Wide(k_Offset)};
        }
        if (method == "Field.is")
        {
            const Type k_Want = Concrete(e.m_InstanceCall->m_Args[2]);
            return Value{Wide{scope->m_FieldType == k_Want ? 1 : 0}};
        }
        if (method == "Field.has" || method == "Field.annotation")
        {
            const Type k_Ann = Concrete(e.m_InstanceCall->m_Args[2]);
            return AnnotationLookup(&fld.m_UserAnnotations, k_Ann, method == "Field.has");
        }
        if (method == "Field.has_default" || method == "Field.default")
        {
            const Structure* own =
                scope->m_Structure
                    ? (scope->m_Structure->m_InstanceOf ? scope->m_Structure->m_InstanceOf : scope->m_Structure)
                    : nullptr;
            const bool k_HasDef = scope->m_Kind == MetaScope::Kind::StructField && own != nullptr &&
                                  scope->m_Index < own->m_Fields.size() && own->m_Fields[scope->m_Index].m_HasDefault;
            if (method == "Field.has_default")
            {
                return Value{Wide{k_HasDef ? 1 : 0}};
            }
            if (!k_HasDef)
            {
                Fail("`meta::Field.default` called on field '" + fld.m_Name + "' which has no default value", e.m_Span);
                return {};
            }
            const std::string k_Cname = DefaultConstantName(own->m_Name, fld.m_Name);
            for (const auto& u : prog.m_Units)
            {
                if (u->m_Module.m_Name != own->m_ModuleName)
                {
                    continue;
                }
                for (const auto& c : u->m_Module.m_Constants)
                {
                    if (c.m_Name == k_Cname && c.m_Expr)
                    {
                        return Eval(*c.m_Expr);
                    }
                }
            }
            Fail("`meta::Field.default` could not resolve default value for field '" + fld.m_Name + "'", e.m_Span);
            return {};
        }
        Fail("borrow method `" + method + "` cannot run inside a `const fn`", e.m_Span);
        return {};
    }
    if (method.starts_with("Variant."))
    {
        const MetaScope* scope = e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->m_Kind != MetaScope::Kind::Variant)
        {
            Fail("`meta::Variant` method has no enclosing `const for` iteration", e.m_Span);
            return {};
        }
        const Variant& var = scope->m_Enumeration->m_Variants[scope->m_VariantIndex];
        if (method == "Variant.name")
        {
            if (!Charge(std::max<uint64_t>(1, var.m_Name.size()), e.m_Span))
            {
                return {};
            }
            Value v;
            v.m_Text = var.m_Name;
            return v;
        }
        if (method == "Variant.tag")
        {
            return Value{Wide(scope->m_VariantIndex)};
        }
        if (method == "Variant.has" || method == "Variant.annotation")
        {
            const Type k_Ann = Concrete(e.m_InstanceCall->m_Args[1]);
            return AnnotationLookup(&var.m_UserAnnotations, k_Ann, method == "Variant.has");
        }
        Fail("borrow method `" + method + "` cannot run inside a `const fn`", e.m_Span);
        return {};
    }
    if (method.starts_with("Method."))
    {
        const MetaScope* scope = e.m_Args.empty() ? nullptr : FindMetaScope(e.m_Args[0]->m_Symbol);
        if (!scope || scope->m_Kind != MetaScope::Kind::Method || !scope->m_Method)
        {
            Fail("`meta::Method` method has no enclosing `const for` iteration", e.m_Span);
            return {};
        }
        if (method == "Method.name")
        {
            if (!Charge(std::max<uint64_t>(1, scope->m_MethodShortName.size()), e.m_Span))
            {
                return {};
            }
            Value v;
            v.m_Text = scope->m_MethodShortName;
            return v;
        }
        if (method == "Method.index")
        {
            return Value{Wide(scope->m_Index)};
        }
        if (method == "Method.arity")
        {
            return Value{Wide(scope->m_Method->m_Parameters.size())};
        }
        if (method == "Method.has_receiver")
        {
            return Value{Wide{scope->m_Method->m_Receiver ? 1 : 0}};
        }
        if (method == "Method.has" || method == "Method.annotation")
        {
            const Type k_Ann = Concrete(e.m_InstanceCall->m_Args[1]);
            return AnnotationLookup(&scope->m_Method->m_UserAnnotations, k_Ann, method == "Method.has");
        }
        Fail("method `" + method + "` cannot run inside a `const fn`", e.m_Span);
        return {};
    }
    if (method.starts_with("Type."))
    {
        Type target = Concrete(e.m_Args[0]->m_Type);
        if (target.m_Form == Type::Form::Named && prog.m_Structures)
        {
            if (const auto k_St = prog.m_Structures->find(target.m_Name);
                k_St != prog.m_Structures->end() && !k_St->second->m_InstanceArgs.empty())
            {
                target = Concrete(k_St->second->m_InstanceArgs[0]);
            }
        }
        if (method == "Type.name")
        {
            const std::string k_S = ShortTypeName(prog, target);
            if (!Charge(std::max<uint64_t>(1, k_S.size()), e.m_Span))
            {
                return {};
            }
            Value v;
            v.m_Text = k_S;
            return v;
        }
        const Type k_Ann = Concrete(e.m_InstanceCall->m_Args[1]);
        const std::vector<UserAnnotation>* list = nullptr;
        if (target.m_Form == Type::Form::Named)
        {
            if (const auto k_St = prog.m_Structures->find(target.m_Name); k_St != prog.m_Structures->end())
            {
                list = &k_St->second->m_UserAnnotations;
            }
            else if (const auto k_En = prog.m_Enumerations->find(target.m_Name); k_En != prog.m_Enumerations->end())
            {
                list = &k_En->second->m_UserAnnotations;
            }
        }
        return AnnotationLookup(list, k_Ann, method == "Type.has");
    }
    Fail("unsupported std::meta call '" + method + "' in const fn", e.m_Span);
    return {};
}

auto Machine::ConstForStatement(const Stmt& st) -> Flow
{
    if (!st.m_ConstFor || !m_Generics || !m_Generics->m_Program)
    {
        Fail("`const for` requires a resolved compile-time program context", st.m_Span);
        return Flow::Normal;
    }
    const Program& prog = *m_Generics->m_Program;
    const auto k_RunBody = [&](Flow& outFlow) -> bool
    {
        const Flow k_F = st.m_Body ? Statement(*st.m_Body) : Flow::Normal;
        if (Failed())
        {
            return false;
        }
        if (k_F == Flow::Return)
        {
            outFlow = Flow::Return;
            return false;
        }
        if (k_F == Flow::Break)
        {
            return false;
        }
        return true;
    };
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Variants)
    {
        const Type k_Target = Concrete(st.m_ConstFor->m_TargetType);
        if (!prog.m_Enumerations)
        {
            Fail("`const for` enum target was not resolved", st.m_Span);
            return Flow::Normal;
        }
        const auto k_En = prog.m_Enumerations->find(k_Target.m_Name);
        if (k_En == prog.m_Enumerations->end())
        {
            Fail("`const for` enum target was not resolved", st.m_Span);
            return Flow::Normal;
        }
        const Enumeration* enPtr = k_En->second;
        Flow exitFlow = Flow::Normal;
        for (size_t vi = 0; vi < enPtr->m_Variants.size(); ++vi)
        {
            if (enPtr->m_Variants[vi].m_Inactive)
            {
                continue;
            }
            MetaScope scope;
            scope.m_Kind = MetaScope::Kind::Variant;
            scope.m_Symbol = st.m_Symbol;
            scope.m_TargetType = k_Target;
            scope.m_Index = vi;
            scope.m_Enumeration = enPtr;
            scope.m_VariantIndex = vi;
            m_MetaScopes.push_back(std::move(scope));
            const bool k_KeepGoing = k_RunBody(exitFlow);
            m_MetaScopes.pop_back();
            if (Failed())
            {
                return Flow::Normal;
            }
            if (exitFlow == Flow::Return)
            {
                return Flow::Return;
            }
            if (!k_KeepGoing)
            {
                break;
            }
        }
        return Flow::Normal;
    }
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::VariantFields)
    {
        const MetaScope* parent = FindMetaScope(st.m_ConstFor->m_ParentVariantSymbol);
        if (!parent || parent->m_Kind != MetaScope::Kind::Variant || !parent->m_Enumeration)
        {
            Fail("`v.fields()` requires an enclosing `meta::variants` `const for` loop", st.m_Span);
            return Flow::Normal;
        }
        // Copy parent values before pushing onto `meta_scopes` (push_back may reallocate).
        const Enumeration* parentEnum = parent->m_Enumeration;
        const size_t k_ParentVi = parent->m_VariantIndex;
        const Type k_ParentTarget = parent->m_TargetType;
        const auto& fields = parentEnum->m_Variants[k_ParentVi].m_Fields;
        Flow exitFlow = Flow::Normal;
        for (size_t fi = 0; fi < fields.size(); ++fi)
        {
            MetaScope scope;
            scope.m_Kind = MetaScope::Kind::VariantField;
            scope.m_Symbol = st.m_Symbol;
            scope.m_ParamName = st.m_ConstFor->m_ParamName;
            scope.m_TargetType = k_ParentTarget;
            scope.m_FieldType = fields[fi].m_Type;
            scope.m_Index = fi;
            scope.m_Enumeration = parentEnum;
            scope.m_VariantIndex = k_ParentVi;
            if (!st.m_ConstFor->m_Bounds.empty())
            {
                scope.m_BoundParam = st.m_ConstFor->m_Bounds[0];
            }
            m_MetaScopes.push_back(std::move(scope));
            const bool k_KeepGoing = k_RunBody(exitFlow);
            m_MetaScopes.pop_back();
            if (Failed())
            {
                return Flow::Normal;
            }
            if (exitFlow == Flow::Return)
            {
                return Flow::Return;
            }
            if (!k_KeepGoing)
            {
                break;
            }
        }
        return Flow::Normal;
    }
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::MethodSig)
    {
        Fail("`m.match_fn*()` cannot run inside a `const fn`", st.m_Span);
        return Flow::Normal;
    }
    const Type k_Target = Concrete(st.m_ConstFor->m_TargetType);
    if (!prog.m_Structures)
    {
        Fail("`const for` record target was not resolved", st.m_Span);
        return Flow::Normal;
    }
    const auto k_FoundSt = prog.m_Structures->find(k_Target.m_Name);
    if (k_FoundSt == prog.m_Structures->end())
    {
        Fail("`const for` record target was not resolved", st.m_Span);
        return Flow::Normal;
    }
    const Structure* stPtr = k_FoundSt->second;
    if (st.m_ConstFor->m_Kind == Stmt::ConstForInfo::Kind::Methods)
    {
        const auto k_Methods = MetaCollectMethods(prog, *stPtr, SiteModule());
        Flow exitFlow = Flow::Normal;
        for (size_t i = 0; i < k_Methods.size(); ++i)
        {
            MetaScope scope;
            scope.m_Kind = MetaScope::Kind::Method;
            scope.m_Symbol = st.m_Symbol;
            scope.m_TargetType = k_Target;
            scope.m_Index = i;
            scope.m_Structure = stPtr;
            scope.m_Method = k_Methods[i].m_Fn;
            scope.m_MethodShortName = k_Methods[i].m_ShortName;
            m_MetaScopes.push_back(std::move(scope));
            const bool k_KeepGoing = k_RunBody(exitFlow);
            m_MetaScopes.pop_back();
            if (Failed())
            {
                return Flow::Normal;
            }
            if (exitFlow == Flow::Return)
            {
                return Flow::Return;
            }
            if (!k_KeepGoing)
            {
                break;
            }
        }
        return Flow::Normal;
    }
    Flow exitFlow = Flow::Normal;
    for (size_t i = 0; i < stPtr->m_Fields.size(); ++i)
    {
        if (!MetaFieldVisible(*stPtr, stPtr->m_Fields[i], SiteModule()))
        {
            continue;
        }
        MetaScope scope;
        scope.m_Kind = MetaScope::Kind::StructField;
        scope.m_Symbol = st.m_Symbol;
        scope.m_ParamName = st.m_ConstFor->m_ParamName;
        scope.m_TargetType = k_Target;
        scope.m_FieldType = stPtr->m_Fields[i].m_Type;
        scope.m_Index = i;
        scope.m_Structure = stPtr;
        if (!st.m_ConstFor->m_Bounds.empty())
        {
            scope.m_BoundParam = st.m_ConstFor->m_Bounds[0];
        }
        m_MetaScopes.push_back(std::move(scope));
        const bool k_KeepGoing = k_RunBody(exitFlow);
        m_MetaScopes.pop_back();
        if (Failed())
        {
            return Flow::Normal;
        }
        if (exitFlow == Flow::Return)
        {
            return Flow::Return;
        }
        if (!k_KeepGoing)
        {
            break;
        }
    }
    return Flow::Normal;
}

} // namespace Agni::ConstEval::Internal
