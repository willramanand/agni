#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{

// D584 / D659: whether a value of `t` owns a Linear value: a `<linear T>` parameter, or an
// aggregate (array, optional, result, `own`, struct field, enum payload) holding one, or
// an instance whose `<linear T>` argument holds one (D869). Pointers and references never
// own their referent. `seen` stops recursive instances.
auto Checker::HoldsLinear(const Type& t, std::optional<std::unordered_set<std::string_view>>& seen) const -> bool
{
    if (t.Pointer() || t.Reference() || t.SignatureLeaf())
    {
        return false;
    }
    if (t.ContainsLinear())
    {
        return true; // DF.4a: a `linear struct` value (or one holding it)
    }
    if (t.m_Form == Type::Form::Parameter)
    {
        if (const auto* activeParams = ActiveTypeParameters(m_Program))
        {
            for (const auto& parameter : *activeParams)
            {
                if (parameter.m_LinearBound && parameter.m_Type == t)
                {
                    return true;
                }
            }
        }
        return false;
    }
    if ((t.m_Element && HoldsLinear(*t.m_Element, seen)) || (t.m_Error && HoldsLinear(*t.m_Error, seen)))
    {
        return true;
    }
    // D589: Uninit<Linear> is not Linear (the obligation returns at assume_init).
    if (t.m_Form != Type::Form::Named || !t.m_Traits || !t.m_Traits->m_Parametric || t.m_Traits->m_NeverDrops)
    {
        return false;
    }
    if (!seen)
    {
        seen.emplace();
    }
    if (!seen->insert(t.m_Name.Str()).second)
    {
        return false;
    }
    if (const auto k_Structure = m_Program.m_Structures->find(t.m_Name); k_Structure != m_Program.m_Structures->end())
    {
        if (!k_Structure->second->m_Closure && LinearArgument(*k_Structure->second, seen))
        {
            return true;
        }
        for (const auto& field : k_Structure->second->m_Fields)
        {
            if (HoldsLinear(field.m_Type, seen))
            {
                return true;
            }
        }
    }
    if (const auto k_Enumeration = m_Program.m_Enumerations->find(t.m_Name);
        k_Enumeration != m_Program.m_Enumerations->end())
    {
        if (LinearArgument(*k_Enumeration->second, seen))
        {
            return true;
        }
        for (const auto& variant : k_Enumeration->second->m_Variants)
        {
            for (const auto& field : variant.m_Fields)
            {
                if (HoldsLinear(field.m_Type, seen))
                {
                    return true;
                }
            }
        }
    }
    return false;
}
auto Checker::LayoutType(const Type& t, std::set<std::string>& open) -> std::optional<Lowering::IrType>
{
    return CheckedIrShape(m_LayoutTypes, m_Program, t, open);
}
// H9.2b (D-C69): E0872 unless `t` is a table type (symbol_table_shape); `call` names
// the call in the message.
void Checker::LinkTableCheck(const Type& t, Span span, const std::string& call)
{
    std::string why;
    if (!SymbolTableShape(m_Program, t, why))
    {
        FailNonthrowing(m_S, "E0872", why + " ('" + call + "')", span);
        return;
    }
}
// L-7 slice 1: E0102 unless `t` is a reflect struct (reflect_descriptor).
void Checker::ReflectCheck(const Type& t, Span span)
{
    std::string why;
    if (!ReflectDescriptor(m_Program, t, why))
    {
        FailNonthrowing(m_S, "E0102", why, span);
        return;
    }
}
void Checker::ValidateMetaAnnotationType(const Type& ann, Span span)
{
    if (TypeMentionsParameter(ann))
    {
        return;
    }
    const auto k_Found =
        ann.m_Form == Type::Form::Named ? m_Program.m_Structures->find(ann.m_Name) : m_Program.m_Structures->end();
    if (k_Found == m_Program.m_Structures->end() || k_Found->second->m_MetaAnnotationTargets == 0)
    {
        FailNonthrowing(m_S, "E0801", "type " + DisplayType(ann) + " is not a `@meta::annotation` struct", span);
        return;
    }
}
auto Checker::MetaShortTypeName(const Program& program, const Type& t) -> std::string
{
    if (t.m_Form == Type::Form::Named)
    {
        if (const auto k_St = program.m_Structures->find(t.m_Name); k_St != program.m_Structures->end())
        {
            return k_St->second->m_Name;
        }
        if (const auto k_En = program.m_Enumerations->find(t.m_Name); k_En != program.m_Enumerations->end())
        {
            return k_En->second->m_Name;
        }
    }
    return Agni::DisplayType(t);
}
void Checker::FoldMetaFnQuery(E& e, bool hasOnly, const Function& targetFn, const Type& annType)
{
    if (!TypeMentionsParameter(annType) && m_UserAnnotationsChecked)
    {
        const UserAnnotation* hit = nullptr;
        for (const auto& ua : targetFn.m_UserAnnotations)
        {
            if (ua.m_ResolvedStruct == annType.m_Name.Str())
            {
                hit = &ua;
                break;
            }
        }
        if (hasOnly)
        {
            const bool k_FoundAnn = hit != nullptr;
            e->m_Kind = Expr::Kind::Boolean;
            e->m_Text = k_FoundAnn ? "true" : "false";
            e->m_Constant = Wide{k_FoundAnn ? 1 : 0};
            e->m_Type = Type{"bool"};
            e->m_Args.clear();
            e->m_TypeArgs.reset();
            e->m_IsPlace = false;
            return;
        }
        const Type k_OptType = Type::Compose(Type::Form::Optional, annType);
        e->m_Args.clear();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        if (hit && hit->m_Evaluated)
        {
            e->m_Kind = Expr::Kind::Present;
            e->m_Type = k_OptType;
            e->m_Args.push_back(CloneConstant(*hit->m_Evaluated, e->m_Span));
        }
        else
        {
            e->m_Kind = Expr::Kind::Null;
            e->m_Type = k_OptType;
        }
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = hasOnly ? "meta_fn_has_annotation" : "meta_fn_annotation";
    e->m_Type = hasOnly ? Type{"bool"} : Type::Compose(Type::Form::Optional, annType);
    e->m_CastType = annType;
    e->m_LinkName = targetFn.m_LinkName;
    e->m_Args.clear();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
void Checker::FoldMetaTypeQuery(E& e, const std::string& method, const Type& target, const Type* annType)
{
    if (method == "Type.name")
    {
        const Type k_SvType = StringViewType(m_Program, m_S, e->m_Span);
        if (Aborted())
        {
            return;
        }
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Text;
        e->m_Text = MetaShortTypeName(m_Program, target);
        e->m_Type = k_SvType;
        e->m_Args.clear();
        e->m_InstanceCall.reset();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return;
    }
    const std::vector<UserAnnotation>* list = nullptr;
    if (target.m_Form == Type::Form::Named)
    {
        if (const auto k_St = m_Program.m_Structures->find(target.m_Name); k_St != m_Program.m_Structures->end())
        {
            list = &k_St->second->m_UserAnnotations;
        }
        else if (const auto k_En = m_Program.m_Enumerations->find(target.m_Name);
                 k_En != m_Program.m_Enumerations->end())
        {
            list = &k_En->second->m_UserAnnotations;
        }
    }
    const UserAnnotation* hit = nullptr;
    if (list && annType)
    {
        for (const auto& ua : *list)
        {
            if (ua.m_ResolvedStruct == annType->m_Name.Str())
            {
                hit = &ua;
                break;
            }
        }
    }
    if (method == "Type.has")
    {
        const bool k_FoundAnn = hit != nullptr;
        e->m_Kind = Expr::Kind::Boolean;
        e->m_Text = k_FoundAnn ? "true" : "false";
        e->m_Constant = Wide{k_FoundAnn ? 1 : 0};
        e->m_Type = Type{"bool"};
        e->m_Args.clear();
        e->m_InstanceCall.reset();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return;
    }
    if (!annType)
    { // only `Type.name` passes none, and it returned above
        return;
    }
    const Type k_OptType = Type::Compose(Type::Form::Optional, *annType);
    e->m_Args.clear();
    e->m_InstanceCall.reset();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    if (hit && hit->m_Evaluated)
    {
        e->m_Kind = Expr::Kind::Present;
        e->m_Type = k_OptType;
        e->m_Args.push_back(CloneConstant(*hit->m_Evaluated, e->m_Span));
    }
    else
    {
        e->m_Kind = Expr::Kind::Null;
        e->m_Type = k_OptType;
    }
}
// std::reflect's builtins: `reflect_descriptor<T>(): StringView` (T's descriptor text) and
// `reflect_kind<V>(): u32` (V's FieldKind code). PointerMethod lowering answers per
// instance (cast_type = T, a parameter in a generic body); a concrete T is checked here.
void Checker::ReflectBuiltin(E& e, const std::string& name)
{
    if (name == "fn_annotation")
    {
        if (const auto* code = BuiltinArgumentError(*e, 1, 1))
        {
            FailNonthrowing(m_S, code, "reflect::fn_annotation<A>(f) takes one type argument and one function path",
                            e->m_Span);
            return;
        }
        const Type k_AnnType =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return;
        }
        ValidateMetaAnnotationType(k_AnnType, e->m_Span);
        if (Aborted())
        {
            return;
        }
        const auto& arg = e->m_Args[0];
        const Function* targetFn = nullptr;
        if (arg && arg->m_Kind == Expr::Kind::Name && !m_Scopes.HasLocalRoot(arg->m_Text))
        {
            targetFn = FindFunction(arg->m_Text, arg->m_Span);
            if (Aborted())
            {
                return;
            }
        }
        if (!targetFn)
        {
            FailNonthrowing(m_S, "E0805",
                            "`reflect::fn_annotation<A>(f)` requires a function path, not a runtime value",
                            arg ? arg->m_Span : e->m_Span);
            return;
        }
        FoldMetaFnQuery(e, false, *targetFn, k_AnnType);
        return;
    }
    if (name == "reflect_type_annotation" || name == "reflect_field_annotation" || name == "reflect_variant_annotation")
    {
        const bool k_TakesIndex = name != "reflect_type_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 2, k_TakesIndex ? 1 : 0))
        {
            FailNonthrowing(m_S, code, name + "<T, A> takes two type arguments", e->m_Span);
            return;
        }
        const Type k_T =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return;
        }
        const Type k_Ann =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[1].m_Type, (*e->m_TypeArgs)[1].m_Span);
        if (Aborted())
        {
            return;
        }
        ValidateMetaAnnotationType(k_Ann, e->m_Span);
        if (Aborted())
        {
            return;
        }
        if (!TypeMentionsParameter(k_T))
        {
            if (name == "reflect_field_annotation")
            {
                ReflectCheck(k_T, e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            else if (name == "reflect_variant_annotation" && !IsMetaEnum(m_Program, k_T))
            {
                FailNonthrowing(m_S, "E0102", "type " + DisplayType(k_T) + " is not an enum (expected an `enum`)",
                                e->m_Span);
                return;
            }
        }
        if (k_TakesIndex)
        {
            Expression(e->m_Args[0], Type{"usize"});
            if (Aborted())
            {
                return;
            }
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = name;
        e->m_Type = Type::Compose(Type::Form::Optional, k_Ann);
        e->m_CastType = k_T;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0))
    {
        FailNonthrowing(m_S, code, name + "<T>() takes one type argument", e->m_Span);
        return;
    }
    const Type k_T =
        ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (Aborted())
    {
        return;
    }
    if (name == "reflect_descriptor" && k_T.m_Form != Type::Form::Parameter)
    {
        ReflectCheck(k_T, e->m_Span);
        if (Aborted())
        {
            return;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    if (name == "type_id" || name == "layout_id")
    {
        const auto k_Id = name == "layout_id" ? LangItem::LayoutId : LangItem::TypeId;
        e->m_Type = LangItemType(m_Program, k_Id, m_S, e->m_Span);
    }
    else
    {
        e->m_Type = name == "reflect_kind" ? Type{"u32"} : StringViewType(m_Program, m_S, e->m_Span);
    }
    if (Aborted())
    {
        return;
    }
    e->m_CastType = k_T;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
// UA.2 / UA.6: std::meta free builtins.
auto Checker::MetaBuiltinName(const std::string& text) const -> std::optional<std::string>
{
    if (m_Scopes.HasLocalRoot(text))
    {
        return std::nullopt;
    }
    const auto k_Selected = FindModuleMember(m_Program, m_Unit, text);
    if (!k_Selected)
    {
        return std::nullopt;
    }
    if (m_Program.BuiltinFamily(*k_Selected->first, k_Selected->second) != BuiltinFamily::Meta)
    {
        return std::nullopt;
    }
    if (k_Selected->second == "fields" || k_Selected->second == "variants" || k_Selected->second == "methods" ||
        k_Selected->second == "enum_tag" || k_Selected->second == "has_hidden" || k_Selected->second == "of" ||
        k_Selected->second == "annotation" || k_Selected->second == "has_annotation")
    {
        return k_Selected->second;
    }
    return std::nullopt;
}
auto Checker::MetaBuiltin(E& e) -> bool
{
    const auto k_Found = MetaBuiltinName(e->m_Text);
    if (!k_Found)
    {
        return false;
    }
    if (*k_Found == "fields")
    {
        FailNonthrowing(m_S, "E0805", "'meta::fields<T>()' can only appear as the iterable of a `const for` statement",
                        e->m_Span);
        return true;
    }
    if (*k_Found == "variants")
    {
        FailNonthrowing(m_S, "E0805",
                        "'meta::variants<E>()' can only appear as the iterable of a `const for` statement", e->m_Span);
        return true;
    }
    if (*k_Found == "methods")
    {
        FailNonthrowing(m_S, "E0805", "'meta::methods<T>()' can only appear as the iterable of a `const for` statement",
                        e->m_Span);
        return true;
    }
    if (*k_Found == "enum_tag")
    {
        if (e->m_Args.size() != 1)
        {
            FailNonthrowing(m_S, "E0127", "meta::enum_tag(e) takes one enum reference argument", e->m_Span);
            return true;
        }
        if (e->m_TypeArgs && e->m_TypeArgs->size() > 1)
        {
            FailNonthrowing(m_S, "E0127", "meta::enum_tag<E>(e) takes at most one type argument", e->m_Span);
            return true;
        }
        std::optional<Type> explicitType;
        if (e->m_TypeArgs && e->m_TypeArgs->size() == 1)
        {
            explicitType =
                ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
            if (Aborted())
            {
                return true;
            }
            if (!IsMetaEnum(m_Program, *explicitType) && !IsSelfEnumOk(*explicitType))
            {
                FailNonthrowing(m_S, "E0102",
                                "type " + DisplayType(*explicitType) +
                                    " does not implement meta::Enum (expected an `enum`)",
                                e->m_Span);
                return true;
            }
            Expression(e->m_Args[0], Type::Compose(Type::Form::SharedReference, *explicitType));
        }
        else
        {
            Expression(e->m_Args[0]);
        }
        if (Aborted())
        {
            return true;
        }
        const Type& argType = e->m_Args[0]->m_Type;
        if (!argType.Reference() || !argType.m_Element)
        {
            FailNonthrowing(m_S, "E0102",
                            "meta::enum_tag(e) expects a reference `&E` to an enum, got " + DisplayType(argType),
                            e->m_Args[0]->m_Span);
            return true;
        }
        const Type k_EnumType = explicitType ? *explicitType : *argType.m_Element;
        if (!explicitType && !IsMetaEnum(m_Program, k_EnumType) && !IsSelfEnumOk(k_EnumType))
        {
            FailNonthrowing(m_S, "E0102",
                            "type " + DisplayType(k_EnumType) + " does not implement meta::Enum (expected an `enum`)",
                            e->m_Span);
            return true;
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = "meta_enum_tag";
        e->m_Type = Type{"usize"};
        e->m_CastType = k_EnumType;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (*k_Found == "of")
    {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0))
        {
            FailNonthrowing(m_S, code, "meta::of<T>() takes one type argument and no arguments", e->m_Span);
            return true;
        }
        const Type k_T =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return true;
        }
        const auto* typeTemplate = RequireLangStruct(m_Program, LangItem::Type, m_S, e->m_Span);
        if (Aborted() || !typeTemplate)
        {
            return true;
        }
        const Type k_TypeInst = InstantiateType(m_Program, typeTemplate, nullptr, {k_T}, &m_Unit, e->m_Span);
        if (Aborted())
        {
            return true;
        }
        auto zero = MakeExpr();
        zero->m_Kind = Expr::Kind::Integer;
        zero->m_Literal = Expr::Literal::Number;
        zero->m_Text = "0";
        zero->m_Constant = Wide{0};
        zero->m_Type = Type{"u8"};
        zero->m_Span = e->m_Span;
        e->m_Kind = Expr::Kind::Initializer;
        e->m_Text = k_TypeInst.m_Name.Str();
        e->m_Type = k_TypeInst;
        e->m_Args.clear();
        e->m_FieldNames = {"_sealed"};
        e->m_FieldIndices = {0};
        e->m_Args.push_back(std::move(zero));
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (*k_Found == "annotation" || *k_Found == "has_annotation")
    {
        const bool k_HasOnly = *k_Found == "has_annotation";
        if (const auto* code = BuiltinArgumentError(*e, 1, 1))
        {
            FailNonthrowing(m_S, code, "meta::" + *k_Found + "<A>(f) takes one type argument and one function path",
                            e->m_Span);
            return true;
        }
        const Type k_AnnType =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return true;
        }
        ValidateMetaAnnotationType(k_AnnType, e->m_Span);
        if (Aborted())
        {
            return true;
        }
        const auto& arg = e->m_Args[0];
        const Function* targetFn = nullptr;
        if (arg && arg->m_Kind == Expr::Kind::Name && !m_Scopes.HasLocalRoot(arg->m_Text))
        {
            targetFn = FindFunction(arg->m_Text, arg->m_Span);
            if (Aborted())
            {
                return true;
            }
        }
        if (!targetFn)
        {
            FailNonthrowing(m_S, "E0805",
                            "`meta::" + *k_Found + "<A>(f)` requires a function path, not a runtime value",
                            arg ? arg->m_Span : e->m_Span);
            return true;
        }
        FoldMetaFnQuery(e, k_HasOnly, *targetFn, k_AnnType);
        return true;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1, 0))
    {
        FailNonthrowing(m_S, code, "meta::has_hidden<T>() takes one type argument and no arguments", e->m_Span);
        return true;
    }
    const Type k_T =
        ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (Aborted())
    {
        return true;
    }
    if (!IsMetaRecord(m_Program, k_T) && !IsSelfRecordOk(k_T))
    {
        FailNonthrowing(m_S, "E0102",
                        "type " + DisplayType(k_T) +
                            " does not implement meta::Record (expected a `struct` or `c struct`)",
                        e->m_Span);
        return true;
    }
    if (!TypeMentionsParameter(k_T))
    {
        const bool k_Hidden = MetaHasHidden(m_Program, k_T, m_Module.m_Name);
        e->m_Kind = Expr::Kind::Boolean;
        e->m_Text = k_Hidden ? "true" : "false";
        e->m_Constant = Wide{k_Hidden ? 1 : 0};
        e->m_Type = Type{"bool"};
        e->m_Args.clear();
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "meta_has_hidden";
    e->m_Type = Type{"bool"};
    e->m_CastType = k_T;
    e->m_Args.clear();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    return true;
}
// `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
// layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
// PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
void Checker::LayoutQuery(E& e, const std::string& name)
{
    const std::string k_Spelled = "memory::" + name;
    if (!e->m_Args.empty())
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + "<T>() takes no arguments", e->m_Span);
        return;
    }
    if (const auto* code = BuiltinArgumentError(*e, 1))
    {
        FailNonthrowing(m_S, code, k_Spelled + " takes one type argument: " + k_Spelled + "<T>()", e->m_Span);
        return;
    }
    const Type k_T =
        ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (Aborted())
    {
        return;
    }
    if (k_T == Type{"void"} || (k_T.m_Form == Type::Form::Array && k_T.m_Length == Type::k_Unsized))
    {
        FailNonthrowing(m_S, "E0102", k_Spelled + " needs a sized type; `" + DisplayType(k_T) + "` has no size",
                        e->m_Span);
        return;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = Type{"usize"};
    e->m_CastType = k_T;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    e->m_LayoutQuery = true;
    std::set<std::string> open;
    if (auto laid = LayoutType(k_T, open))
    {
        if (Aborted())
        {
            return;
        }
        e->m_Constant = Wide(name == "size_of" ? m_LayoutTypes.AllocSize(*laid) : m_LayoutTypes.Alignment(*laid));
    }
}
// c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
// declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
// already proved every step a visible struct field.
void Checker::IndexOffsetPath(const Expr& path, const Type& at)
{
    if (!m_Program.m_Resolutions)
    {
        return;
    }
    std::vector<const Expr*> steps;
    for (const Expr* step = &path; step; step = step->m_Kind == Expr::Kind::Member ? step->m_Args[0].Get() : nullptr)
    {
        steps.push_back(step);
    }
    std::reverse(steps.begin(), steps.end());
    Type cur = at;
    for (const Expr* step : steps)
    {
        const auto k_Found = m_Program.m_Structures->find(cur.m_Name);
        if (cur.m_Form != Type::Form::Named || k_Found == m_Program.m_Structures->end())
        {
            return;
        }
        const auto& structure = *k_Found->second;
        const auto k_Name = step->m_Kind == Expr::Kind::Member ? step->m_Text : step->m_Text.substr(1);
        const auto k_Field = std::find_if(structure.m_Fields.begin(), structure.m_Fields.end(),
                                          [&](const Field& f)
                                          {
                                              return f.m_Name == k_Name;
                                          });
        if (k_Field == structure.m_Fields.end())
        {
            return;
        }
        const auto k_Use = MemberAfter(m_S.m_Text, step->m_Kind == Expr::Kind::Member ? step->m_Args[0]->m_Span.m_End
                                                                                      : step->m_Span.m_Start);
        if (const auto* owner = FindUnitByModule(m_Program, structure.m_ModuleName))
        {
            IndexLink(m_Program, m_S, k_Use, Describe(*owner, structure, *k_Field));
        }
        cur = k_Field->m_Type;
    }
}
// `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
void Checker::OffsetQuery(E& e)
{
    if (const auto* code = BuiltinArgumentError(*e, 1))
    {
        FailNonthrowing(m_S, code, "memory::offset_of takes one type argument: memory::offset_of<T>(.f)", e->m_Span);
        return;
    }
    if (e->m_Args.size() != 1)
    {
        FailNonthrowing(m_S, "E0834", "memory::offset_of<T>(.field.path) takes one field path", e->m_Span);
        return;
    }
    const Type k_Root =
        ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
    if (Aborted())
    {
        return;
    }
    const uint64_t k_Offset = OffsetPath(m_Program, m_Unit, k_Root, *e);
    if (Aborted())
    {
        return;
    }
    IndexOffsetPath(*e->m_Args[0], k_Root);
    e->m_Kind = Expr::Kind::Integer;
    e->m_Literal = Expr::Literal::Number;
    e->m_Text = std::to_string(k_Offset);
    e->m_Type = Type{"usize"};
    e->m_Constant = Wide(k_Offset);
    e->m_Args.clear();
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    e->m_LayoutQuery = true;
}
// `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
// false or not constant = E0835 with the message. A block statement becomes the constant
// `true` (no code); a module item is checked after the bodies' signatures resolve.
// keep_operands: the checked condition stays so the LSP can hover the folded layout queries
// inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
// L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
// false panics P0009 at the call with the message and the condition's source text. Becomes
// Expr::Kind::PointerMethod "assert" (args = the condition); link_name carries the whole panic
// text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
void Checker::Assertion(E& e)
{
    if (e->m_Args.empty() || e->m_Args.size() > 2)
    {
        FailNonthrowing(m_S, "E0127", "assert takes a condition and an optional message", e->m_Span);
        return;
    }
    Expression(e->m_Args[0], Type{"bool"});
    if (Aborted())
    {
        return;
    }
    const auto& span = e->m_Args[0]->m_Span;
    std::string condition = m_S.m_Text.substr(span.m_Start, span.m_End - span.m_Start);
    for (auto& c : condition)
    {
        c = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
    }
    const bool k_LiteralMsg = e->m_Args.size() == 2 && e->m_Args[1]->m_Literal == Expr::Literal::Text &&
                              e->m_Args[1]->m_Kind == Expr::Kind::Integer;
    if (e->m_Args.size() == 1 || k_LiteralMsg)
    {
        std::string text = "P0009: assertion failed: ";
        text += k_LiteralMsg ? e->m_Args[1]->m_Text + " (" + condition + ")" : condition;
        e->m_Args.resize(1);
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = "assert";
        e->m_LinkName = text;
        e->m_Type = Type{"void"};
        e->m_IsPlace = false;
        return;
    }
    // FR-334/483/520: lazy runtime message (`$"..."` or `StringView`), evaluated in the cold
    // failure block only when the condition is false (zero allocation/formatting on pass).
    const Type k_Sv = StringViewType(m_Program, m_S, e->m_Span);
    if (Aborted())
    {
        return;
    }
    if (TextOperand(*e->m_Args[1]))
    {
        auto fmtCall = MakeExpr();
        fmtCall->m_Kind = Expr::Kind::Call;
        fmtCall->m_Text = "String.format";
        fmtCall->m_ModuleSegments = m_Module.m_LanguageMode == LanguageMode::Beta2026 ? 1 : 0;
        fmtCall->m_TypeLevelPath = m_Module.m_LanguageMode == LanguageMode::Beta2026;
        fmtCall->m_Span = e->m_Args[1]->m_Span;
        fmtCall->m_Args.push_back(std::move(e->m_Args[1]));
        bool handled = InterpolationHandler(fmtCall);
        if (!handled && !Aborted())
        {
            fmtCall->m_Text = "string.String.format";
            fmtCall->m_ModuleSegments = m_Module.m_LanguageMode == LanguageMode::Beta2026 ? 2 : 1;
            fmtCall->m_TypeLevelPath = m_Module.m_LanguageMode == LanguageMode::Beta2026;
            handled = InterpolationHandler(fmtCall);
        }
        if (Aborted())
        {
            return;
        }
        if (!handled)
        {
            FailNonthrowing(m_S, "E0102",
                            "interpolated assert message requires 'std::string::String' in scope "
                            "(add `import std::string::String;`)",
                            fmtCall->m_Span);
            return;
        }
        auto viewCall = MakeExpr();
        viewCall->m_Kind = Expr::Kind::MethodCall;
        viewCall->m_Text = "view";
        viewCall->m_Span = fmtCall->m_Span;
        viewCall->m_Args.push_back(std::move(fmtCall));
        e->m_Args[1] = std::move(viewCall);
    }
    Expression(e->m_Args[1], k_Sv);
    if (Aborted())
    {
        return;
    }
    if (!e->m_Args[1]->m_Type.StringView())
    {
        FailNonthrowing(m_S, "E0102", "assert message must be a string literal, interpolated string, or StringView",
                        e->m_Args[1]->m_Span);
        return;
    }
    if (condition.size() > 200)
    {
        condition.resize(197);
        condition += "...";
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = "assert";
    e->m_LinkName = condition;
    e->m_Type = Type{"void"};
    e->m_IsPlace = false;
}
// RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
// constant's copied tree: `P.x`, `ARR[1]`).
auto Checker::ReadsLiteralPart(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Variant ||
        (e.m_Kind == Expr::Kind::PointerMethod && (e.m_Text == "distinct_repr" || e.m_Text == "enum_from_raw")))
    {
        return true;
    }
    if ((e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index) && !e.m_Args.empty() && e.m_Args[0])
    {
        const Expr* base = e.m_Args[0].Get();
        // Rvalue field and array access materialize the copied literal in a temporary.
        while ((base->m_Kind == Expr::Kind::Member || base->m_Kind == Expr::Kind::Index ||
                base->m_Kind == Expr::Kind::Temporary) &&
               !base->m_Args.empty() && base->m_Args[0])
        {
            base = base->m_Args[0].Get();
        }
        if (base->m_Kind == Expr::Kind::Initializer || base->m_Kind == Expr::Kind::ArrayLiteral ||
            base->m_Kind == Expr::Kind::ArrayRepeat)
        {
            return true;
        }
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [](const E& arg)
                       {
                           return arg && ReadsLiteralPart(*arg);
                       });
}
// UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, a generic `const fn`
// call about a type that mentions a type parameter, or a const generic parameter of the
// enclosing function/type (FR-91), so it folds only per instance. A bare generic layout
// query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
auto Checker::AsksGenericQuery(const Expr& e) const -> bool
{
    if (e.m_Kind == Expr::Kind::Name && e.m_BoundInterface != nullptr)
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Name && e.m_Symbol == -1 && !e.m_TypeArgs && !e.m_BoundInterface &&
        e.m_LinkName.Empty() && e.m_DynSlot != Expr::k_FnPointerSlot)
    {
        if (ConstParameter(m_Program, e.m_Text) != nullptr)
        {
            return true;
        }
        if (m_CurrentFunction)
        {
            for (const auto& g : m_CurrentFunction->m_Generics)
            {
                if (g.m_ConstType && g.m_Name == e.m_Text)
                {
                    return true;
                }
            }
        }
    }
    if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "meta_has_hidden" && TypeMentionsParameter(e.m_CastType))
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Call && e.m_InstanceCall && e.m_InstanceCall->m_Generic)
    {
        const Function* g = e.m_InstanceCall->m_Generic;
        const bool k_MetaTypeQuery =
            g->m_Builtin && m_Program.BuiltinFamily(*g) == BuiltinFamily::Meta && g->m_Name.starts_with("Type.");
        const bool k_ParametricArg = std::ranges::any_of(e.m_InstanceCall->m_Args,
                                                         [](const Type& t)
                                                         {
                                                             return TypeMentionsParameter(t);
                                                         }) ||
                                     (!e.m_Args.empty() && e.m_Args[0] && TypeMentionsParameter(e.m_Args[0]->m_Type));
        if (k_MetaTypeQuery && k_ParametricArg)
        {
            return true;
        }
        if (ConstCallee(e, true) != nullptr && std::ranges::any_of(e.m_InstanceCall->m_Args,
                                                                   [](const Type& t)
                                                                   {
                                                                       return TypeMentionsParameter(t);
                                                                   }))
        {
            return true;
        }
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [this](const auto& a)
                       {
                           return a && AsksGenericQuery(*a);
                       });
}
void Checker::StaticAssertion(E& e, bool keepOperands)
{
    const bool k_WrongCount = e->m_Args.size() != 2;
    if (k_WrongCount || e->m_Args[1]->m_Literal != Expr::Literal::Text || e->m_Args[1]->m_Kind != Expr::Kind::Integer)
    {
        FailNonthrowing(m_S, k_WrongCount ? "E0127" : "E0102",
                        "static_assert takes a condition and a string literal message", e->m_Span);
        return;
    }
    Expression(e->m_Args[0], Type{"bool"});
    if (Aborted())
    {
        return;
    }
    const std::string& message = e->m_Args[1]->m_Text;
    const bool k_DeferGeneric = keepOperands && m_CurrentFunction && AsksGenericQuery(*e->m_Args[0]);
    if (!k_DeferGeneric)
    {
        RunConstCalls(e->m_Args[0], "static_assert"); // L-7 slice 3: const fn calls
        if (Aborted())
        {
            return;
        }
        if (!e->m_Args[0]->m_Constant && ReadsLiteralPart(*e->m_Args[0]))
        {
            // RF2.d.6 (D1099): a field / element of a composite constant (`P.x == 1`, its use a
            // copied literal tree) folds through the interpreter; anything else stays E0835.
            const auto k_Hooks = ConstGenerics();
            const auto k_Outcome = ConstEval::Expression(
                *e->m_Args[0],
                [&](const Expr& call)
                {
                    return ConstCallee(call, false);
                },
                &k_Hooks);
            if (k_Outcome.m_Error.empty() && k_Outcome.m_Value)
            {
                e->m_Args[0]->m_Constant = *k_Outcome.m_Value;
            }
        }
    }
    if (!e->m_Args[0]->m_Constant && k_DeferGeneric)
    {
        // UA2: the condition holds per instance (`!meta::has_hidden<Self>()` in a default
        // interface body); the program pass checks it at each conformance / concrete call.
        m_FnStaticAssertReqs.push_back({m_CurrentFunction, e->m_Args[0].Get(), message, m_Module.m_Name});
        e->m_Kind = Expr::Kind::Boolean;
        e->m_Text = "true";
        // The instantiator re-checks it in every instance it clones (codegen/instances.cpp),
        // which also covers instances this pass cannot see (a generic conformance's target,
        // a generic caller forwarding its parameter).
        e->m_LinkName = std::string(k_DeferredStaticAssertMark);
        e->m_Type = Type{"bool"};
        e->m_Constant = Wide(1);
        e->m_IsPlace = false;
        return;
    }
    if (!e->m_Args[0]->m_Constant)
    {
        FailNonthrowing(m_S, "E0835", "static_assert condition is not a constant: " + message, e->m_Args[0]->m_Span);
        return;
    }
    if (*e->m_Args[0]->m_Constant == 0)
    {
        FailNonthrowing(m_S, "E0835", "static_assert failed: " + message, e->m_Args[0]->m_Span);
        return;
    }
    e->m_Kind = Expr::Kind::Boolean;
    e->m_Text = "true";
    if (!keepOperands)
    {
        e->m_Args.clear();
    }
    e->m_Type = Type{"bool"};
    e->m_Constant = Wide(1);
    e->m_IsPlace = false;
}
// H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
// to Expr::Kind::PointerMethod (text = the name, cast_type = the target / element type).
// `bitcast<U>(v)` / `zeroed<T>()` / `bytes_of[_mut](&v)` / `read_from<T>(bytes, offset)`
// are safe for Plain types only (E0832); `transmute<U>(v)` is unsafe (E0830) for any type.
// A size mismatch is E0831; a generic side cannot be sized here, so it is E0831 too (D674).
auto Checker::ByteOperationName(std::string_view name) -> bool
{
    static constexpr std::array<std::string_view, 7> k_Names{"bitcast", "transmute", "bytes_of", "bytes_of_mut",
                                                             "zeroed",  "c_zeroed",  "read_from"};
    return std::find(k_Names.begin(), k_Names.end(), name) != k_Names.end();
}
void Checker::ByteOperation(E& e, const std::string& name)
{
    const std::string k_Spelled = "memory::" + name;
    const bool k_Cast = name == "bitcast" || name == "transmute";
    const bool k_View = name == "bytes_of" || name == "bytes_of_mut";
    if (name == "transmute" && m_UnsafeDepth == 0)
    {
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                            "'memory::transmute' requires an `unsafe { }` block (the bytes must be a "
                            "valid value of the target type); use memory::bitcast for Plain types",
                            "unsafe-operation",
                            "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    const size_t k_Want = name == "zeroed" || name == "c_zeroed" ? 0 : name == "read_from" ? 2 : 1;
    if (e->m_Args.size() != k_Want)
    {
        FailNonthrowing(m_S, "E0127",
                        k_Spelled + " takes " +
                            (k_Want == 0   ? std::string("no arguments")
                             : k_Want == 1 ? std::string("one argument")
                                           : std::string("two arguments: (bytes, offset)")),
                        e->m_Span);
        return;
    }
    std::optional<Type> target;
    if (e->m_TypeArgs)
    {
        if (const auto* code = BuiltinArgumentError(*e, 1))
        {
            FailNonthrowing(m_S, code, k_Spelled + " takes one type argument", e->m_Span);
            return;
        }
        target = ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return;
        }
    }
    else if (!k_View)
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + " needs its type argument: " + k_Spelled + "<T>(..)", e->m_Span);
        return;
    }
    const auto k_NotPlain = [&](const Type& t, Span span)
    {
        FailNonthrowing(m_S, "E0832",
                        k_Spelled +
                            " needs a Plain type (every bit pattern valid: integers, floats, "
                            "arrays and padding-free structs of them); `" +
                            DisplayType(t) + "` is not Plain" + PlainFailureTail(m_Program, t),
                        span);
    };
    const auto k_Sized = [&](const Type& t) -> std::optional<uint64_t>
    {
        std::set<std::string> open;
        if (auto laid = LayoutType(t, open))
        {
            return m_LayoutTypes.AllocSize(*laid);
        }
        return std::nullopt;
    };
    Type produced{"void"};
    if (k_Cast)
    {
        if (!target || *target == Type{"void"})
        {
            FailNonthrowing(m_S, "E0102", k_Spelled + " needs a sized target type", e->m_Span);
            return;
        }
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        const Type& from = e->m_Args[0]->m_Type;
        if (name == "bitcast")
        {
            if (!PlainType(m_Program, from))
            {
                k_NotPlain(from, e->m_Args[0]->m_Span);
                return;
            }
            if (!PlainType(m_Program, *target))
            {
                k_NotPlain(*target, e->m_Span);
                return;
            }
        }
        const auto k_A = k_Sized(from);
        if (Aborted())
        {
            return;
        }
        const auto k_B = k_Sized(*target);
        if (Aborted())
        {
            return;
        }
        // RF1.d (D1027): a side naming a type parameter is sized per instance
        // (byte_cast_instance_error, run by the generic clone pass).
        const bool k_GenericSide = (!k_A && TypeMentionsParameter(from)) || (!k_B && TypeMentionsParameter(*target));
        if (k_GenericSide)
        {
            produced = *target;
        }
        else if (!k_A || !k_B || *k_A != *k_B)
        {
            FailNonthrowing(m_S, "E0831",
                            k_Spelled + " needs equal sizes: `" + DisplayType(from) + "` is " +
                                (k_A ? std::to_string(*k_A) + " bytes" : std::string("not sized here")) + ", `" +
                                DisplayType(*target) + "` is " +
                                (k_B ? std::to_string(*k_B) + " bytes" : std::string("not sized here")),
                            e->m_Span);
            return;
        }
        produced = *target;
    }
    else if (k_View)
    {
        const bool k_Mut = name == "bytes_of_mut";
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        const Type& reference = e->m_Args[0]->m_Type;
        if (k_Mut ? reference.m_Form != Type::Form::MutableReference : !reference.Reference())
        {
            FailNonthrowing(m_S, "E0102",
                            k_Spelled + " takes " + (k_Mut ? "a `&mut` reference" : "a reference") + ": " + k_Spelled +
                                (k_Mut ? "(&mut v)" : "(&v)"),
                            e->m_Args[0]->m_Span);
            return;
        }
        const Type& pointee = *reference.m_Element;
        if (target && *target != pointee)
        {
            FailNonthrowing(m_S, "E0102",
                            k_Spelled + "<" + DisplayType(*target) + "> takes a reference to `" + DisplayType(*target) +
                                "`",
                            e->m_Args[0]->m_Span);
            return;
        }
        if (!PlainType(m_Program, pointee))
        {
            k_NotPlain(pointee, e->m_Args[0]->m_Span);
            return;
        }
        target = pointee;
        produced = Type::Compose(k_Mut ? Type::Form::MutableReference : Type::Form::SharedReference,
                                 Type::Array(Type{"u8"}, Type::k_Unsized));
    }
    else if (name == "c_zeroed")
    {
        std::set<std::string> open;
        if (const auto k_Why = ZeroValidFailure(m_Program, *target, open); !k_Why.empty())
        {
            FailNonthrowing(m_S, "E0832",
                            k_Spelled +
                                " needs a type whose all-zero bytes are a valid value (numbers, "
                                "nullable pointers, c enums, records and arrays of them; padding "
                                "is fine); `" +
                                DisplayType(*target) + "` is not: " + k_Why,
                            e->m_Span);
            return;
        }
        produced = *target;
    }
    else
    {
        if (!PlainType(m_Program, *target))
        {
            k_NotPlain(*target, e->m_Span);
            return;
        }
        if (name == "read_from")
        {
            Expression(e->m_Args[0],
                       Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized)));
            if (Aborted())
            {
                return;
            }
            Expression(e->m_Args[1], Type{"usize"});
            if (Aborted())
            {
                return;
            }
        }
        produced = *target;
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = produced;
    e->m_CastType = *target;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
}
// H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (history.md#raw-memory
// Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::Kind::PointerMethod
// (text = the function name, args as written); false for any other call.
// SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
// declares them bodiless; the facade re-exports them), not by a name list.
auto Checker::MemoryIntrinsicDeclared(const Module& owner, const std::string& name) const -> bool
{
    const auto k_Family = m_Program.BuiltinFamily(owner, name);
    return k_Family == BuiltinFamily::Memory || k_Family == BuiltinFamily::Arch || k_Family == BuiltinFamily::Hint ||
           k_Family == BuiltinFamily::Reflect;
}
auto Checker::MemoryIntrinsicName(const std::string& text) -> std::optional<std::string>
{
    // H2.3c: `uninit_value<T>()` = a T with no store (Uninit.new's body); std::memory only.
    // GE.1b: std::memory's own bodies name its operations unqualified (`forget(..)`).
    if (text.find('.') == std::string::npos && MemoryIntrinsicDeclared(m_Module, text))
    {
        return text;
    }
    // An import binds by the declaration it names (`import std::memory::size_of;`), exactly
    // like the qualified spelling; a local of that name shadows it.
    if (m_Scopes.HasLocalRoot(text))
    {
        return std::nullopt;
    }
    auto selected = FindModuleMember(m_Program, m_Unit, text);
    if (!selected && (text == "size_of" || text == "align_of" || text == "offset_of") &&
        !ModuleShadowsName(m_Unit, text))
    {
        selected = FindModuleMember(m_Program, m_Unit, "$" + text);
    }
    if (!selected || !MemoryIntrinsicDeclared(*selected->first, selected->second))
    {
        return std::nullopt;
    }
    return selected->second;
}
// R5.1b (history.md#r5-alloc-collections): the raw allocation trio. `alloc(size, align): u8*?`
// is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
// new): u8*?` are unsafe (p must come from this trio with the same size + align). A
// constant align that is not a power of two is E0844; a runtime one panics P0010.
void Checker::RawAllocation(E& e, const std::string& name)
{
    const std::string k_Spelled = "memory::" + name;
    if (name != "alloc" && m_UnsafeDepth == 0)
    {
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                            "'" + k_Spelled +
                                "' requires an `unsafe { }` block (the pointer must come from "
                                "memory::alloc / realloc with the same size and align)",
                            "unsafe-operation",
                            "Verify the operation's safety requirements before introducing an unsafe block."));
        return;
    }
    if (e->m_TypeArgs)
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + " takes no type arguments", e->m_Span);
        return;
    }
    const size_t k_Want = name == "alloc" ? 2 : name == "free" ? 3 : 4;
    if (e->m_Args.size() != k_Want)
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + " takes " + std::to_string(k_Want) + " arguments", e->m_Span);
        return;
    }
    const auto k_BytePointer = Type::Compose(Type::Form::Pointer, Type{"u8"});
    size_t alignAt = 1;
    if (name != "alloc")
    {
        Expression(e->m_Args[0], k_BytePointer);
        if (Aborted())
        {
            return;
        }
        alignAt = 2;
    }
    for (size_t i = name == "alloc" ? 0 : 1; i < k_Want; ++i)
    {
        Expression(e->m_Args[i], Type{"usize"});
        if (Aborted())
        {
            return;
        }
    }
    if (const auto& align = e->m_Args[alignAt]->m_Constant)
    {
        const Wide k_Value = *align;
        using UWide = unsigned _BitInt(256);
        const auto k_Bits = static_cast<UWide>(k_Value);
        if (k_Value <= 0 || (k_Bits & (k_Bits - 1U)) != 0)
        {
            FailNonthrowing(m_S, "E0844", k_Spelled + " alignment must be a power of two (1, 2, 4, ..)",
                            e->m_Args[alignAt]->m_Span);
            return;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = name == "free" ? Type{"void"} : Type::Compose(Type::Form::Optional, k_BytePointer);
    e->m_IsPlace = false;
}
auto Checker::MemoryIntrinsic(E& e, const std::optional<Type>& expected) -> bool
{
    const auto k_Found = MemoryIntrinsicName(e->m_Text);
    if (!k_Found)
    {
        return false;
    }
    const std::string& name = *k_Found;
    if (name == "size_of" || name == "align_of")
    {
        LayoutQuery(e, name);
        return true;
    }
    if (name == "offset_of")
    {
        OffsetQuery(e);
        return true;
    }
    if (ByteOperationName(name))
    {
        ByteOperation(e, name);
        return true;
    }
    if (name == "has_feature")
    {
        HasFeatureCall(e);
        return true;
    }
    if (name == "reflect_descriptor" || name == "reflect_kind" || name == "type_id" || name == "layout_id" ||
        name == "type_name" || name == "reflect_type_annotation" || name == "reflect_field_annotation" ||
        name == "reflect_variant_annotation" || name == "fn_annotation")
    {
        ReflectBuiltin(e, name);
        return true;
    }
    if (name == "uninit_value")
    {
        if (const auto* code = BuiltinArgumentError(*e, 1, 0))
        {
            FailNonthrowing(m_S, code, "uninit_value<T>() takes one type argument", e->m_Span);
            return true;
        }
        const Type k_T =
            ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return true;
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Type = k_T;
        e->m_CastType = e->m_Type;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (name == "spin_loop")
    {
        if (!e->m_Args.empty())
        {
            FailNonthrowing(m_S, "E0127", "hint::spin_loop takes no arguments", e->m_Span);
            return true;
        }
        if (e->m_TypeArgs)
        {
            FailNonthrowing(m_S, "E0127", "hint::spin_loop takes no type arguments", e->m_Span);
            return true;
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = "spin_loop";
        e->m_Type = Type{"void"};
        e->m_CastType = e->m_Type;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (name == "black_box")
    {
        if (e->m_Args.size() != 1)
        {
            FailNonthrowing(m_S, "E0127", "hint::black_box takes one argument", e->m_Span);
            return true;
        }
        std::optional<Type> explicitType;
        if (e->m_TypeArgs)
        {
            if (const auto* code = BuiltinArgumentError(*e, 1))
            {
                FailNonthrowing(m_S, code, "hint::black_box takes at most one type argument", e->m_Span);
                return true;
            }
            explicitType =
                ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
            if (Aborted())
            {
                return true;
            }
        }
        const auto k_InnerExpected = explicitType ? explicitType : expected;
        Expression(e->m_Args[0], k_InnerExpected);
        if (Aborted())
        {
            return true;
        }
        const Type k_ResultType = explicitType ? *explicitType : e->m_Args[0]->m_Type;
        if (k_ResultType.m_Name == "void")
        {
            FailNonthrowing(m_S, "E0102", "hint::black_box cannot take void", e->m_Span);
            return true;
        }
        e->m_Kind = Expr::Kind::PointerMethod;
        e->m_Text = "black_box";
        e->m_Type = k_ResultType;
        e->m_CastType = k_ResultType;
        e->m_TypeArgs.reset();
        e->m_IsPlace = false;
        return true;
    }
    if (name == "alloc" || name == "free" || name == "realloc")
    {
        RawAllocation(e, name);
        return true;
    }
    const bool k_Maker = name == "with_exposed_provenance" || name == "without_provenance";
    const std::string k_Spelled = "memory::" + name;
    if (name != "forget" && m_UnsafeDepth == 0)
    {
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                            "'" + k_Spelled + "' requires an `unsafe { }` block (" +
                                (k_Maker ? "the address must belong to an exposed allocation or "
                                           "non-Agni memory"
                                         : "both ranges must be live and aligned for count elements") +
                                ")",
                            "unsafe-operation",
                            "Verify the operation's safety requirements before introducing an unsafe block."));
        return true;
    }
    const size_t k_Want = k_Maker || name == "forget" ? 1 : 3;
    if (e->m_Args.size() != k_Want)
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + (k_Want == 1 ? " takes one argument" : " takes three arguments"),
                        e->m_Span);
        return true;
    }
    std::optional<Type> element;
    if (e->m_TypeArgs)
    {
        if (const auto* code = BuiltinArgumentError(*e, 1))
        {
            FailNonthrowing(m_S, code, k_Spelled + " takes one type argument", e->m_Span);
            return true;
        }
        element = ResolveLocalType(m_Program, m_Unit, m_Scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
        if (Aborted())
        {
            return true;
        }
    }
    else if (k_Maker)
    {
        FailNonthrowing(m_S, "E0127", k_Spelled + " needs the pointee type: " + k_Spelled + "<T>(address)", e->m_Span);
        return true;
    }
    Type callType{"void"};
    if (k_Maker)
    {
        Expression(e->m_Args[0], Type{"usize"});
        if (Aborted())
        {
            return true;
        }
        callType = Type::Compose(Type::Form::Pointer, *element);
    }
    else if (name == "forget")
    {
        if (element)
        {
            Expression(e->m_Args[0], *element);
        }
        else
        {
            Expression(e->m_Args[0]);
        }
        if (Aborted())
        {
            return true;
        }
        // D584: a Linear value ends only through its consuming API, never a safe leak.
        // D659: checked on the value's whole type, so wrapping it does not hide it.
        std::optional<std::unordered_set<std::string_view>> seen;
        if (HoldsLinear(e->m_Args[0]->m_Type, seen))
        {
            FailNonthrowing(m_S, "E0102",
                            "memory::forget cannot end a Linear value (or one holding a Linear "
                            "value); use its consuming API",
                            e->m_Span);
            return true;
        }
        // D1092: only drop glue can release optional linear fields and
        // cancel opaque frames. A safe leak would skip it.
        if (e->m_Args[0]->m_Type.ContainsReleasedLinear())
        {
            FailNonthrowing(m_S, "E0102",
                            "memory::forget cannot end a value whose cleanup may release a Linear "
                            "value; let it drop",
                            e->m_Span);
            return true;
        }
    }
    else
    {
        // copy(src: const T*, dst: T*, count) / set_bytes(dst: T*, value: u8, count).
        const bool k_Fill = name == "set_bytes";
        if (element)
        {
            Expression(e->m_Args[0], Type::Compose(k_Fill ? Type::Form::Pointer : Type::Form::ConstPointer, *element));
            if (Aborted())
            {
                return true;
            }
        }
        else
        {
            Expression(e->m_Args[0]);
            if (Aborted())
            {
                return true;
            }
            if (!e->m_Args[0]->m_Type.Pointer())
            {
                FailNonthrowing(m_S, "E0102", k_Spelled + " takes a pointer first", e->m_Args[0]->m_Span);
                return true;
            }
            element = *e->m_Args[0]->m_Type.m_Element;
        }
        if (k_Fill && e->m_Args[0]->m_Type.m_Form != Type::Form::Pointer)
        {
            FailNonthrowing(m_S, "E0102", "memory::set_bytes writes; it needs a `T*`, not `const T*`",
                            e->m_Args[0]->m_Span);
            return true;
        }
        if (*element == Type{"void"})
        {
            FailNonthrowing(m_S, "E0102", k_Spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                            e->m_Span);
            return true;
        }
        if (k_Fill)
        {
            Expression(e->m_Args[1], Type{"u8"});
        }
        else
        {
            Expression(e->m_Args[1], Type::Compose(Type::Form::Pointer, *element));
        }
        if (Aborted())
        {
            return true;
        }
        Expression(e->m_Args[2], Type{"usize"});
        if (Aborted())
        {
            return true;
        }
    }
    e->m_Kind = Expr::Kind::PointerMethod;
    e->m_Text = name;
    e->m_Type = callType;
    e->m_TypeArgs.reset();
    e->m_IsPlace = false;
    return true;
}

} // namespace Agni
